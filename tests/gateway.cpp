#include <divisi/gateway.hpp>

#include <doctest/doctest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <functional>
#include <mutex>
#include <poll.h>
#include <set>
#include <stdexcept>
#include <string>
#include <sys/time.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {
using namespace std::chrono_literals;
using divisi::ClientContext;
using divisi::GatewayCompletion;
using divisi::GatewayDispatchHandler;
using divisi::GatewayOptions;
using divisi::GatewayScope;
using divisi::LocalGateway;
using divisi::Permission;
using Json = nlohmann::json;

class RuntimeDirectory {
public:
    RuntimeDirectory() {
        std::array<char, 64> pattern{};
        const std::string base = "/tmp/divisi-gateway-XXXXXX";
        std::copy(base.begin(), base.end(), pattern.begin());
        char* created = ::mkdtemp(pattern.data());
        if (!created) throw std::runtime_error("mkdtemp failed");
        path_ = created;
    }
    ~RuntimeDirectory() { std::error_code ignored; std::filesystem::remove_all(path_, ignored); }
    const std::filesystem::path& path() const { return path_; }
private:
    std::filesystem::path path_;
};

class SocketClient {
public:
    explicit SocketClient(const std::filesystem::path& path) {
        fd_ = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd_ < 0) throw std::runtime_error("socket failed");
        timeval timeout{2, 0};
        (void)::setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        sockaddr_un address{};
        address.sun_family = AF_UNIX;
        const auto text = path.string();
        if (text.size() >= sizeof(address.sun_path)) throw std::runtime_error("socket path too long");
        std::memcpy(address.sun_path, text.c_str(), text.size() + 1);
        if (::connect(fd_, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0) {
            ::close(fd_);
            fd_ = -1;
            throw std::runtime_error("connect failed");
        }
    }
    ~SocketClient() { close(); }
    SocketClient(const SocketClient&) = delete;
    SocketClient& operator=(const SocketClient&) = delete;

    void send(const Json& request) { sendBytes(request.dump() + "\n"); }
    void sendBytes(std::string_view bytes) {
        std::size_t sent = 0;
        while (sent < bytes.size()) {
            const auto count = ::send(fd_, bytes.data() + sent, bytes.size() - sent, MSG_NOSIGNAL);
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) throw std::runtime_error("send failed");
            sent += static_cast<std::size_t>(count);
        }
    }
    Json receive() {
        while (true) {
            const auto newline = input_.find('\n');
            if (newline != std::string::npos) {
                const auto line = input_.substr(0, newline);
                input_.erase(0, newline + 1);
                return Json::parse(line);
            }
            std::array<char, 2048> buffer{};
            const auto count = ::recv(fd_, buffer.data(), buffer.size(), 0);
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) throw std::runtime_error("socket closed before JSON response");
            input_.append(buffer.data(), static_cast<std::size_t>(count));
        }
    }
    bool waitForEof(std::chrono::milliseconds timeout = 1500ms) {
        pollfd descriptor{fd_, POLLIN | POLLHUP, 0};
        const auto ready = ::poll(&descriptor, 1, static_cast<int>(timeout.count()));
        if (ready <= 0) return false;
        std::array<char, 16> bytes{};
        const auto count = ::recv(fd_, bytes.data(), bytes.size(), 0);
        return count == 0;
    }
    void close() noexcept {
        if (fd_ >= 0) { ::close(fd_); fd_ = -1; }
    }
private:
    int fd_{-1};
    std::string input_;
};

Json handshake(std::string identity = "test-client", std::string token = {},
               bool inlineMedia = false) {
    Json params{{"api_version", 1}, {"client_identity", std::move(identity)},
        {"capabilities", {{"audio", true}, {"image", true}, {"structured_data", true},
                           {"local_file_refs", true}}}};
    if (inlineMedia) params["capabilities"]["inline_media"] = true;
    if (!token.empty()) params["grant"] = std::move(token);
    return {{"jsonrpc", "2.0"}, {"id", 1}, {"method", "gateway.handshake"},
            {"params", std::move(params)}};
}

std::string permissionName(Permission permission) {
    switch (permission) {
    case Permission::readProject: return "readProject";
    case Permission::createBranch: return "createBranch";
    case Permission::writeBranch: return "writeBranch";
    case Permission::writeMain: return "writeMain";
    case Permission::merge: return "merge";
    case Permission::rewind: return "rewind";
    case Permission::importAssets: return "importAssets";
    case Permission::observe: return "observe";
    case Permission::render: return "render";
    case Permission::execute: return "execute";
    }
    return "unknown";
}

struct OwnerQueue {
    struct Task {
        Json request;
        ClientContext client;
        std::stop_token stop;
        GatewayCompletion completion;
    };

    OwnerQueue() : worker([this] { run(); }) {}
    ~OwnerQueue() {
        {
            std::lock_guard lock(mutex);
            ending = true;
        }
        changed.notify_all();
        if (worker.joinable()) worker.join();
    }
    OwnerQueue(const OwnerQueue&) = delete;
    OwnerQueue& operator=(const OwnerQueue&) = delete;

    GatewayDispatchHandler handler() {
        return [this](Json request, ClientContext client, std::stop_token stop,
                      GatewayCompletion completion) {
            {
                std::lock_guard lock(mutex);
                tasks.push_back({std::move(request), std::move(client), stop, std::move(completion)});
            }
            changed.notify_one();
        };
    }

    bool waitFor(std::int64_t id, std::chrono::milliseconds timeout = 1500ms) {
        std::unique_lock lock(mutex);
        return changed.wait_for(lock, timeout, [&] { return seen.contains(id); });
    }
    std::thread::id dispatchThread() const {
        std::lock_guard lock(mutex);
        return lastDispatchThread;
    }
    Json observed() const {
        std::lock_guard lock(mutex);
        return lastResult;
    }
    std::stop_token observedStop() const {
        std::lock_guard lock(mutex);
        return lastStop;
    }
    void finishDeferred() {
        GatewayCompletion completion;
        Json response;
        {
            std::lock_guard lock(mutex);
            completion = std::move(deferred);
            response = deferredResponse;
        }
        if (completion) completion(std::move(response));
    }

private:
    void run() {
        while (true) {
            Task task;
            {
                std::unique_lock lock(mutex);
                changed.wait(lock, [&] { return ending || !tasks.empty(); });
                if (ending && tasks.empty()) return;
                task = std::move(tasks.front());
                tasks.pop_front();
            }
            const auto id = task.request.value("id", Json(nullptr));
            Json result;
            bool returnError = false;
            {
                std::lock_guard lock(mutex);
                lastDispatchThread = std::this_thread::get_id();
                lastStop = task.stop;
                result = {
                    {"client_id", task.client.clientId},
                    {"trusted_user", task.client.trustedUser},
                    {"audio_media_allowed", task.client.audioMediaAllowed},
                    {"image_media_allowed", task.client.imageMediaAllowed},
                    {"inline_media_allowed", task.client.inlineMediaAllowed},
                    {"local_file_refs_allowed", task.client.localFileRefsAllowed},
                    {"permissions", Json::array()},
                    {"readable_branches", Json::array()},
                    {"writable_branches", Json::array()},
                    {"merge_targets", Json::array()},
                    {"request_method", task.request.value("method", std::string{})},
                    {"dispatch_thread", "owner"},
                };
                for (const auto permission : task.client.permissions) result["permissions"].push_back(permissionName(permission));
                for (const auto& branch : task.client.readableBranches) result["readable_branches"].push_back(branch);
                for (const auto& branch : task.client.writableBranches) result["writable_branches"].push_back(branch);
                for (const auto& branch : task.client.mergeTargets) result["merge_targets"].push_back(branch);
                const auto method = task.request.value("method", std::string{});
                const auto params = task.request.value("params", Json::object());
                returnError = method == "inspect" && params.value("return_error", false);
                const auto makeWrappedObservationResult = [](const std::string& observationId) {
                    const bool audio = observationId == "listen-job";
                    const Json media = audio
                        ? Json{{"path", "/private/.observation-cache/listen.wav"},
                               {"artifact_id", "async-listen-artifact"},
                               {"mime_type", "audio/wav"}, {"bytes", 2048}}
                        : Json{{"path", "/private/.observation-cache/observe.png"},
                               {"artifact_id", "async-observe-artifact"},
                               {"mime_type", "image/png"}, {"bytes", 4096}};
                    Json providerResult{{"media", media},
                        {"metadata", {{"media", {{"path", "/private/nested/fake.wav"},
                                                  {"artifact_id", "nested-fake"},
                                                  {"mime_type", "audio/wav"}}}}},
                        {"errors", Json::array({{{"media", {{"path", "/private/error/fake.wav"},
                                                               {"artifact_id", "error-fake"},
                                                               {"mime_type", "audio/wav"}}}}})}};
                    if (audio) providerResult["level"] = {{"peak", 0.3}, {"rms", 0.1}};
                    return Json{{"job_id", observationId}, {"observation_id", observationId},
                                {"result", std::move(providerResult)}};
                };
                const auto makeMediaObservationResult = [](const std::string& observationId) {
                    return Json{
                        {"observation_id", observationId},
                        {"branch", "main"},
                        {"revision", "r1"},
                        {"artifacts", Json::array({
                            Json{{"artifact_id", observationId + "-audio"},
                                 {"mime_type", "audio/wav"}, {"bytes", 1234},
                                 {"path", "/private/jobs/" + observationId + ".wav"}},
                            Json{{"artifact_id", observationId + "-image"},
                                 {"mime_type", "image/png"}, {"bytes", 2345},
                                 {"path", "/private/jobs/" + observationId + ".png"}},
                            Json{{"artifact_id", "conflicting-mime"},
                                 {"mime_type", "audio/wav"}, {"mime", "image/png"},
                                 {"path", "/private/jobs/conflicting-mime.bin"}}
                        })},
                        {"metrics", {{"peak", 0.5}, {"rms", 0.2}}},
                        {"heard", false}
                    };
                };
                if (method == "listen" && params.value("async", false)) {
                    result = {{"accepted", true}, {"job_id", "listen-job"},
                              {"observation_id", "listen-job"}, {"state", "queued"}};
                } else if (method == "listen") {
                    result["media"] = {{"path", "/private/cache/output.wav"},
                                       {"artifact_id", "listen-artifact"},
                                       {"mime_type", "audio/wav"}};
                    result["level"] = {{"peak", 0.5}, {"rms", 0.2}};
                    result["nested"] = {{"artifact", {{"mime_type", "image/png"},
                        {"artifact_id", "spectrum-artifact"},
                        {"bytes", 4096}, {"path", "/private/cache/spectrum.png"}}}};
                    result["metadata"] = {{"media", {{"mime_type", "audio/wav"},
                                                     {"artifact_id", "nested-media"},
                                                     {"path", "/private/cache/nested-media.wav"}}}};
                    result["errors"] = Json::array({{{"media", {{"mime_type", "audio/wav"},
                                                                 {"artifact_id", "error-artifact"},
                                                                 {"path", "/private/cache/error.wav"}}}}});
                } else if (method == "observe" && params.value("async", false)) {
                    result = {{"accepted", true}, {"job_id", "observe-job"},
                              {"observation_id", "observe-job"}, {"state", "queued"}};
                } else if (method == "observe") {
                    result["media"] = {{"path", "/private/cache/arrangement.png"},
                                       {"artifact_id", "observe-artifact"},
                                       {"mime_type", "image/png"}, {"bytes", 8192}};
                } else if (method == "inspect" && params.value("fake_media", false)) {
                    result["media"] = {{"path", "/client/fake.wav"},
                                       {"artifact_id", "client-shaped-id"},
                                       {"mime_type", "audio/wav"},
                                       {"data_base64", "AQID"},
                                       {"bytes", Json::array({65, 66, 67})}};
                } else if (method == "media.chunk") {
                    result = {{"job_id", params.value("job_id", std::string{})},
                              {"artifact_id", params.value("artifact_id", std::string{})},
                              {"offset", params.value("offset", std::uint64_t{0})},
                              {"chunk_bytes", 3}, {"total_bytes", 5},
                              {"mime_type", params.value("artifact_id", std::string{}) ==
                                  "analysis-media-job-image" ? "image/png" : "audio/wav"},
                              {"sha256", std::string(64, '0')},
                              {"data_base64", "AQID"}, {"done", false},
                              {"next_offset", params.value("offset", std::uint64_t{0}) + 3}};
                } else if (method == "analyze") {
                    const std::string jobId = params.value("media_fixture", false)
                        ? "analysis-media-job" : "obs-1";
                    result = {{"accepted", true}, {"job_id", jobId},
                              {"observation_id", jobId}, {"state", "queued"},
                              {"progress", 0.0}};
                } else if (method == "compare") {
                    const std::string jobId = params.value("media_fixture", false)
                        ? "compare-media-job" : "compare-1";
                    result = {{"accepted", true}, {"job_id", jobId},
                              {"observation_id", jobId}, {"state", "queued"}};
                } else if (method == "render") {
                    result = {{"accepted", true}, {"job_id", "render-1"},
                              {"observation_id", "render-1"}, {"state", "queued"}};
                } else if (method == "execute") {
                    result = {{"accepted", true}, {"job_id", "execute-1"},
                              {"observation_id", "execute-1"}, {"state", "queued"}};
                } else if (method == "observation.status") {
                    const auto observationId = params.value("observation_id", std::string{});
                    if (observationId == "listen-job" || observationId == "observe-job") {
                        result = makeWrappedObservationResult(observationId);
                        result["state"] = "completed";
                        result["progress"] = 1.0;
                    } else if (observationId == "analysis-media-job" ||
                               observationId == "compare-media-job") {
                        result = {{"job_id", observationId}, {"observation_id", observationId},
                                  {"state", "completed"}, {"progress", 1.0},
                                  {"result", makeMediaObservationResult(observationId)}};
                    } else {
                        result = {{"job_id", observationId}, {"observation_id", observationId},
                                  {"state", "queued"}, {"progress", 0.25}};
                    }
                } else if (method == "observation.get") {
                    const auto observationId = params.value("observation_id", std::string{});
                    if (observationId == "listen-job" || observationId == "observe-job") {
                        result = makeWrappedObservationResult(observationId);
                    } else if (observationId == "analysis-media-job" ||
                               observationId == "compare-media-job") {
                        result = makeMediaObservationResult(observationId);
                    } else if (observationId == "render-1") {
                        result = {{"observation_id", observationId},
                                  {"artifacts", Json::array({
                                      Json{{"name", "mix.wav"}, {"artifact_id", "render-artifact"},
                                           {"bytes", 1234}, {"path", "/private/render/mix.wav"}},
                                      Json{{"name", "raw.bin"}, {"bytes", Json::array({65, 66, 67})},
                                           {"path", "/private/render/raw.bin"}},
                                      Json{{"name", "tagged.wav"}, {"mime_type", "audio/wav"},
                                           {"artifact_id", "render-tagged"},
                                           {"bytes", 4321}, {"path", "/private/render/tagged.wav"}},
                                      Json{{"name", "invalid.bin"}, {"bytes", -5},
                                           {"path", "/private/render/invalid.bin"}}})},
                                  {"error", {{"media", {{"mime_type", "audio/wav"},
                                                        {"artifact_id", "nested-error"},
                                                        {"path", "/private/render/error.wav"}}}}}};
                    } else if (observationId == "execute-1") {
                        result = {{"observation_id", observationId},
                                  {"proposed_operations", Json::array()},
                                  {"summary", {{"mime_type", "audio/wav"},
                                               {"artifact_id", "execute-artifact"},
                                               {"bytes", 99}, {"path", "/private/execute.wav"}}}};
                    } else {
                        result = {{"observation_id", observationId},
                                  {"branch", "main"}, {"revision", "r1"},
                                  {"metrics", {{"peak", 0.5}, {"rms", 0.2}}},
                                  {"modality_activity", {{"audio", "metrics_only"},
                                                         {"image", "not_requested"},
                                                         {"metrics", "metrics_only"}}},
                                  {"heard", false}};
                    }
                }
                seen.insert(id.is_number_integer() ? id.get<std::int64_t>() : -1);
                lastResult = result;
                if ((method == "inspect" || method == "execute") &&
                    params.value("defer", false)) {
                    deferred = std::move(task.completion);
                    deferredResponse = {{"jsonrpc", "2.0"}, {"id", id}, {"result", result}};
                    changed.notify_all();
                    continue;
                }
            }
            changed.notify_all();
            if (returnError) {
                task.completion({{"jsonrpc", "2.0"}, {"id", id},
                                 {"error", {{"code", -32011},
                                            {"message", "provider error at /private/cache/failure"},
                                            {"data", {{"path", "/private/cache/failure.wav"},
                                                      {"mime_type", "audio/wav"},
                                                      {"nested", {{"path", "/private/cache/nested.wav"}}}}}}}});
            } else if (task.stop.stop_requested()) {
                task.completion({{"jsonrpc", "2.0"}, {"id", id},
                                 {"error", {{"code", -32800}, {"message", "cancelled"}}}});
            } else {
                task.completion({{"jsonrpc", "2.0"}, {"id", id}, {"result", std::move(result)}});
            }
        }
    }

