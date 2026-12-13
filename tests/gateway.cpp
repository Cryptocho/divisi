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

Json handshake(std::string identity = "test-client", std::string token = {}) {
    Json params{{"api_version", 1}, {"client_identity", std::move(identity)},
        {"capabilities", {{"audio", true}, {"image", true}, {"structured_data", true},
                           {"local_file_refs", true}}}};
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
            GatewayCompletion deferredCompletion;
            {
                std::lock_guard lock(mutex);
                lastDispatchThread = std::this_thread::get_id();
                lastStop = task.stop;
                result = {
                    {"client_id", task.client.clientId},
                    {"trusted_user", task.client.trustedUser},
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
                if (task.request.value("method", std::string{}) == "media") {
                    result["media"] = {{"path", "/private/cache/output.wav"}, {"mime_type", "audio/wav"}};
                }
                seen.insert(id.is_number_integer() ? id.get<std::int64_t>() : -1);
                lastResult = result;
                if (task.request.value("method", std::string{}) == "slow") {
                    deferred = std::move(task.completion);
                    deferredResponse = {{"jsonrpc", "2.0"}, {"id", id}, {"result", result}};
                    changed.notify_all();
                    continue;
                }
            }
            changed.notify_all();
            if (task.stop.stop_requested()) {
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

GatewayOptions optionsFor(const RuntimeDirectory& directory, std::size_t frameLimit = 1024) {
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
    CHECK(hello["result"]["scope"]["trusted_user"] == false);
    CHECK(std::find(hello["result"]["methods"].begin(), hello["result"]["methods"].end(), "gateway.monitor.poll") ==
          hello["result"]["methods"].end());
    CHECK(std::find(hello["result"]["methods"].begin(), hello["result"]["methods"].end(), "listen") ==
          hello["result"]["methods"].end());

    client.send({{"jsonrpc", "2.0"}, {"id", 2}, {"method", "inspect"},
                 {"params", {{"branch", "main"}}}});
    const auto response = client.receive();
    REQUIRE(response.contains("result"));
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

TEST_CASE("media paths are withheld unless local-file references were negotiated") {
    RuntimeDirectory runtime;
    OwnerQueue owner;
    auto gatewayOptions = optionsFor(runtime);
    gatewayOptions.observationsAvailable = true;
    auto server = LocalGateway::start(std::move(gatewayOptions), owner.handler());
    SocketClient client(server->socketPath());
    auto hello = handshake("no-file-refs");
    hello["params"]["capabilities"]["local_file_refs"] = false;
    client.send(hello);
    const auto helloResponse = client.receive();
    CHECK(helloResponse["result"]["capabilities"]["local_file_refs"] == false);
    CHECK(std::find(helloResponse["result"]["methods"].begin(), helloResponse["result"]["methods"].end(), "listen") ==
          helloResponse["result"]["methods"].end());
    CHECK(std::find(helloResponse["result"]["methods"].begin(), helloResponse["result"]["methods"].end(),
                    "observation.status") != helloResponse["result"]["methods"].end());
    client.send({{"jsonrpc", "2.0"}, {"id", 98}, {"method", "listen"}, {"params", Json::object()}});
    const auto disabledListen = client.receive();
    CHECK(disabledListen["error"]["data"]["code"] == "CAPABILITY_MISSING");
    CHECK(disabledListen["error"]["data"]["capability"] == "local_file_refs");
    SocketClient mediaCapable(server->socketPath());
    mediaCapable.send(handshake("with-media"));
    const auto capableHello = mediaCapable.receive();
    CHECK(std::find(capableHello["result"]["methods"].begin(), capableHello["result"]["methods"].end(), "listen") !=
          capableHello["result"]["methods"].end());
    CHECK(std::find(capableHello["result"]["methods"].begin(), capableHello["result"]["methods"].end(), "observe") !=
          capableHello["result"]["methods"].end());
    client.send({{"jsonrpc", "2.0"}, {"id", 99}, {"method", "media"}, {"params", Json::object()}});
    const auto response = client.receive();
    CHECK(response["error"]["data"]["code"] == "CAPABILITY_MISSING");
    CHECK(response["error"]["data"]["capability"] == "local_file_refs");
    CHECK(response.dump().find("/private/cache/output.wav") == std::string::npos);
    CHECK(owner.waitFor(99));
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

    server->publishMonitorEvent({{"kind", "revision"}, {"revision", "r1"}});
    server->publishMonitorEvent({{"kind", "revision"}, {"revision", "r2"}});
    server->publishMonitorEvent({{"kind", "revision"}, {"revision", "r3"}});

    std::string stableClientId;
    {
        SocketClient client(server->socketPath());
        client.send(handshake(grant.clientIdentity, grant.token));
        const auto hello = client.receive();
        REQUIRE(hello.contains("result"));
        stableClientId = hello["result"]["client_id"].get<std::string>();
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

TEST_CASE("request-ID cancellation and stop do not wait for an enqueued host request") {
    RuntimeDirectory runtime;
    OwnerQueue owner;
    auto gatewayOptions = optionsFor(runtime);
    gatewayOptions.maxQueuedRequestsPerClient = 1;
    auto server = LocalGateway::start(std::move(gatewayOptions), owner.handler());
    SocketClient client(server->socketPath());
    client.send(handshake());
    REQUIRE(client.receive().contains("result"));
    client.send({{"jsonrpc", "2.0"}, {"id", 17}, {"method", "slow"}, {"params", Json::object()}});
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
    client.send({{"jsonrpc", "2.0"}, {"id", 19}, {"method", "slow"}, {"params", Json::object()}});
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
    auto stopServer = LocalGateway::start(optionsFor(stopRuntime), stopOwner.handler());
    SocketClient inFlight(stopServer->socketPath());
    inFlight.send(handshake("stop-test"));
    REQUIRE(inFlight.receive().contains("result"));
    inFlight.send({{"jsonrpc", "2.0"}, {"id", 21}, {"method", "slow"}, {"params", Json::object()}});
    REQUIRE(stopOwner.waitFor(21));
    const auto start = std::chrono::steady_clock::now();
    stopServer->stop();
    const auto elapsed = std::chrono::steady_clock::now() - start;
    CHECK(elapsed < 1s);
    CHECK(inFlight.waitForEof());
    stopOwner.finishDeferred();
}

TEST_CASE("local gateway rejects oversized unterminated frames") {
    RuntimeDirectory runtime;
    OwnerQueue owner;
    auto server = LocalGateway::start(optionsFor(runtime, 512), owner.handler());
    SocketClient client(server->socketPath());
    client.send(handshake("frame-limit"));
    REQUIRE(client.receive().contains("result"));
    client.sendBytes(std::string(513, 'x'));
    CHECK(client.waitForEof());
    server->stop();
}

TEST_CASE("local gateway refuses shared non-private runtime directories") {
    RuntimeDirectory runtime;
    REQUIRE(::chmod(runtime.path().c_str(), 0755) == 0);
    OwnerQueue owner;
    CHECK_THROWS((void)LocalGateway::start(optionsFor(runtime), owner.handler()));
}