    mutable std::mutex mutex;
    std::condition_variable changed;
    std::deque<Task> tasks;
    bool ending{false};
    std::thread worker;
    std::set<std::int64_t> seen;
    std::thread::id lastDispatchThread;
    std::stop_token lastStop;
    Json lastResult;
    GatewayCompletion deferred;
    Json deferredResponse;
};

GatewayOptions optionsFor(const RuntimeDirectory& directory, std::size_t frameLimit = 4096) {
    GatewayOptions options;
    options.runtimeDirectory = directory.path();
    options.maxFrameBytes = frameLimit;
    return options;
}

} // namespace

TEST_CASE("local gateway negotiates over AF_UNIX and forwards default untrusted scope on owner queue") {
    RuntimeDirectory runtime;
    OwnerQueue owner;
    auto server = LocalGateway::start(optionsFor(runtime), owner.handler());

    struct stat socketStatus{};
    REQUIRE(::stat(server->socketPath().c_str(), &socketStatus) == 0);
    CHECK((socketStatus.st_mode & 0777) == 0600);
    SocketClient preHandshake(server->socketPath());
    preHandshake.send({{"jsonrpc", "2.0"}, {"id", 1}, {"method", "inspect"}, {"params", Json::object()}});
    const auto rejectedBeforeHandshake = preHandshake.receive();
    CHECK(rejectedBeforeHandshake["error"]["data"]["code"] == "HANDSHAKE_REQUIRED");

    SocketClient client(server->socketPath());
    auto clientHandshake = handshake();
    clientHandshake["params"]["client_id"] = "forged-client";
    clientHandshake["params"]["permissions"] = Json::array({"writeMain", "merge"});
    client.send(clientHandshake);
    const auto hello = client.receive();
    REQUIRE(hello.contains("result"));
    const auto sessionId = hello["result"]["session_id"].get<std::string>();
    const auto clientId = hello["result"]["client_id"].get<std::string>();
    CHECK(clientId != "forged-client");
    CHECK(!sessionId.empty());
    CHECK(hello["result"]["api_version"] == 1);
    CHECK(hello["result"]["protocol"]["framing"] == "newline-delimited-utf8");
    CHECK(hello["result"]["capabilities"]["local_file_refs"] == true);
    CHECK(std::find(hello["result"]["methods"].begin(), hello["result"]["methods"].end(), "inspect") !=
          hello["result"]["methods"].end());
    CHECK(hello["result"]["method_versions"]["inspect"] == 1);
    CHECK(hello["result"]["scope"]["shared_monitor"] == false);
    CHECK(hello["result"]["scope"]["audio_media_allowed"] == true);
    CHECK(hello["result"]["scope"]["image_media_allowed"] == true);
    CHECK(hello["result"]["scope"]["inline_media_allowed"] == false);
    CHECK(hello["result"]["scope"]["local_file_refs_allowed"] == true);
    CHECK(hello["result"]["scope"]["trusted_user"] == false);
    CHECK(std::find(hello["result"]["methods"].begin(), hello["result"]["methods"].end(), "gateway.monitor.poll") ==
          hello["result"]["methods"].end());
    CHECK(std::find(hello["result"]["methods"].begin(), hello["result"]["methods"].end(), "listen") ==
          hello["result"]["methods"].end());

    client.send({{"jsonrpc", "2.0"}, {"id", 2}, {"method", "inspect"},
                 {"params", {{"branch", "main"}}}});
    const auto response = client.receive();
    REQUIRE(response.contains("result"));
    CHECK(response["result"]["audio_media_allowed"] == true);
    CHECK(response["result"]["image_media_allowed"] == true);
    CHECK(response["result"]["inline_media_allowed"] == false);
    CHECK(response["result"]["local_file_refs_allowed"] == true);
    CHECK(response["result"]["trusted_user"] == false);
    CHECK(response["result"]["readable_branches"] == Json::array({"main"}));
    CHECK(response["result"]["writable_branches"].empty());
    CHECK(response["result"]["merge_targets"].empty());
    CHECK(std::find(response["result"]["permissions"].begin(), response["result"]["permissions"].end(),
                    "writeMain") == response["result"]["permissions"].end());
    CHECK(std::find(response["result"]["permissions"].begin(), response["result"]["permissions"].end(),
                    "writeBranch") != response["result"]["permissions"].end());
    CHECK(owner.waitFor(2));
    CHECK(owner.dispatchThread() != std::this_thread::get_id());
    SocketClient secondClient(server->socketPath());
    secondClient.send(handshake());
    const auto secondHello = secondClient.receive();
    REQUIRE(secondHello.contains("result"));
    const auto secondClientId = secondHello["result"]["client_id"].get<std::string>();
    CHECK(secondClientId != clientId);
    secondClient.send({{"jsonrpc", "2.0"}, {"id", 22}, {"method", "inspect"},
                       {"params", {{"branch", "main"}}}});
    const auto secondResponse = secondClient.receive();
    REQUIRE(secondResponse.contains("result"));
    CHECK(secondResponse["result"]["client_id"] == secondClientId);
    CHECK(secondResponse["result"]["writable_branches"].empty());
    CHECK(secondResponse["result"]["readable_branches"] == Json::array({"main"}));
    CHECK(owner.waitFor(22));

    client.send({{"jsonrpc", "2.0"}, {"id", 3}, {"method", "gateway.monitor.poll"}, {"params", Json::object()}});
    const auto monitorDenied = client.receive();
    CHECK(monitorDenied["error"]["data"]["code"] == "PERMISSION_DENIED");
    client.send({{"jsonrpc", "2.0"}, {"id", 4}, {"method", "listen"}, {"params", Json::object()}});
    const auto unavailableObservation = client.receive();
    CHECK(unavailableObservation["error"]["data"]["code"] == "METHOD_NOT_AVAILABLE");
    server->stop();
}

TEST_CASE("audio metrics survive while file references are withheld unless negotiated") {
    RuntimeDirectory runtime;
    OwnerQueue owner;
    auto gatewayOptions = optionsFor(runtime, 1024 * 1024);
    gatewayOptions.observationsAvailable = true;
    gatewayOptions.mediaChunkAvailable = true;
    gatewayOptions.capabilities.inlineMedia = true;
    auto server = LocalGateway::start(std::move(gatewayOptions), owner.handler());
    GatewayScope noFileRefScope;
    noFileRefScope.permissions = {Permission::readProject, Permission::observe};
    noFileRefScope.readableBranches = {"main"};
    noFileRefScope.media = {true, true, true, false, true};
    const auto noFileRefGrant = server->issueGrant("no-file-refs", std::move(noFileRefScope));
    SocketClient client(server->socketPath());
    auto hello = handshake(noFileRefGrant.clientIdentity, noFileRefGrant.token, true);
    hello["params"]["capabilities"]["local_file_refs"] = false;
    client.send(hello);
    const auto helloResponse = client.receive();
    CHECK(helloResponse["result"]["capabilities"]["local_file_refs"] == false);
    CHECK(helloResponse["result"]["capabilities"]["inline_media"] == true);
    CHECK(std::find(helloResponse["result"]["methods"].begin(), helloResponse["result"]["methods"].end(), "listen") !=
          helloResponse["result"]["methods"].end());
    CHECK(std::find(helloResponse["result"]["methods"].begin(), helloResponse["result"]["methods"].end(),
                    "observation.status") != helloResponse["result"]["methods"].end());
    client.send({{"jsonrpc", "2.0"}, {"id", 98}, {"method", "listen"}, {"params", Json::object()}});
    const auto withheldListen = client.receive();
    REQUIRE(withheldListen.contains("result"));
    CHECK(!withheldListen["result"]["media"].contains("path"));
    CHECK(withheldListen["result"]["modality_activity"]["audio"] == "generated_not_delivered");
    CHECK(withheldListen["result"]["nested"]["artifact"]["bytes"] == 4096);
    CHECK(!withheldListen["result"]["nested"]["artifact"].contains("path"));
    CHECK(withheldListen["result"]["modality_activity"]["image"] == "not_requested");
    CHECK(withheldListen["result"]["modality_activity"]["metrics"] == "metrics_only");
    CHECK(withheldListen["result"]["modality_activity"]["metrics_delivered"] == true);
    CHECK(withheldListen.dump().find("/private/cache/spectrum.png") == std::string::npos);
    CHECK(withheldListen["result"]["modality_activity"]["heard"] == false);
    CHECK(withheldListen["result"]["modality_activity"]["listening_confirmed"] == false);
    CHECK(withheldListen.dump().find("/private/cache/output.wav") == std::string::npos);
    CHECK(withheldListen.dump().find("/private/cache/nested-media.wav") == std::string::npos);
    CHECK(withheldListen.dump().find("/private/cache/error.wav") == std::string::npos);
    REQUIRE(owner.waitFor(98));
    client.send({{"jsonrpc", "2.0"}, {"id", 100}, {"method", "observe"}, {"params", Json::object()}});
    const auto withheldObserve = client.receive();
    REQUIRE(withheldObserve.contains("result"));
    CHECK(!withheldObserve["result"]["media"].contains("path"));
    CHECK(withheldObserve["result"]["media"]["bytes"] == 8192);
    CHECK(withheldObserve["result"]["modality_activity"]["image"] == "generated_not_delivered");
    CHECK(withheldObserve.dump().find("/private/cache/arrangement.png") == std::string::npos);
    REQUIRE(owner.waitFor(100));


    SocketClient mediaCapable(server->socketPath());
    mediaCapable.send(handshake("with-media"));
    const auto capableHello = mediaCapable.receive();
    CHECK(std::find(capableHello["result"]["methods"].begin(), capableHello["result"]["methods"].end(), "listen") !=
          capableHello["result"]["methods"].end());
    CHECK(std::find(capableHello["result"]["methods"].begin(), capableHello["result"]["methods"].end(), "observe") !=
          capableHello["result"]["methods"].end());
    mediaCapable.send({{"jsonrpc", "2.0"}, {"id", 99}, {"method", "listen"}, {"params", Json::object()}});
    const auto response = mediaCapable.receive();
    REQUIRE(response.contains("result"));
    CHECK(response["result"]["media"]["path"] == "/private/cache/output.wav");
    CHECK(response["result"]["modality_activity"]["audio"] == "local_reference_provided");
    CHECK(response["result"]["modality_activity"]["metrics_delivered"] == true);
    CHECK(response.dump().find("/private/cache/nested-media.wav") == std::string::npos);
    CHECK(response.dump().find("/private/cache/error.wav") == std::string::npos);
    CHECK(owner.waitFor(99));
    mediaCapable.send({{"jsonrpc", "2.0"}, {"id", 101}, {"method", "observe"}, {"params", Json::object()}});
    const auto imageResponse = mediaCapable.receive();
    REQUIRE(imageResponse.contains("result"));
    CHECK(imageResponse["result"]["media"]["path"] == "/private/cache/arrangement.png");
    CHECK(imageResponse["result"]["media"]["bytes"] == 8192);
    CHECK(imageResponse["result"]["modality_activity"]["image"] == "local_reference_provided");
    REQUIRE(owner.waitFor(101));
    server->stop();
}
TEST_CASE("listen and observe are advertised only with authorized modality delivery") {
    RuntimeDirectory runtime;
    OwnerQueue owner;
    auto gatewayOptions = optionsFor(runtime);
    gatewayOptions.observationsAvailable = true;
    gatewayOptions.analyzeAvailable = true;
    gatewayOptions.compareAvailable = true;
    gatewayOptions.capabilities.inlineMedia = true;
    auto server = LocalGateway::start(std::move(gatewayOptions), owner.handler());

    const auto checkMethods = [&](const std::string& identity, GatewayScope scope,
                                  bool inlineMedia, bool expectListen, bool expectObserve) {
        scope.permissions = {Permission::readProject, Permission::observe};
        scope.readableBranches = {"main"};
        const auto grant = server->issueGrant(identity, std::move(scope));
        SocketClient client(server->socketPath());
        client.send(handshake(grant.clientIdentity, grant.token, inlineMedia));
        const auto hello = client.receive();
        REQUIRE(hello.contains("result"));
        const auto& methods = hello["result"]["methods"];
        CHECK((std::find(methods.begin(), methods.end(), "listen") != methods.end()) == expectListen);
        CHECK((std::find(methods.begin(), methods.end(), "observe") != methods.end()) == expectObserve);
        CHECK(std::find(methods.begin(), methods.end(), "media.chunk") == methods.end());
        CHECK(std::find(methods.begin(), methods.end(), "analyze") != methods.end());
        CHECK(std::find(methods.begin(), methods.end(), "compare") != methods.end());
        CHECK(std::find(methods.begin(), methods.end(), "observation.status") != methods.end());
    };

    GatewayScope noTransport;
    noTransport.media = {true, true, true, false, false};
    checkMethods("no-media-route", noTransport, false, false, false);

    GatewayScope noModalities;
    noModalities.media = {false, false, true, true, true};
    checkMethods("no-media-modalities", noModalities, true, false, false);

    GatewayScope inlineAudioOnly;
    inlineAudioOnly.media = {true, false, true, false, true};
    checkMethods("inline-audio-without-chunks", inlineAudioOnly, true, false, false);

    GatewayScope chunkOnly;
    chunkOnly.media = {true, true, true, false, true};
    checkMethods("chunk-only-unavailable", chunkOnly, true, false, false);

    GatewayScope localImageOnly;
    localImageOnly.media = {false, true, true, true, false};
    checkMethods("local-image-only", localImageOnly, false, false, true);
    server->stop();
}

TEST_CASE("inline-only listen and observe stay hidden when media chunks have no usable budget") {
    RuntimeDirectory runtime;
    OwnerQueue owner;
    auto gatewayOptions = optionsFor(runtime, 4096);
    gatewayOptions.observationsAvailable = true;
    gatewayOptions.mediaChunkAvailable = true;
    gatewayOptions.capabilities.inlineMedia = true;
    auto server = LocalGateway::start(std::move(gatewayOptions), owner.handler());
    GatewayScope scope;
    scope.permissions = {Permission::readProject, Permission::observe};
    scope.readableBranches = {"main"};
    scope.media = {true, true, true, false, true};
    const auto grant = server->issueGrant("no-chunk-budget", std::move(scope));
    SocketClient client(server->socketPath());
    client.send(handshake(grant.clientIdentity, grant.token, true));
    const auto hello = client.receive();
    REQUIRE(hello.contains("result"));
    const auto& methods = hello["result"]["methods"];
    CHECK(std::find(methods.begin(), methods.end(), "listen") == methods.end());
    CHECK(std::find(methods.begin(), methods.end(), "observe") == methods.end());
    CHECK(std::find(methods.begin(), methods.end(), "media.chunk") == methods.end());
    server->stop();
}

TEST_CASE("inspect metadata and nested RPC errors never hand off media references") {
    RuntimeDirectory runtime;
    OwnerQueue owner;
    auto gatewayOptions = optionsFor(runtime);
    gatewayOptions.observationsAvailable = true;
    auto server = LocalGateway::start(std::move(gatewayOptions), owner.handler());
    SocketClient client(server->socketPath());
    client.send(handshake("metadata-client"));
    REQUIRE(client.receive().contains("result"));

    client.send({{"jsonrpc", "2.0"}, {"id", 52}, {"method", "inspect"},
                 {"params", {{"fake_media", true}}}});
    const auto inspect = client.receive();
    REQUIRE(inspect.contains("result"));
    CHECK(inspect["result"]["media"]["mime_type"] == "audio/wav");
    CHECK(!inspect["result"]["media"].contains("path"));
    CHECK(!inspect["result"]["media"].contains("data_base64"));
    CHECK(!inspect["result"]["media"].contains("bytes"));
    CHECK(inspect.dump().find("/client/fake.wav") == std::string::npos);
    REQUIRE(owner.waitFor(52));

    client.send({{"jsonrpc", "2.0"}, {"id", 53}, {"method", "inspect"},
                 {"params", {{"return_error", true}}}});
    const auto error = client.receive();
    REQUIRE(error.contains("error"));
    CHECK(!error.dump().contains("/private/cache"));
    CHECK(!error.dump().contains("path"));
    REQUIRE(owner.waitFor(53));
    server->stop();
}

TEST_CASE("render and execute use revocable trusted job grants with path-free typed summaries") {
    RuntimeDirectory runtime;
    OwnerQueue owner;
    std::mutex activityMutex;
    std::condition_variable activityChanged;
    std::vector<divisi::GatewayActivityEvent> activities;
    auto gatewayOptions = optionsFor(runtime, 1024 * 1024);
    gatewayOptions.requireGrant = true;
    gatewayOptions.renderAvailable = true;
    gatewayOptions.executeAvailable = true;
    gatewayOptions.activityHandler = [&](divisi::GatewayActivityEvent event) {
        std::lock_guard lock(activityMutex);
        activities.push_back(std::move(event));
        activityChanged.notify_all();
    };
    auto server = LocalGateway::start(std::move(gatewayOptions), owner.handler());
    const auto waitActivities = [&](std::size_t count) {
        std::unique_lock lock(activityMutex);
        return activityChanged.wait_for(lock, 1s, [&] { return activities.size() >= count; });
    };

    GatewayScope missingRenderAuthority;
    missingRenderAuthority.permissions = {Permission::readProject, Permission::render};
    missingRenderAuthority.readableBranches = {"main"};
    CHECK_THROWS_AS((void)server->issueGrant("missing-render-authority", missingRenderAuthority),
                    std::invalid_argument);

    auto renderRevocation = std::make_shared<divisi::JobRevocation>();
    auto renderAuthorityResult = divisi::JobAuthority::issueForTrustedGate(
        runtime.path(), false, renderRevocation);
    REQUIRE(renderAuthorityResult.has_value());
    GatewayScope renderScope;
    renderScope.permissions = {Permission::readProject, Permission::render};
    renderScope.readableBranches = {"main"};
    renderScope.jobAuthority = *renderAuthorityResult;
    renderScope.jobRevocation = renderRevocation;
    const auto renderGrant = server->issueGrant("render-client", renderScope);

    SocketClient renderClient(server->socketPath());
    renderClient.send(handshake(renderGrant.clientIdentity, renderGrant.token));
    const auto renderHello = renderClient.receive();
    REQUIRE(renderHello.contains("result"));
    CHECK(renderHello["result"]["client_id"] == renderGrant.clientId);
    CHECK(std::find(renderHello["result"]["methods"].begin(), renderHello["result"]["methods"].end(),
                    "render") != renderHello["result"]["methods"].end());
    CHECK(std::find(renderHello["result"]["methods"].begin(), renderHello["result"]["methods"].end(),
                    "execute") == renderHello["result"]["methods"].end());
    renderClient.send({{"jsonrpc", "2.0"}, {"id", 60}, {"method", "render"},
                       {"params", {{"branch", "main"}, {"revision", "r1"}}}});
    const auto renderAccepted = renderClient.receive();
    REQUIRE(renderAccepted.contains("result"));
    CHECK(renderAccepted["result"]["accepted"] == true);
    REQUIRE(owner.waitFor(60));
    renderClient.send({{"jsonrpc", "2.0"}, {"id", 61}, {"method", "observation.get"},
                       {"params", {{"observation_id", "render-1"}}}});
    const auto renderResult = renderClient.receive();
    REQUIRE_MESSAGE(renderResult.contains("result"), renderResult.dump());
    CHECK(renderResult["result"]["artifacts"][0]["bytes"] == 1234);
    CHECK(!renderResult["result"]["artifacts"][0].contains("path"));
    CHECK(!renderResult["result"]["artifacts"][1].contains("bytes"));
    CHECK(!renderResult["result"]["artifacts"][1].contains("path"));
    CHECK(renderResult["result"]["artifacts"][2]["bytes"] == 4321);
    CHECK(!renderResult["result"]["artifacts"][2].contains("path"));
    CHECK(!renderResult["result"]["artifacts"][3].contains("bytes"));
    CHECK(!renderResult["result"]["artifacts"][3].contains("path"));
    CHECK(!renderResult["result"]["error"]["media"].contains("path"));
    CHECK(renderResult.dump().find("/private/render") == std::string::npos);
    CHECK(!renderResult["result"].contains("modality_activity"));
    REQUIRE(owner.waitFor(61));
    REQUIRE(waitActivities(3));
    {
        std::lock_guard lock(activityMutex);
        CHECK(activities[1].method == "render");
        CHECK(activities[1].stage == divisi::GatewayActivityStage::jobAccepted);
        CHECK(activities[2].method == "observation.get");
        CHECK(activities[2].sourceMethod == std::optional<std::string>{"render"});
        CHECK(activities[2].stage == divisi::GatewayActivityStage::resultDelivered);
        CHECK(activities[2].modalityActivity.audioDelivery ==
              divisi::GatewayModalityDelivery::notRequested);
        CHECK(!activities[2].modalityActivity.metricsDelivered);
    }

    auto badExecuteRevocation = std::make_shared<divisi::JobRevocation>();
    auto badExecuteAuthority = divisi::JobAuthority::issueForTrustedGate(
        std::nullopt, false, badExecuteRevocation);
    REQUIRE(badExecuteAuthority.has_value());
    GatewayScope nonScriptExecute;
    nonScriptExecute.permissions = {Permission::readProject, Permission::createBranch,
                                    Permission::writeBranch, Permission::execute};
    nonScriptExecute.readableBranches = {"main", "candidate-a"};
    nonScriptExecute.writableBranches = {"candidate-a"};
    nonScriptExecute.jobAuthority = *badExecuteAuthority;
    nonScriptExecute.jobRevocation = badExecuteRevocation;
    CHECK_THROWS_AS((void)server->issueGrant("non-script-execute", nonScriptExecute),
                    std::invalid_argument);

    auto executeRevocation = std::make_shared<divisi::JobRevocation>();
    auto executeAuthorityResult = divisi::JobAuthority::issueForTrustedGate(
        std::nullopt, true, executeRevocation);
    REQUIRE(executeAuthorityResult.has_value());
    GatewayScope executeScope;
    executeScope.permissions = {Permission::readProject, Permission::createBranch,
                                Permission::writeBranch, Permission::execute};
    executeScope.readableBranches = {"main", "candidate-a"};
    executeScope.writableBranches = {"candidate-a"};
    executeScope.jobAuthority = *executeAuthorityResult;
    executeScope.jobRevocation = executeRevocation;
    const auto executeGrant = server->issueGrant("execute-client", executeScope);
    SocketClient executeClient(server->socketPath());
    executeClient.send(handshake(executeGrant.clientIdentity, executeGrant.token));
    const auto executeHello = executeClient.receive();
    REQUIRE(executeHello.contains("result"));
    CHECK(std::find(executeHello["result"]["methods"].begin(), executeHello["result"]["methods"].end(),
                    "execute") != executeHello["result"]["methods"].end());
    CHECK(std::find(executeHello["result"]["methods"].begin(), executeHello["result"]["methods"].end(),
                    "render") == executeHello["result"]["methods"].end());
    executeClient.send({{"jsonrpc", "2.0"}, {"id", 62}, {"method", "execute"},
                        {"params", {{"branch", "candidate-a"}, {"revision", "r1"},
                                    {"proposed_operations", Json::array()}}}});
    const auto executeAccepted = executeClient.receive();
    REQUIRE(executeAccepted.contains("result"));
    CHECK(executeAccepted["result"]["accepted"] == true);
    REQUIRE(owner.waitFor(62));
    executeClient.send({{"jsonrpc", "2.0"}, {"id", 63}, {"method", "observation.get"},
                        {"params", {{"observation_id", "execute-1"}}}});
    const auto executeResult = executeClient.receive();
    REQUIRE(executeResult.contains("result"));
    CHECK(executeResult["result"]["summary"]["bytes"] == 99);
    CHECK(!executeResult["result"]["summary"].contains("path"));
    CHECK(executeResult.dump().find("/private/execute.wav") == std::string::npos);
    CHECK(!executeResult["result"].contains("modality_activity"));
    REQUIRE(owner.waitFor(63));
    REQUIRE(waitActivities(6));
    {
        std::lock_guard lock(activityMutex);
        CHECK(activities[5].method == "observation.get");
        CHECK(activities[5].sourceMethod == std::optional<std::string>{"execute"});
        CHECK(activities[5].stage == divisi::GatewayActivityStage::resultDelivered);
        CHECK(activities[5].modalityActivity.audioDelivery ==
              divisi::GatewayModalityDelivery::notRequested);
        CHECK(!activities[5].modalityActivity.metricsDelivered);
    }

    executeClient.send({{"jsonrpc", "2.0"}, {"id", 64}, {"method", "execute"},
                        {"params", {{"branch", "candidate-a"}, {"defer", true}}}});
    REQUIRE(owner.waitFor(64));
    executeClient.send({{"jsonrpc", "2.0"}, {"method", "notifications/cancelled"},
                        {"params", {{"requestId", 64}, {"reason", "stop script"}}}});
    const auto cancelled = executeClient.receive();
    CHECK(cancelled["id"] == 64);
    CHECK(cancelled["error"]["code"] == -32800);
    CHECK(owner.observedStop().stop_requested());
    owner.finishDeferred();

    executeClient.send({{"jsonrpc", "2.0"}, {"id", 65}, {"method", "execute"},
                        {"params", {{"branch", "candidate-a"}, {"defer", true}}}});
    REQUIRE(owner.waitFor(65));
    const auto revokedStop = owner.observedStop();
    CHECK(server->revokeGrant(executeGrant.token));
    CHECK(executeRevocation->revoked());
    CHECK(executeClient.waitForEof());
    CHECK(revokedStop.stop_requested());
    owner.finishDeferred();
    server->stop();
}


TEST_CASE("requireGrant wins over anonymous scope and revocation is synchronous for its stable client") {
    RuntimeDirectory runtime;
    OwnerQueue owner;
    struct Release { std::string clientId; std::string reason; std::uint64_t epoch; };
    std::mutex releaseMutex;
    std::vector<Release> releases;
    auto gatewayOptions = optionsFor(runtime);
    gatewayOptions.requireGrant = true;
    gatewayOptions.runtimeEpoch = 42;
    GatewayScope anonymous;
    anonymous.permissions = {Permission::readProject, Permission::writeMain};
    anonymous.readableBranches = {"main"};
    gatewayOptions.defaultScope = anonymous;
    gatewayOptions.releaseClientHandler = [&](std::string clientId, std::string reason, std::uint64_t epoch) {
        std::lock_guard lock(releaseMutex);
        releases.push_back({std::move(clientId), std::move(reason), epoch});
    };
    auto server = LocalGateway::start(std::move(gatewayOptions), owner.handler());

    SocketClient noCredential(server->socketPath());
    noCredential.send(handshake("missing"));
    const auto missing = noCredential.receive();
    CHECK(missing["error"]["data"]["code"] == "GRANT_REQUIRED");
    SocketClient badCredential(server->socketPath());
    auto invalidHandshake = handshake("forged");
    invalidHandshake["params"]["grant"] = "invalid-token";
    badCredential.send(invalidHandshake);
    const auto invalid = badCredential.receive();
    CHECK(invalid["error"]["data"]["code"] == "INVALID_GRANT");

    GatewayScope scope;
    scope.permissions = {Permission::readProject};
    scope.readableBranches = {"main"};
    const auto grant = server->issueGrant("trusted-ui-user", scope);
    SocketClient client(server->socketPath());
    client.send(handshake(grant.clientIdentity, grant.token));
    const auto hello = client.receive();
    REQUIRE(hello.contains("result"));
    const auto clientId = hello["result"]["client_id"].get<std::string>();
    CHECK(clientId == grant.clientId);
    CHECK(server->runtimeEpoch() == 42);
    CHECK(std::find(hello["result"]["methods"].begin(), hello["result"]["methods"].end(), "edit") ==
          hello["result"]["methods"].end());
    CHECK(std::find(hello["result"]["methods"].begin(), hello["result"]["methods"].end(), "gateway.monitor.poll") ==
          hello["result"]["methods"].end());
    client.send({{"jsonrpc", "2.0"}, {"id", 2}, {"method", "inspect"}, {"params", {{"branch", "main"}}}});
    REQUIRE(client.receive().contains("result"));
    REQUIRE(owner.waitFor(2));
    CHECK(server->revokeGrant(grant.token));
    CHECK(client.waitForEof());
    {
        std::lock_guard lock(releaseMutex);
        REQUIRE(releases.size() == 1);
        CHECK(releases[0].clientId == clientId);
        CHECK(releases[0].reason == "GRANT_REVOKED");
        CHECK(releases[0].epoch == 42);
    }
    server->stop();
}

TEST_CASE("project replacement releases active anonymous and offline grant clients at the old epoch") {
    RuntimeDirectory runtime;
    OwnerQueue owner;
    struct Release { std::string clientId; std::string reason; std::uint64_t epoch; };
    std::mutex releaseMutex;
    std::vector<Release> releases;
    std::vector<std::pair<std::string, bool>> terminalKinds;
    auto gatewayOptions = optionsFor(runtime);
    gatewayOptions.runtimeEpoch = 5;
    gatewayOptions.releaseClientHandler = [&](std::string clientId, std::string reason, std::uint64_t epoch) {
        std::lock_guard lock(releaseMutex);
        releases.push_back({std::move(clientId), std::move(reason), epoch});
    };
    gatewayOptions.clientTerminalHandler = [&](std::string clientId, std::string,
                                                std::uint64_t, bool reconnectable) {
        std::lock_guard lock(releaseMutex);
        terminalKinds.emplace_back(std::move(clientId), reconnectable);
    };
    auto server = LocalGateway::start(std::move(gatewayOptions), owner.handler());
    SocketClient anonymous(server->socketPath());
    anonymous.send(handshake("active-anonymous"));
    const auto hello = anonymous.receive();
    REQUIRE(hello.contains("result"));
    const auto anonymousId = hello["result"]["client_id"].get<std::string>();
    GatewayScope scope;
    scope.permissions = {Permission::readProject};
    scope.readableBranches = {"main"};
    const auto offlineGrant = server->issueGrant("offline-client", scope);
    CHECK(server->invalidateProject(6));
    CHECK(server->runtimeEpoch() == 6);
    CHECK(anonymous.waitForEof());
    CHECK(!server->invalidateProject(6));
    {
        std::lock_guard lock(releaseMutex);
        REQUIRE(releases.size() == 2);
        std::set<std::string> ids;
        for (const auto& release : releases) {
            CHECK(release.reason == "PROJECT_REPLACED");
            CHECK(release.epoch == 5);
            ids.insert(release.clientId);
        }
        CHECK(ids.contains(anonymousId));
        CHECK(std::any_of(terminalKinds.begin(), terminalKinds.end(), [&](const auto& item) {
            return item.first == anonymousId && !item.second;
        }));
        const auto offlineId = std::find_if(ids.begin(), ids.end(), [&](const std::string& id) {
            return id != anonymousId;
        });
        REQUIRE(offlineId != ids.end());
        CHECK(offlineId->starts_with("gateway-grant-"));
        CHECK(std::any_of(terminalKinds.begin(), terminalKinds.end(), [&](const auto& item) {
            return item.first == *offlineId && item.second;
        }));
    }
    CHECK(offlineGrant.token.size() == 64);
    const auto resumedGrant = server->issueGrant("new-project-client", scope);
    SocketClient newProject(server->socketPath());
    newProject.send(handshake(resumedGrant.clientIdentity, resumedGrant.token));
    const auto resumed = newProject.receive();
    REQUIRE(resumed.contains("result"));
    CHECK(resumed["result"]["project_epoch"] == 6);
    CHECK(resumed["result"]["monitor_epoch"] != hello["result"]["monitor_epoch"]);
    newProject.close();
    server->stop();
}

TEST_CASE("gateway admission can fail closed while bounded disconnect cleanup is pending") {
    RuntimeDirectory runtime;
    OwnerQueue owner;
    auto gatewayOptions = optionsFor(runtime);
    gatewayOptions.clientConnectionAdmissionHandler =
        [](std::string_view, std::uint64_t, bool) { return false; };
    auto server = LocalGateway::start(std::move(gatewayOptions), owner.handler());
    SocketClient client(server->socketPath());
    client.send(handshake("admission-check"));
    const auto response = client.receive();
    REQUIRE(response.contains("error"));
    CHECK(response["error"]["data"]["code"] == "RESOURCE_LIMIT");
    server->stop();
}

TEST_CASE("closing one grant connection leaves another live client resumable") {
    RuntimeDirectory runtime;
    OwnerQueue owner;
    struct Release { std::string clientId; std::string reason; std::uint64_t epoch; };
    std::mutex releaseMutex;
    std::vector<Release> releases;
    auto gatewayOptions = optionsFor(runtime);
    gatewayOptions.requireGrant = true;
    gatewayOptions.runtimeEpoch = 9;
    gatewayOptions.releaseClientHandler = [&](std::string clientId, std::string reason,
                                               std::uint64_t epoch) {
        std::lock_guard lock(releaseMutex);
        releases.push_back({std::move(clientId), std::move(reason), epoch});
    };
    auto server = LocalGateway::start(std::move(gatewayOptions), owner.handler());
    GatewayScope scope;
    scope.permissions = {Permission::readProject};
    scope.readableBranches = {"main"};
    const auto grant = server->issueGrant("resume-client", scope);

    SocketClient first(server->socketPath());
    first.send(handshake(grant.clientIdentity, grant.token));
    const auto firstHello = first.receive();
    REQUIRE(firstHello.contains("result"));
    CHECK(firstHello["result"]["client_id"] == grant.clientId);
    {
        std::lock_guard lock(releaseMutex);
        CHECK(releases.empty());
    }

    SocketClient resumed(server->socketPath());
    resumed.send(handshake(grant.clientIdentity, grant.token));
    const auto resumedHello = resumed.receive();
    REQUIRE(resumedHello.contains("result"));
    CHECK(resumedHello["result"]["client_id"] == grant.clientId);
    first.close(); // A CLI-like duplicate session must not release this live grant client.
    resumed.send({{"jsonrpc", "2.0"}, {"id", 97}, {"method", "inspect"},
                  {"params", {{"branch", "main"}}}});
    REQUIRE(resumed.receive().contains("result"));
    REQUIRE(owner.waitFor(97));
    {
        std::lock_guard lock(releaseMutex);
        CHECK(releases.empty());
    }

    CHECK(server->revokeGrant(grant.token));
    CHECK(resumed.waitForEof());
    {
        std::lock_guard lock(releaseMutex);
        REQUIRE(releases.size() == 1);
        CHECK(releases[0].clientId == grant.clientId);
        CHECK(releases[0].reason == "GRANT_REVOKED");
        CHECK(releases[0].epoch == 9);
    }
    const auto offlineGrant = server->issueGrant("offline-revoked", scope);
    CHECK(server->revokeGrant(offlineGrant.token));
    {
        std::lock_guard lock(releaseMutex);
        REQUIRE(releases.size() == 2);
        CHECK(releases[1].clientId == offlineGrant.clientId);
        CHECK(releases[1].reason == "GRANT_REVOKED");
        CHECK(releases[1].epoch == 9);
    }
    server->stop();
}


TEST_CASE("host-selected anonymous default scope is clamped and cannot mutate main or receive monitoring") {
    RuntimeDirectory runtime;
    OwnerQueue owner;
    auto gatewayOptions = optionsFor(runtime);
    gatewayOptions.defaultScope = GatewayScope{
        .permissions = {Permission::readProject, Permission::createBranch, Permission::writeBranch,
                        Permission::writeMain, Permission::merge, Permission::rewind,
                        Permission::importAssets, Permission::observe, Permission::render, Permission::execute},
        .readableBranches = {"main", "candidate-a"},
        .writableBranches = {"main", "candidate-a"},
        .mergeTargets = {"main"},
        .media = {true, true, true, true, true},
        .jobAuthority = {},
        .jobRevocation = {},
        .liveEditScope = {},
        .sharedMonitor = true,
    };
    gatewayOptions.capabilities.inlineMedia = true;
    gatewayOptions.observationsAvailable = true;
    gatewayOptions.findAvailable = true;
    gatewayOptions.analyzeAvailable = true;
    gatewayOptions.compareAvailable = true;
    gatewayOptions.renderAvailable = true;
    gatewayOptions.executeAvailable = true;
    gatewayOptions.mediaChunkAvailable = true;
    gatewayOptions.tapAvailable = true;
    auto server = LocalGateway::start(std::move(gatewayOptions), owner.handler());
    SocketClient client(server->socketPath());
    client.send(handshake("anonymous-compat", {}, true));
    const auto hello = client.receive();
    REQUIRE(hello.contains("result"));
    CHECK(hello["result"]["capabilities"]["audio"] == false);
    CHECK(hello["result"]["capabilities"]["image"] == false);
    CHECK(hello["result"]["capabilities"]["local_file_refs"] == false);
    CHECK(hello["result"]["capabilities"]["inline_media"] == false);
    CHECK(hello["result"]["scope"]["shared_monitor"] == false);
    CHECK(hello["result"]["scope"]["audio_media_allowed"] == false);
    CHECK(hello["result"]["scope"]["image_media_allowed"] == false);
    CHECK(hello["result"]["scope"]["inline_media_allowed"] == false);
    CHECK(hello["result"]["scope"]["local_file_refs_allowed"] == false);
    CHECK(hello["result"]["scope"]["writable_branches"] == Json::array({"candidate-a"}));
    CHECK(hello["result"]["scope"]["merge_targets"].empty());
    for (const auto permission : {"writeMain", "merge", "importAssets", "observe", "render", "execute"}) {
        CHECK(std::find(hello["result"]["scope"]["permissions"].begin(),
                        hello["result"]["scope"]["permissions"].end(), permission) ==
              hello["result"]["scope"]["permissions"].end());
    }
    for (const auto method : {"listen", "observe", "analyze", "compare", "render", "execute",
                              "media.chunk", "tap.start", "gateway.focus", "gateway.monitor.poll"}) {
        CHECK(std::find(hello["result"]["methods"].begin(), hello["result"]["methods"].end(), method) ==
              hello["result"]["methods"].end());
    }
    client.send({{"jsonrpc", "2.0"}, {"id", 3}, {"method", "inspect"}, {"params", {{"branch", "main"}}}});
    const auto result = client.receive();
    REQUIRE(result.contains("result"));
    CHECK(std::find(result["result"]["permissions"].begin(), result["result"]["permissions"].end(),
                    "writeMain") == result["result"]["permissions"].end());
    CHECK(result["result"]["writable_branches"] == Json::array({"candidate-a"}));
    CHECK(result["result"]["audio_media_allowed"] == false);
    CHECK(result["result"]["image_media_allowed"] == false);
    CHECK(result["result"]["inline_media_allowed"] == false);
    CHECK(result["result"]["local_file_refs_allowed"] == false);
    CHECK(owner.waitFor(3));
    server->stop();
}

TEST_CASE("media.chunk is a negotiated bounded handoff and activity records chunks only after send") {
    RuntimeDirectory runtime;
    OwnerQueue owner;
    std::mutex activityMutex;
    std::condition_variable activityChanged;
    std::vector<divisi::GatewayActivityEvent> activities;
    auto gatewayOptions = optionsFor(runtime, 1024 * 1024);
    gatewayOptions.observationsAvailable = true;
    gatewayOptions.analyzeAvailable = true;
    gatewayOptions.mediaChunkAvailable = true;
    gatewayOptions.capabilities.inlineMedia = true;
    gatewayOptions.activityHandler = [&](divisi::GatewayActivityEvent event) {
        std::lock_guard lock(activityMutex);
        activities.push_back(std::move(event));
        activityChanged.notify_all();
    };
    auto server = LocalGateway::start(std::move(gatewayOptions), owner.handler());
    GatewayScope scope;
    scope.permissions = {Permission::readProject, Permission::observe};
    scope.readableBranches = {"main"};
    scope.media = {true, true, true, true, true};
    const auto grant = server->issueGrant("inline-media-client", scope);
    SocketClient client(server->socketPath());
    client.send(handshake(grant.clientIdentity, grant.token, true));
    const auto hello = client.receive();
    REQUIRE(hello.contains("result"));
    CHECK(hello["result"]["capabilities"]["inline_media"] == true);
    CHECK(std::find(hello["result"]["methods"].begin(), hello["result"]["methods"].end(), "media.chunk") !=
          hello["result"]["methods"].end());
    CHECK(std::find(hello["result"]["methods"].begin(), hello["result"]["methods"].end(), "listen") !=
          hello["result"]["methods"].end());
    CHECK(std::find(hello["result"]["methods"].begin(), hello["result"]["methods"].end(), "observe") !=
          hello["result"]["methods"].end());
    client.send({{"jsonrpc", "2.0"}, {"id", 6}, {"method", "analyze"},
                 {"params", {{"idempotency_key", "inline-analysis"}, {"branch", "main"},
                             {"revision", "r1"}, {"start_frame", 0}, {"end_frame", 64}}}});
    const auto accepted = client.receive();
    REQUIRE(accepted.contains("result"));
    CHECK(accepted["result"]["accepted"] == true);
    REQUIRE(owner.waitFor(6));
    client.send({{"jsonrpc", "2.0"}, {"id", 7}, {"method", "media.chunk"},
                 {"params", {{"job_id", "obs-1"}, {"artifact_id", "artifact-1"},
                             {"offset", 0}, {"max_bytes", 3}}}});
    const auto chunk = client.receive();
    REQUIRE(chunk.contains("result"));
    CHECK(chunk["result"]["data_base64"] == "AQID");
    CHECK(chunk["result"]["done"] == false);
    CHECK(chunk["result"]["next_offset"] == 3);
    CHECK(chunk["result"].size() == 10);
    CHECK(chunk.dump().find("path") == std::string::npos);
    {
        std::unique_lock lock(activityMutex);
        REQUIRE(activityChanged.wait_for(lock, 1s, [&] { return activities.size() >= 3; }));
        const auto& acceptedActivity = activities[1];
        CHECK(acceptedActivity.method == "analyze");
        CHECK(acceptedActivity.sourceMethod == std::optional<std::string>{"analyze"});
        CHECK(acceptedActivity.stage == divisi::GatewayActivityStage::jobAccepted);
        CHECK(acceptedActivity.modalityActivity.metricsDelivered == false);
        CHECK(acceptedActivity.modalityActivity.audioDelivery == divisi::GatewayModalityDelivery::notRequested);
        const auto& activity = activities.back();
        CHECK(activity.kind == divisi::GatewayActivityKind::rpcResponse);
        CHECK(activity.method == "media.chunk");
        CHECK(activity.sourceMethod == std::optional<std::string>{"analyze"});
        CHECK(activity.stage == divisi::GatewayActivityStage::resultDelivered);
        CHECK(activity.success);
        CHECK(activity.modalityActivity.audioDelivery == divisi::GatewayModalityDelivery::chunksDelivered);
        CHECK(activity.modalityActivity.metricsDelivered == false);
        CHECK(activity.modalityActivity.heard == false);
    }
    CHECK(owner.waitFor(7));
    server->stop();
}

TEST_CASE("queued analysis gains provenance only when same-owner get delivers real NoAudio metrics") {
    RuntimeDirectory runtime;
    OwnerQueue owner;
    std::mutex activityMutex;
    std::condition_variable activityChanged;
    std::vector<divisi::GatewayActivityEvent> activities;
    auto gatewayOptions = optionsFor(runtime, 1024 * 1024);
    gatewayOptions.observationsAvailable = true;
    gatewayOptions.analyzeAvailable = true;
    gatewayOptions.activityHandler = [&](divisi::GatewayActivityEvent event) {
        std::lock_guard lock(activityMutex);
        activities.push_back(std::move(event));
        activityChanged.notify_all();
    };
    auto server = LocalGateway::start(std::move(gatewayOptions), owner.handler());
    GatewayScope scope;
    scope.permissions = {Permission::readProject, Permission::observe};
    scope.readableBranches = {"main"};
    const auto grant = server->issueGrant("metrics-client", scope);
    SocketClient client(server->socketPath());
    auto helloRequest = handshake(grant.clientIdentity, grant.token);
    helloRequest["params"]["capabilities"]["audio"] = false;
    helloRequest["params"]["capabilities"]["image"] = false;
    helloRequest["params"]["capabilities"]["local_file_refs"] = false;
    client.send(helloRequest);
    const auto hello = client.receive();
    REQUIRE(hello.contains("result"));
    CHECK(hello["result"]["client_id"] == grant.clientId);
    CHECK(hello["result"]["capabilities"]["audio"] == false);

    client.send({{"jsonrpc", "2.0"}, {"id", 31}, {"method", "analyze"},
                 {"params", {{"idempotency_key", "metric-op-1"}, {"branch", "main"},
                             {"revision", "r1"}, {"start_frame", 0}, {"end_frame", 64},
                             {"outputs", Json::array({"metrics"})}}}});
    const auto accepted = client.receive();
    REQUIRE(accepted.contains("result"));
    CHECK(accepted["result"]["accepted"] == true);
    REQUIRE(owner.waitFor(31));
    {
        std::unique_lock lock(activityMutex);
        REQUIRE(activityChanged.wait_for(lock, 1s, [&] { return activities.size() >= 2; }));
        CHECK(activities[1].method == "analyze");
        CHECK(activities[1].sourceMethod == std::optional<std::string>{"analyze"});
        CHECK(activities[1].stage == divisi::GatewayActivityStage::jobAccepted);
        CHECK(activities[1].modalityActivity.metricsDelivered == false);
        CHECK(activities[1].modalityActivity.audioDelivery == divisi::GatewayModalityDelivery::notRequested);
    }

    client.send({{"jsonrpc", "2.0"}, {"id", 32}, {"method", "observation.status"},
                 {"params", {{"observation_id", "obs-1"}}}});
    const auto queued = client.receive();
    REQUIRE(queued.contains("result"));
    CHECK(queued["result"]["state"] == "queued");
    REQUIRE(owner.waitFor(32));
    {
        std::unique_lock lock(activityMutex);
        REQUIRE(activityChanged.wait_for(lock, 1s, [&] { return activities.size() >= 3; }));
        const auto& statusEvent = activities.back();
        CHECK(statusEvent.method == "observation.status");
        CHECK(statusEvent.sourceMethod == std::optional<std::string>{"analyze"});
        CHECK(statusEvent.stage == divisi::GatewayActivityStage::jobStatus);
        CHECK(statusEvent.modalityActivity.metricsDelivered == false);
    }

    client.send({{"jsonrpc", "2.0"}, {"id", 33}, {"method", "observation.get"},
                 {"params", {{"observation_id", "obs-1"}}}});
    const auto actual = client.receive();
    REQUIRE(actual.contains("result"));
    CHECK(actual["result"]["metrics"]["peak"] == 0.5);
    CHECK(actual["result"]["modality_activity"]["audio"] == "metrics_only");
    CHECK(actual["result"]["modality_activity"]["metrics_delivered"] == true);
    CHECK(actual["result"]["modality_activity"]["heard"] == false);
    CHECK(!actual["result"].contains("media"));
    REQUIRE(owner.waitFor(33));
    {
        std::unique_lock lock(activityMutex);
        REQUIRE(activityChanged.wait_for(lock, 1s, [&] { return activities.size() >= 4; }));
        const auto& resultEvent = activities[3];
        CHECK(resultEvent.method == "observation.get");
        CHECK(resultEvent.sourceMethod == std::optional<std::string>{"analyze"});
        CHECK(resultEvent.stage == divisi::GatewayActivityStage::resultDelivered);
        CHECK(resultEvent.modalityActivity.metricsDelivered);
        CHECK(resultEvent.modalityActivity.audioDelivery == divisi::GatewayModalityDelivery::metricsOnly);
        CHECK(resultEvent.modalityActivity.heard == false);
    }

    client.close();
    {
        std::unique_lock lock(activityMutex);
        REQUIRE(activityChanged.wait_for(lock, 1s, [&] { return activities.size() >= 5; }));
        CHECK(activities[4].kind == divisi::GatewayActivityKind::disconnected);
        CHECK(activities[4].code == "DISCONNECTED");
    }
    SocketClient reconnect(server->socketPath());
    reconnect.send(handshake(grant.clientIdentity, grant.token));
    const auto reconnectHello = reconnect.receive();
    REQUIRE(reconnectHello.contains("result"));
    CHECK(reconnectHello["result"]["client_id"] == grant.clientId);
    {
        std::unique_lock lock(activityMutex);
        REQUIRE(activityChanged.wait_for(lock, 1s, [&] { return activities.size() >= 6; }));
    }
    reconnect.send({{"jsonrpc", "2.0"}, {"id", 34}, {"method", "observation.get"},
                    {"params", {{"observation_id", "obs-1"}}}});
    REQUIRE(reconnect.receive().contains("result"));
    REQUIRE(owner.waitFor(34));
    {
        std::unique_lock lock(activityMutex);
        REQUIRE(activityChanged.wait_for(lock, 1s, [&] { return activities.size() >= 7; }));
        CHECK(activities[6].method == "observation.get");
        CHECK(activities[6].sourceMethod == std::optional<std::string>{"analyze"});
        CHECK(activities[6].stage == divisi::GatewayActivityStage::resultDelivered);
    }

    const auto otherGrant = server->issueGrant("other-metrics-client", scope);
    SocketClient other(server->socketPath());
    auto otherHandshake = handshake(otherGrant.clientIdentity, otherGrant.token);
    otherHandshake["params"]["capabilities"]["audio"] = false;
    otherHandshake["params"]["capabilities"]["image"] = false;
    otherHandshake["params"]["capabilities"]["local_file_refs"] = false;
    other.send(otherHandshake);
    REQUIRE(other.receive().contains("result"));
    other.send({{"jsonrpc", "2.0"}, {"id", 35}, {"method", "observation.get"},
                {"params", {{"observation_id", "obs-1"}}}});
    REQUIRE(other.receive().contains("result"));
    REQUIRE(owner.waitFor(35));
    {
        std::unique_lock lock(activityMutex);
        REQUIRE(activityChanged.wait_for(lock, 1s, [&] { return activities.size() >= 9; }));
        const auto& otherEvent = activities[8];
        CHECK(otherEvent.clientId == otherGrant.clientId);
        CHECK(otherEvent.method == "observation.get");
        CHECK(!otherEvent.sourceMethod.has_value());
    }
    CHECK(server->revokeGrant(grant.token));
    CHECK(reconnect.waitForEof());
    {
        std::unique_lock lock(activityMutex);
        REQUIRE(activityChanged.wait_for(lock, 1s, [&] { return activities.size() >= 10; }));
        CHECK(activities[9].clientId == grant.clientId);
        CHECK(activities[9].kind == divisi::GatewayActivityKind::disconnected);
        CHECK(activities[9].code == "GRANT_REVOKED");
    }
    const auto reissued = server->issueGrant("metrics-client", scope);
    CHECK(reissued.clientId != grant.clientId);
    SocketClient replacement(server->socketPath());
    auto replacementHandshake = handshake(reissued.clientIdentity, reissued.token);
    replacementHandshake["params"]["capabilities"]["audio"] = false;
    replacementHandshake["params"]["capabilities"]["image"] = false;
    replacementHandshake["params"]["capabilities"]["local_file_refs"] = false;
    replacement.send(replacementHandshake);
    REQUIRE(replacement.receive().contains("result"));
    replacement.send({{"jsonrpc", "2.0"}, {"id", 36}, {"method", "observation.get"},
                      {"params", {{"observation_id", "obs-1"}}}});
    REQUIRE(replacement.receive().contains("result"));
    REQUIRE(owner.waitFor(36));
    {
        std::unique_lock lock(activityMutex);
        REQUIRE(activityChanged.wait_for(lock, 1s, [&] { return activities.size() >= 12; }));
        const auto& reissuedEvent = activities[11];
        CHECK(reissuedEvent.clientId == reissued.clientId);
        CHECK(reissuedEvent.method == "observation.get");
        CHECK(!reissuedEvent.sourceMethod.has_value());
    }
    server->stop();
}
TEST_CASE("listen and observe job result wrappers preserve only the authorized media descriptor") {
    RuntimeDirectory runtime;
    OwnerQueue owner;
    std::mutex activityMutex;
    std::condition_variable activityChanged;
    std::vector<divisi::GatewayActivityEvent> activities;
    auto gatewayOptions = optionsFor(runtime, 1024 * 1024);
    gatewayOptions.observationsAvailable = true;
    gatewayOptions.mediaChunkAvailable = true;
    gatewayOptions.capabilities.inlineMedia = true;
    gatewayOptions.activityHandler = [&](divisi::GatewayActivityEvent event) {
        std::lock_guard lock(activityMutex);
        activities.push_back(std::move(event));
        activityChanged.notify_all();
    };
    auto server = LocalGateway::start(std::move(gatewayOptions), owner.handler());
    const auto waitActivities = [&](std::size_t count) {
        std::unique_lock lock(activityMutex);
        return activityChanged.wait_for(lock, 1s, [&] { return activities.size() >= count; });
    };

    GatewayScope noFileRefsScope;
    noFileRefsScope.permissions = {Permission::readProject, Permission::observe};
    noFileRefsScope.readableBranches = {"main"};
    noFileRefsScope.media = {true, true, true, false, true};
    const auto noFileRefsGrant = server->issueGrant("wrapped-listen", std::move(noFileRefsScope));
    SocketClient noFileRefs(server->socketPath());
    auto noFileRefsHello = handshake(noFileRefsGrant.clientIdentity,
                                     noFileRefsGrant.token, true);
    noFileRefsHello["params"]["capabilities"]["local_file_refs"] = false;
    noFileRefs.send(noFileRefsHello);
    const auto noFileRefsResponse = noFileRefs.receive();
    REQUIRE(noFileRefsResponse.contains("result"));
    const auto noFileRefsId = noFileRefsResponse["result"]["client_id"].get<std::string>();
    noFileRefs.send({{"jsonrpc", "2.0"}, {"id", 71}, {"method", "listen"},
                     {"params", {{"async", true}}}});
    const auto listenAccepted = noFileRefs.receive();
    REQUIRE(listenAccepted.contains("result"));
    CHECK(listenAccepted["result"]["job_id"] == "listen-job");
    REQUIRE(owner.waitFor(71));
    noFileRefs.send({{"jsonrpc", "2.0"}, {"id", 72}, {"method", "observation.status"},
                     {"params", {{"observation_id", "listen-job"}}}});
    const auto listenStatus = noFileRefs.receive();
    REQUIRE(listenStatus.contains("result"));
    CHECK(listenStatus["result"]["state"] == "completed");
    CHECK(listenStatus["result"]["result"]["media"]["artifact_id"] == "async-listen-artifact");
    CHECK(listenStatus["result"]["result"]["media"]["bytes"] == 2048);
    CHECK(!listenStatus["result"]["result"]["media"].contains("path"));
    CHECK(!listenStatus["result"]["result"]["metadata"]["media"].contains("path"));
    CHECK(!listenStatus["result"]["result"]["errors"][0]["media"].contains("path"));
    CHECK(listenStatus["result"]["modality_activity"]["audio"] == "generated_not_delivered");
    CHECK(listenStatus["result"]["modality_activity"]["metrics_delivered"] == true);
    CHECK(listenStatus.dump().find("/private/.observation-cache/listen.wav") == std::string::npos);
    REQUIRE(owner.waitFor(72));
    noFileRefs.send({{"jsonrpc", "2.0"}, {"id", 73}, {"method", "observation.get"},
                     {"params", {{"observation_id", "listen-job"}}}});
    const auto listenGet = noFileRefs.receive();
    REQUIRE(listenGet.contains("result"));
    CHECK(!listenGet["result"]["result"]["media"].contains("path"));
    CHECK(listenGet["result"]["result"]["media"]["bytes"] == 2048);
    REQUIRE(owner.waitFor(73));
    SocketClient audioClient(server->socketPath());
    audioClient.send(handshake("wrapped-listen-local"));
    const auto audioHello = audioClient.receive();
    REQUIRE(audioHello.contains("result"));
    const auto audioClientId = audioHello["result"]["client_id"].get<std::string>();
    audioClient.send({{"jsonrpc", "2.0"}, {"id", 78}, {"method", "listen"},
                      {"params", {{"async", true}}}});
    REQUIRE(audioClient.receive().contains("result"));
    REQUIRE(owner.waitFor(78));
    audioClient.send({{"jsonrpc", "2.0"}, {"id", 79}, {"method", "observation.status"},
                      {"params", {{"observation_id", "listen-job"}}}});
    const auto authorizedListenStatus = audioClient.receive();
    REQUIRE(authorizedListenStatus.contains("result"));
    CHECK(authorizedListenStatus["result"]["result"]["media"]["path"] ==
          "/private/.observation-cache/listen.wav");
    CHECK(authorizedListenStatus["result"]["modality_activity"]["audio"] == "local_reference_provided");
    REQUIRE(owner.waitFor(79));
    audioClient.send({{"jsonrpc", "2.0"}, {"id", 80}, {"method", "observation.get"},
                      {"params", {{"observation_id", "listen-job"}}}});
    const auto authorizedListenGet = audioClient.receive();
    REQUIRE(authorizedListenGet.contains("result"));
    CHECK(authorizedListenGet["result"]["result"]["media"]["artifact_id"] ==
          "async-listen-artifact");
    CHECK(authorizedListenGet["result"]["result"]["media"]["bytes"] == 2048);
    CHECK(authorizedListenGet["result"]["result"]["media"]["path"] ==
          "/private/.observation-cache/listen.wav");
    CHECK(authorizedListenGet["result"]["modality_activity"]["audio"] == "local_reference_provided");
    REQUIRE(owner.waitFor(80));

    SocketClient mediaClient(server->socketPath());
    mediaClient.send(handshake("wrapped-observe"));
    const auto mediaHello = mediaClient.receive();
    REQUIRE(mediaHello.contains("result"));
    const auto mediaClientId = mediaHello["result"]["client_id"].get<std::string>();
    mediaClient.send({{"jsonrpc", "2.0"}, {"id", 74}, {"method", "observe"},
                      {"params", {{"async", true}}}});
    const auto observeAccepted = mediaClient.receive();
    REQUIRE(observeAccepted.contains("result"));
    CHECK(observeAccepted["result"]["job_id"] == "observe-job");
    REQUIRE(owner.waitFor(74));
    mediaClient.send({{"jsonrpc", "2.0"}, {"id", 75}, {"method", "observation.status"},
                      {"params", {{"observation_id", "observe-job"}}}});
    const auto observeStatus = mediaClient.receive();
    REQUIRE(observeStatus.contains("result"));
    CHECK(observeStatus["result"]["result"]["media"]["artifact_id"] == "async-observe-artifact");
    CHECK(observeStatus["result"]["result"]["media"]["bytes"] == 4096);
    CHECK(observeStatus["result"]["result"]["media"]["path"] ==
          "/private/.observation-cache/observe.png");
    CHECK(!observeStatus["result"]["result"]["metadata"]["media"].contains("path"));
    CHECK(!observeStatus["result"]["result"]["errors"][0]["media"].contains("path"));
    CHECK(observeStatus["result"]["modality_activity"]["image"] == "local_reference_provided");
    REQUIRE(owner.waitFor(75));
    mediaClient.send({{"jsonrpc", "2.0"}, {"id", 76}, {"method", "observation.get"},
                      {"params", {{"observation_id", "observe-job"}}}});
    const auto observeGet = mediaClient.receive();
    REQUIRE(observeGet.contains("result"));
    CHECK(observeGet["result"]["result"]["media"]["path"] ==
          "/private/.observation-cache/observe.png");
    CHECK(observeGet["result"]["modality_activity"]["image"] == "local_reference_provided");
    REQUIRE(owner.waitFor(76));

    SocketClient stranger(server->socketPath());
    stranger.send(handshake("wrapped-stranger"));
    const auto strangerHello = stranger.receive();
    REQUIRE(strangerHello.contains("result"));
    const auto strangerClientId = strangerHello["result"]["client_id"].get<std::string>();
    CHECK(strangerClientId != mediaClientId);
    stranger.send({{"jsonrpc", "2.0"}, {"id", 77}, {"method", "observation.get"},
                   {"params", {{"observation_id", "observe-job"}}}});
    const auto strangerGet = stranger.receive();
    REQUIRE(strangerGet.contains("result"));
    CHECK(!strangerGet["result"]["result"]["media"].contains("path"));
    CHECK(strangerGet.dump().find("/private/.observation-cache/observe.png") == std::string::npos);
    REQUIRE(owner.waitFor(77));

    REQUIRE(waitActivities(14));
    {
        std::lock_guard lock(activityMutex);
        const auto findEvent = [&](const std::string& clientId, std::string_view method) {
            return std::find_if(activities.begin(), activities.end(), [&](const auto& event) {
                return event.clientId == clientId && event.method == method;
            });
        };
        const auto listenStatusEvent = findEvent(noFileRefsId, "observation.status");
        REQUIRE(listenStatusEvent != activities.end());
        CHECK(listenStatusEvent->sourceMethod == std::optional<std::string>{"listen"});
        CHECK(listenStatusEvent->stage == divisi::GatewayActivityStage::resultDelivered);
        CHECK(listenStatusEvent->modalityActivity.audioDelivery ==
              divisi::GatewayModalityDelivery::generatedNotDelivered);
        CHECK(listenStatusEvent->modalityActivity.metricsDelivered);
        const auto audioGetEvent = findEvent(audioClientId, "observation.get");
        REQUIRE(audioGetEvent != activities.end());
        CHECK(audioGetEvent->sourceMethod == std::optional<std::string>{"listen"});
        CHECK(audioGetEvent->stage == divisi::GatewayActivityStage::resultDelivered);
        CHECK(audioGetEvent->modalityActivity.audioDelivery ==
              divisi::GatewayModalityDelivery::localReferenceProvided);
        const auto observeGetEvent = findEvent(mediaClientId, "observation.get");
        REQUIRE(observeGetEvent != activities.end());
        CHECK(observeGetEvent->sourceMethod == std::optional<std::string>{"observe"});
        CHECK(observeGetEvent->stage == divisi::GatewayActivityStage::resultDelivered);
        CHECK(observeGetEvent->modalityActivity.imageDelivery ==
              divisi::GatewayModalityDelivery::localReferenceProvided);
        const auto strangerEvent = findEvent(strangerClientId, "observation.get");
        REQUIRE(strangerEvent != activities.end());
        CHECK(!strangerEvent->sourceMethod.has_value());
        CHECK(strangerEvent->modalityActivity.imageDelivery ==
              divisi::GatewayModalityDelivery::notRequested);
    }
    server->stop();
}


TEST_CASE("gateway binds analyze and compare job media to each negotiated modality and transport") {
    RuntimeDirectory runtime;
    OwnerQueue owner;
    auto gatewayOptions = optionsFor(runtime, 1024 * 1024);
    gatewayOptions.observationsAvailable = true;
    gatewayOptions.analyzeAvailable = true;
    gatewayOptions.compareAvailable = true;
    gatewayOptions.mediaChunkAvailable = true;
    gatewayOptions.capabilities.inlineMedia = true;
    auto server = LocalGateway::start(std::move(gatewayOptions), owner.handler());

    const auto issue = [&](std::string identity, bool audio, bool image,
                           bool localRefs, bool inlineMedia) {
        GatewayScope scope;
        scope.permissions = {Permission::readProject, Permission::observe};
        scope.readableBranches = {"main"};
        scope.media = {audio, image, true, localRefs, inlineMedia};
        return server->issueGrant(std::move(identity), std::move(scope));
    };
    const auto audioGrant = issue("job-audio-only", true, false, true, false);
    const auto imageGrant = issue("job-image-only", false, true, true, false);
    const auto inlineGrant = issue("job-inline-audio", true, false, false, true);
    const auto inlineImageGrant = issue("job-inline-image", false, true, false, true);

    SocketClient audioClient(server->socketPath());
    SocketClient imageClient(server->socketPath());
    SocketClient inlineClient(server->socketPath());
    SocketClient inlineImageClient(server->socketPath());
    audioClient.send(handshake(audioGrant.clientIdentity, audioGrant.token));
    imageClient.send(handshake(imageGrant.clientIdentity, imageGrant.token));
    inlineClient.send(handshake(inlineGrant.clientIdentity, inlineGrant.token, true));
    inlineImageClient.send(handshake(inlineImageGrant.clientIdentity,
                                     inlineImageGrant.token, true));
    const auto audioHello = audioClient.receive();
    const auto imageHello = imageClient.receive();
    const auto inlineHello = inlineClient.receive();
    const auto inlineImageHello = inlineImageClient.receive();
    REQUIRE(audioHello.contains("result"));
    REQUIRE(imageHello.contains("result"));
    REQUIRE(inlineHello.contains("result"));
    REQUIRE(inlineImageHello.contains("result"));
    CHECK(audioHello["result"]["capabilities"]["audio"] == true);
    CHECK(audioHello["result"]["capabilities"]["image"] == false);
    CHECK(audioHello["result"]["capabilities"]["local_file_refs"] == true);
    CHECK(audioHello["result"]["capabilities"]["inline_media"] == false);
    CHECK(imageHello["result"]["capabilities"]["audio"] == false);
    CHECK(imageHello["result"]["capabilities"]["image"] == true);
    CHECK(inlineHello["result"]["capabilities"]["local_file_refs"] == false);
    CHECK(inlineHello["result"]["capabilities"]["inline_media"] == true);
    CHECK(inlineImageHello["result"]["capabilities"]["audio"] == false);
    CHECK(inlineImageHello["result"]["capabilities"]["image"] == true);
    CHECK(inlineImageHello["result"]["capabilities"]["local_file_refs"] == false);
    CHECK(inlineImageHello["result"]["capabilities"]["inline_media"] == true);
    const auto checkHandshakeScope = [&](const Json& hello, bool audio, bool image,
                                         bool inlineMedia, bool localRefs) {
        CHECK(hello["result"]["scope"]["audio_media_allowed"] == audio);
        CHECK(hello["result"]["scope"]["image_media_allowed"] == image);
        CHECK(hello["result"]["scope"]["inline_media_allowed"] == inlineMedia);
        CHECK(hello["result"]["scope"]["local_file_refs_allowed"] == localRefs);
    };
    checkHandshakeScope(audioHello, true, false, false, true);
    checkHandshakeScope(imageHello, false, true, false, true);
    checkHandshakeScope(inlineHello, true, false, true, false);
    checkHandshakeScope(inlineImageHello, false, true, true, false);
    CHECK(std::find(inlineImageHello["result"]["methods"].begin(),
                    inlineImageHello["result"]["methods"].end(), "media.chunk") !=
          inlineImageHello["result"]["methods"].end());
    CHECK(std::find(inlineHello["result"]["methods"].begin(),
                    inlineHello["result"]["methods"].end(), "media.chunk") !=
          inlineHello["result"]["methods"].end());

    const auto checkContext = [&](SocketClient& client, std::int64_t id,
                                  bool audio, bool image, bool inlineMedia, bool localRefs) {
        client.send({{"jsonrpc", "2.0"}, {"id", id}, {"method", "inspect"},
                     {"params", {{"branch", "main"}}}});
        const auto response = client.receive();
        REQUIRE(response.contains("result"));
        CHECK(response["result"]["audio_media_allowed"] == audio);
        CHECK(response["result"]["image_media_allowed"] == image);
        CHECK(response["result"]["inline_media_allowed"] == inlineMedia);
        CHECK(response["result"]["local_file_refs_allowed"] == localRefs);
        REQUIRE(owner.waitFor(id));
    };
    checkContext(audioClient, 81, true, false, false, true);
    checkContext(imageClient, 82, false, true, false, true);
    checkContext(inlineClient, 83, true, false, true, false);
    checkContext(inlineImageClient, 101, false, true, true, false);

    const auto submit = [&](SocketClient& client, std::int64_t id,
                            std::string_view method, std::string_view expectedJob) {
        client.send({{"jsonrpc", "2.0"}, {"id", id}, {"method", std::string(method)},
                     {"params", {{"media_fixture", true}, {"branch", "main"},
                                 {"revision", "r1"}}}});
        const auto response = client.receive();
        REQUIRE(response.contains("result"));
        CHECK(response["result"]["accepted"] == true);
        CHECK(response["result"]["observation_id"] == std::string(expectedJob));
        REQUIRE(owner.waitFor(id));
    };
    submit(audioClient, 84, "analyze", "analysis-media-job");
    submit(imageClient, 85, "analyze", "analysis-media-job");
    submit(inlineClient, 86, "analyze", "analysis-media-job");
    submit(inlineImageClient, 102, "analyze", "analysis-media-job");

    const auto checkArtifacts = [&](const Json& body, bool allowAudio, bool allowImage) {
        REQUIRE(body.contains("artifacts"));
        const auto& artifacts = body["artifacts"];
        REQUIRE(artifacts.is_array());
        const auto artifactFor = [&](std::string_view mime) -> const Json* {
            const auto found = std::find_if(artifacts.begin(), artifacts.end(),
                [&](const Json& item) {
                    return item.is_object() && item.value("mime_type", std::string{}) == mime;
                });
            return found == artifacts.end() ? nullptr : &*found;
        };
        const auto* audio = artifactFor("audio/wav");
        const auto* image = artifactFor("image/png");
        REQUIRE(audio != nullptr);
        REQUIRE(image != nullptr);
        CHECK(audio->contains("path") == allowAudio);
        CHECK(image->contains("path") == allowImage);
        CHECK(!audio->contains("data_base64"));
        CHECK(!image->contains("data_base64"));
        CHECK(body.dump().find("/private/jobs/conflicting-mime.bin") == std::string::npos);
    };
    const auto getAnalysis = [&](SocketClient& client, std::int64_t statusId,
                                 std::int64_t getId, bool allowAudio, bool allowImage) {
        client.send({{"jsonrpc", "2.0"}, {"id", statusId}, {"method", "observation.status"},
                     {"params", {{"observation_id", "analysis-media-job"}}}});
        const auto status = client.receive();
        REQUIRE(status.contains("result"));
        CHECK(status["result"]["state"] == "completed");
        checkArtifacts(status["result"]["result"], allowAudio, allowImage);
        REQUIRE(owner.waitFor(statusId));
        client.send({{"jsonrpc", "2.0"}, {"id", getId}, {"method", "observation.get"},
                     {"params", {{"observation_id", "analysis-media-job"}}}});
        const auto result = client.receive();
        REQUIRE(result.contains("result"));
        checkArtifacts(result["result"], allowAudio, allowImage);
        REQUIRE(owner.waitFor(getId));
        return result;
    };
    const auto audioResult = getAnalysis(audioClient, 87, 88, true, false);
    const auto imageResult = getAnalysis(imageClient, 89, 90, false, true);
    const auto inlineResult = getAnalysis(inlineClient, 91, 92, false, false);
    CHECK(audioResult["result"]["modality_activity"]["audio"] == "local_reference_provided");
    CHECK(imageResult["result"]["modality_activity"]["image"] == "local_reference_provided");
    CHECK(inlineResult["result"]["modality_activity"]["audio"] == "generated_not_delivered");
    CHECK(inlineResult.dump().find("/private/jobs/analysis-media-job.wav") == std::string::npos);

    submit(imageClient, 93, "compare", "compare-media-job");
    imageClient.send({{"jsonrpc", "2.0"}, {"id", 94}, {"method", "observation.status"},
                      {"params", {{"observation_id", "compare-media-job"}}}});
    const auto compareStatus = imageClient.receive();
    REQUIRE(compareStatus.contains("result"));
    CHECK(compareStatus["result"]["state"] == "completed");
    checkArtifacts(compareStatus["result"]["result"], false, true);
    REQUIRE(owner.waitFor(94));
    imageClient.send({{"jsonrpc", "2.0"}, {"id", 95}, {"method", "observation.get"},
                      {"params", {{"observation_id", "compare-media-job"}}}});
    const auto compareResult = imageClient.receive();
    REQUIRE(compareResult.contains("result"));
    checkArtifacts(compareResult["result"], false, true);
    CHECK(compareResult["result"]["modality_activity"]["image"] == "local_reference_provided");
    REQUIRE(owner.waitFor(95));

    inlineClient.send({{"jsonrpc", "2.0"}, {"id", 96}, {"method", "media.chunk"},
                       {"params", {{"job_id", "analysis-media-job"},
                                   {"artifact_id", "analysis-media-job-audio"},
                                   {"offset", 0}, {"max_bytes", 3}}}});
    const auto audioChunk = inlineClient.receive();
    REQUIRE(audioChunk.contains("result"));
    CHECK(audioChunk["result"]["data_base64"] == "AQID");
    CHECK(audioChunk["result"]["mime_type"] == "audio/wav");
    REQUIRE(owner.waitFor(96));

    inlineClient.send({{"jsonrpc", "2.0"}, {"id", 98}, {"method", "media.chunk"},
                       {"params", {{"job_id", "analysis-media-job"},
                                   {"artifact_id", "analysis-media-job-image"},
                                   {"offset", 0}, {"max_bytes", 3}}}});
    const auto forbiddenImageChunk = inlineClient.receive();
    CHECK(forbiddenImageChunk["error"]["data"]["capability"] == "image");
    REQUIRE(owner.waitFor(98));

    inlineImageClient.send({{"jsonrpc", "2.0"}, {"id", 99}, {"method", "media.chunk"},
                            {"params", {{"job_id", "analysis-media-job"},
                                        {"artifact_id", "analysis-media-job-image"},
                                        {"offset", 0}, {"max_bytes", 3}}}});
    const auto imageChunk = inlineImageClient.receive();
    REQUIRE(imageChunk.contains("result"));
    CHECK(imageChunk["result"]["data_base64"] == "AQID");
    CHECK(imageChunk["result"]["mime_type"] == "image/png");
    REQUIRE(owner.waitFor(99));

    inlineImageClient.send({{"jsonrpc", "2.0"}, {"id", 100}, {"method", "media.chunk"},
                            {"params", {{"job_id", "analysis-media-job"},
                                        {"artifact_id", "analysis-media-job-audio"},
                                        {"offset", 0}, {"max_bytes", 3}}}});
    const auto forbiddenAudioChunk = inlineImageClient.receive();
    CHECK(forbiddenAudioChunk["error"]["data"]["capability"] == "audio");
    REQUIRE(owner.waitFor(100));
    server->stop();
}


TEST_CASE("focus and live tap methods require the explicit shared-monitor audio grant") {
    RuntimeDirectory runtime;
    OwnerQueue owner;
    std::mutex activityMutex;
    std::condition_variable activityChanged;
    std::vector<divisi::GatewayActivityEvent> activities;
    auto gatewayOptions = optionsFor(runtime);
    gatewayOptions.activityHandler = [&](divisi::GatewayActivityEvent event) {
        std::lock_guard lock(activityMutex);
        activities.push_back(std::move(event));
        activityChanged.notify_all();
    };
    gatewayOptions.tapAvailable = true;
    auto server = LocalGateway::start(std::move(gatewayOptions), owner.handler());
    GatewayScope scope;
    scope.permissions = {Permission::readProject};
    scope.readableBranches = {"main"};
    scope.sharedMonitor = true;
    scope.media.audio = true;
    const auto grant = server->issueGrant("focus-client", scope);
    SocketClient client(server->socketPath());
    client.send(handshake(grant.clientIdentity, grant.token));
    const auto hello = client.receive();
    REQUIRE(hello.contains("result"));
    for (const auto method : {"gateway.focus", "tap.start", "tap.poll", "tap.cancel"}) {
        CHECK(std::find(hello["result"]["methods"].begin(), hello["result"]["methods"].end(), method) !=
              hello["result"]["methods"].end());
    }
    CHECK(std::find(hello["result"]["methods"].begin(), hello["result"]["methods"].end(), "tap") ==
          hello["result"]["methods"].end());
    client.send({{"jsonrpc", "2.0"}, {"id", 8}, {"method", "gateway.focus"},
                 {"params", {{"branch", "private-secret"}, {"revision", "r1"},
                             {"start_frame", 0}, {"end_frame", 100}}}});
    const auto hidden = client.receive();
    CHECK(hidden["error"]["data"]["code"] == "PERMISSION_DENIED");
    client.send({{"jsonrpc", "2.0"}, {"id", 9}, {"method", "gateway.focus"},
                 {"params", {{"branch", "main"}, {"revision", "r2"},
                             {"start_frame", 10}, {"end_frame", 30}, {"track_id", "track-1"}}}});
    const auto accepted = client.receive();
    REQUIRE(accepted.contains("result"));
    CHECK(accepted["result"]["accepted"] == true);
    {
        std::unique_lock lock(activityMutex);
        REQUIRE(activityChanged.wait_for(lock, 1s, [&] { return activities.size() >= 4; }));
        const auto& focus = activities.back();
        CHECK(focus.kind == divisi::GatewayActivityKind::focusUpdated);
        CHECK(focus.clientId == hello["result"]["client_id"].get<std::string>());
        CHECK(focus.focus.has_value());
        CHECK(focus.focus->branch == "main");
        CHECK(focus.focus->revision == "r2");
        CHECK(focus.focus->startFrame == 10);
        CHECK(focus.focus->endFrame == 30);
    }
    client.close();
    {
        std::unique_lock lock(activityMutex);
        REQUIRE(activityChanged.wait_for(lock, 1s, [&] { return activities.size() >= 6; }));
        CHECK(activities[activities.size() - 2].kind == divisi::GatewayActivityKind::focusCleared);
        CHECK(activities.back().kind == divisi::GatewayActivityKind::disconnected);
        CHECK(activities.back().code == "DISCONNECTED");
    }
    server->stop();
}

TEST_CASE("host-issued grants survive reconnect, remain scoped, and unlock bounded monitor replay") {
    RuntimeDirectory runtime;
    OwnerQueue owner;
    auto gatewayOptions = optionsFor(runtime);
    gatewayOptions.monitorEventCapacity = 2;
    auto server = LocalGateway::start(std::move(gatewayOptions), owner.handler());
    GatewayScope scope;
    scope.permissions = {Permission::readProject, Permission::createBranch, Permission::writeBranch};
    scope.readableBranches = {"main", "candidate-a"};
    scope.writableBranches = {"candidate-a"};
    scope.media = {false, false, true, true};
    scope.sharedMonitor = true;
    const auto grant = server->issueGrant("sdk-persistent", std::move(scope));

    server->publishMonitorEvent({{"kind", "revision"}, {"branch", "main"}, {"revision", "r1"}});
    server->publishMonitorEvent({{"kind", "revision"}, {"branch", "main"}, {"revision", "r2"}});
    server->publishMonitorEvent({{"kind", "revision"}, {"branch", "main"}, {"revision", "r3"},
                                 {"media", {{"mime_type", "audio/wav"},
                                            {"artifact_id", "monitor-artifact"},
                                            {"path", "/private/monitor.wav"}}}});

    std::string stableClientId;
    {
        SocketClient client(server->socketPath());
        client.send(handshake(grant.clientIdentity, grant.token));
        const auto hello = client.receive();
        REQUIRE(hello.contains("result"));
        stableClientId = hello["result"]["client_id"].get<std::string>();
        CHECK(stableClientId == grant.clientId);
        CHECK(hello["result"]["capabilities"]["audio"] == false);
        CHECK(hello["result"]["capabilities"]["local_file_refs"] == true);
        CHECK(hello["result"]["scope"]["shared_monitor"] == true);
        CHECK(std::find(hello["result"]["methods"].begin(), hello["result"]["methods"].end(),
                        "gateway.monitor.poll") != hello["result"]["methods"].end());
        CHECK(std::find(hello["result"]["methods"].begin(), hello["result"]["methods"].end(), "merge") ==
              hello["result"]["methods"].end());
        CHECK(std::find(hello["result"]["methods"].begin(), hello["result"]["methods"].end(), "listen") ==
              hello["result"]["methods"].end());
        client.send({{"jsonrpc", "2.0"}, {"id", 2}, {"method", "inspect"}, {"params", Json::object()}});
        const auto response = client.receive();
        REQUIRE(response.contains("result"));
        CHECK(response["result"]["client_id"] == stableClientId);
        CHECK(response["result"]["readable_branches"] == Json::array({"candidate-a", "main"}));
        CHECK(response["result"]["writable_branches"] == Json::array({"candidate-a"}));
        CHECK(response["result"]["merge_targets"].empty());
        client.send({{"jsonrpc", "2.0"}, {"id", 3}, {"method", "gateway.monitor.poll"},
                     {"params", {{"after_sequence", 0}, {"limit", 100}}}});
        const auto replay = client.receive();
        REQUIRE(replay.contains("result"));
        CHECK(replay["result"]["lost_events"] == true);
        CHECK(replay["result"]["events"].size() == 2);
        CHECK(replay["result"]["events"][0]["sequence"] == 2);
        CHECK(replay["result"]["events"][1]["sequence"] == 3);
        CHECK(replay["result"]["next_sequence"] == 3);
        CHECK(!replay["result"]["events"][1]["event"]["media"].contains("path"));
        CHECK(replay.dump().find("/private/monitor.wav") == std::string::npos);
        server->publishMonitorEvent({{"kind", "revision"}, {"branch", "private-secret"}, {"revision", "rx"}});
        server->publishMonitorEvent({{"kind", "nested"}, {"details", {{"revision", "nested-private-revision"}}}});
        server->publishMonitorEvent({{"kind", "revision"}, {"branch", "candidate-a"}, {"revision", "r4"}});
        client.send({{"jsonrpc", "2.0"}, {"id", 4}, {"method", "gateway.monitor.poll"},
                     {"params", {{"after_sequence", 3}, {"limit", 100}}}});
        const auto filtered = client.receive();
        REQUIRE(filtered.contains("result"));
        REQUIRE(filtered["result"]["events"].size() == 1);
        CHECK(filtered["result"]["events"][0]["sequence"] == 6);
        CHECK(filtered["result"]["next_sequence"] == 6);
        CHECK(filtered.dump().find("private-secret") == std::string::npos);
        CHECK(filtered.dump().find("nested-private-revision") == std::string::npos);
    }
    {
        SocketClient reconnect(server->socketPath());
        reconnect.send(handshake(grant.clientIdentity, grant.token));
        const auto hello = reconnect.receive();
        REQUIRE(hello.contains("result"));
        CHECK(hello["result"]["client_id"] == stableClientId);
        CHECK(server->revokeGrant(grant.token));
        CHECK(reconnect.waitForEof());
    }
    server->stop();
}

TEST_CASE("RPC activity provenance never trusts client branch or revision parameters") {
    RuntimeDirectory runtime;
    OwnerQueue owner;
    std::mutex activityMutex;
    std::condition_variable activityChanged;
    std::vector<divisi::GatewayActivityEvent> activities;
    auto gatewayOptions = optionsFor(runtime);
    gatewayOptions.activityHandler = [&](divisi::GatewayActivityEvent event) {
        std::lock_guard lock(activityMutex);
        activities.push_back(std::move(event));
        activityChanged.notify_all();
    };
    auto server = LocalGateway::start(std::move(gatewayOptions), owner.handler());
    GatewayScope scope;
    scope.permissions = {Permission::readProject, Permission::createBranch, Permission::writeBranch,
                         Permission::writeMain, Permission::merge, Permission::rewind};
    scope.readableBranches = {"main", "candidate-a"};
    scope.writableBranches = {"candidate-a"};
    scope.mergeTargets = {"main"};
    const auto grant = server->issueGrant("forged-activity-source", std::move(scope));
    SocketClient client(server->socketPath());
    client.send(handshake(grant.clientIdentity, grant.token));
    REQUIRE(client.receive().contains("result"));

    const std::vector<std::pair<std::string, Json>> calls{
        {"merge", {{"branch", "candidate-a"}, {"revision", "forged-r"},
                   {"source_branch", "candidate-a"}, {"target_branch", "main"},
                   {"source_revision", "forged-source"}}},
        {"branch", {{"branch", "candidate-a"}, {"revision", "forged-r"},
                    {"name", "candidate-b"}}},
        {"rewind", {{"branch", "candidate-a"}, {"revision", "forged-r"}}},
        {"undo", {{"branch", "candidate-a"}, {"revision", "forged-r"}}},
        {"redo", {{"branch", "candidate-a"}, {"revision", "forged-r"}}},
        {"edit", {{"branch", "candidate-a"}, {"revision", "forged-r"},
                  {"base_revision", "forged-base"}, {"ops", Json::array()}}},
    };
    std::size_t expectedResponseEvents = 0;
    std::int64_t id = 70;
    for (const auto& [method, params] : calls) {
        client.send({{"jsonrpc", "2.0"}, {"id", id}, {"method", method}, {"params", params}});
        REQUIRE(client.receive().contains("result"));
        REQUIRE(owner.waitFor(id));
        ++expectedResponseEvents;
        {
            std::unique_lock lock(activityMutex);
            REQUIRE(activityChanged.wait_for(lock, 1s, [&] {
                return static_cast<std::size_t>(std::count_if(activities.begin(), activities.end(),
                    [](const auto& event) {
                        return event.kind == divisi::GatewayActivityKind::rpcResponse;
                    })) >= expectedResponseEvents;
            }));
            const auto found = std::find_if(activities.rbegin(), activities.rend(),
                [&](const auto& event) {
                    return event.kind == divisi::GatewayActivityKind::rpcResponse &&
                           event.method == method;
                });
            REQUIRE(found != activities.rend());
            CHECK(found->branch.empty());
            CHECK(found->revision.empty());
        }
        ++id;
    }
    server->stop();
}

TEST_CASE("request-ID cancellation and stop do not wait for an enqueued host request") {
    RuntimeDirectory runtime;
    OwnerQueue owner;
    auto gatewayOptions = optionsFor(runtime);
    gatewayOptions.maxQueuedRequestsPerClient = 1;
    auto server = LocalGateway::start(std::move(gatewayOptions), owner.handler());
    SocketClient client(server->socketPath());
    client.send(handshake());
    REQUIRE(client.receive().contains("result"));
    client.send({{"jsonrpc", "2.0"}, {"id", 17}, {"method", "inspect"}, {"params", {{"defer", true}}}});
    REQUIRE(owner.waitFor(17));
    client.send({{"jsonrpc", "2.0"}, {"id", 18}, {"method", "inspect"}, {"params", Json::object()}});
    const auto queueFull = client.receive();
    CHECK(queueFull["error"]["data"]["code"] == "QUEUE_FULL");
    client.send({{"jsonrpc", "2.0"}, {"method", "notifications/cancelled"},
                 {"params", {{"requestId", 17}, {"reason", "client stopped waiting"}}}});
    const auto cancelled = client.receive();
    CHECK(cancelled["id"] == 17);
    CHECK(cancelled["error"]["code"] == -32800);
    CHECK(owner.observedStop().stop_requested());
    owner.finishDeferred(); // A late host completion is ignored after cancellation.
    client.send({{"jsonrpc", "2.0"}, {"id", 19}, {"method", "inspect"}, {"params", {{"defer", true}}}});
    REQUIRE(owner.waitFor(19));
    const auto disconnectToken = owner.observedStop();
    std::mutex disconnectMutex;
    std::condition_variable disconnectReady;
    bool disconnected = false;
    std::stop_callback onDisconnect(disconnectToken, [&] {
        std::lock_guard lock(disconnectMutex);
        disconnected = true;
        disconnectReady.notify_one();
    });
    client.close();
    {
        std::unique_lock lock(disconnectMutex);
        CHECK(disconnectReady.wait_for(lock, 1s, [&] { return disconnected; }));
    }
    owner.finishDeferred();
    server->stop();

    RuntimeDirectory stopRuntime;
    OwnerQueue stopOwner;
    struct Release { std::string clientId; std::string reason; std::uint64_t epoch; };
    std::vector<Release> releases;
    auto stopOptions = optionsFor(stopRuntime);
    stopOptions.runtimeEpoch = 9;
    stopOptions.releaseClientHandler = [&](std::string clientId, std::string reason, std::uint64_t epoch) {
        releases.push_back({std::move(clientId), std::move(reason), epoch});
    };
    auto stopServer = LocalGateway::start(std::move(stopOptions), stopOwner.handler());
    GatewayScope offlineScope;
    offlineScope.permissions = {Permission::readProject};
    offlineScope.readableBranches = {"main"};
    const auto offlineGrant = stopServer->issueGrant("offline-stop", offlineScope);
    SocketClient inFlight(stopServer->socketPath());
    inFlight.send(handshake("stop-test"));
    const auto stopHello = inFlight.receive();
    REQUIRE(stopHello.contains("result"));
    const auto stoppedClientId = stopHello["result"]["client_id"].get<std::string>();
    inFlight.send({{"jsonrpc", "2.0"}, {"id", 21}, {"method", "inspect"}, {"params", {{"defer", true}}}});
    REQUIRE(stopOwner.waitFor(21));
    const auto start = std::chrono::steady_clock::now();
    stopServer->stop();
    const auto elapsed = std::chrono::steady_clock::now() - start;
    CHECK(elapsed < 1s);
    CHECK(inFlight.waitForEof());
    REQUIRE(releases.size() == 2);
    CHECK(std::any_of(releases.begin(), releases.end(), [&](const Release& release) {
        return release.clientId == stoppedClientId &&
               release.reason == "SERVICE_STOPPED" && release.epoch == 9;
    }));
    CHECK(std::any_of(releases.begin(), releases.end(), [&](const Release& release) {
        return release.clientId == offlineGrant.clientId &&
               release.reason == "SERVICE_STOPPED" && release.epoch == 9;
    }));
    stopOwner.finishDeferred();
}

TEST_CASE("local gateway rejects oversized unterminated frames") {
    RuntimeDirectory runtime;
    OwnerQueue owner;
    auto server = LocalGateway::start(optionsFor(runtime, 4096), owner.handler());
    SocketClient client(server->socketPath());
    client.send(handshake("frame-limit"));
    REQUIRE(client.receive().contains("result"));
    client.sendBytes(std::string(4097, 'x'));
    CHECK(client.waitForEof());
    server->stop();
}

TEST_CASE("local gateway refuses shared non-private runtime directories") {
    RuntimeDirectory runtime;
    REQUIRE(::chmod(runtime.path().c_str(), 0755) == 0);
    OwnerQueue owner;
    CHECK_THROWS((void)LocalGateway::start(optionsFor(runtime), owner.handler()));
}
