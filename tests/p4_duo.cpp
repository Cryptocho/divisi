#include <divisi/gateway.hpp>
#include <divisi/live.hpp>
#include <divisi/observation.hpp>
#include <divisi/session.hpp>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fcntl.h>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <poll.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

#include <stop_token>
#include <variant>

namespace {
using namespace std::chrono_literals;
using Json = nlohmann::json;
using divisi::ClientContext;
using divisi::GatewayCompletion;
using divisi::GatewayDispatchHandler;
using divisi::GatewayOptions;
using divisi::GatewayScope;
using divisi::LocalGateway;
using divisi::Permission;

constexpr std::size_t kObservationQueueCapacity = 4;
constexpr std::string_view kTakeoverBranch = "p4-duo-a";
constexpr std::string_view kFilterDevice = "demo.chord_bus.filter";
constexpr std::string_view kFilterParameter = "cutoff";

[[noreturn]] void fail(std::string message) { throw std::runtime_error(std::move(message)); }
void require(bool condition, std::string_view message) {
    if (!condition) fail(std::string(message));
}

class ScratchDirectory final {
public:
    ScratchDirectory() {
        std::array<char, 48> pattern{};
        constexpr std::string_view base = "/tmp/divisi-p4-duo-XXXXXX";
        std::copy(base.begin(), base.end(), pattern.begin());
        char* created = ::mkdtemp(pattern.data());
        if (!created) fail("could not create private P4 scratch directory");
        path_ = created;
        if (::chmod(path_.c_str(), S_IRWXU) != 0) fail("could not secure private P4 scratch directory");
    }
    ~ScratchDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }
    ScratchDirectory(const ScratchDirectory&) = delete;
    ScratchDirectory& operator=(const ScratchDirectory&) = delete;
    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }
private:
    std::filesystem::path path_;
};

struct DispatchTask {
    Json request;
    ClientContext client;
    std::stop_token stop;
    GatewayCompletion completion;
};
struct ReleaseTask {
    std::string clientId;
    std::string reason;
};
struct ConnectionTask {
    divisi::GatewayClientConnectionEvent event;
};
using OwnerTask = std::variant<DispatchTask, ReleaseTask, ConnectionTask>;

class OwnerQueue final {
public:
    void enqueue(DispatchTask task) {
        std::lock_guard lock(mutex_);
        tasks_.emplace_back(std::move(task));
    }
    void enqueue(ReleaseTask task) {
        std::lock_guard lock(mutex_);
        tasks_.emplace_back(std::move(task));
    }
    void enqueue(ConnectionTask task) {
        std::lock_guard lock(mutex_);
        tasks_.emplace_back(std::move(task));
    }
    [[nodiscard]] std::optional<OwnerTask> take() {
        std::lock_guard lock(mutex_);
        if (tasks_.empty()) return std::nullopt;
        OwnerTask task = std::move(tasks_.front());
        tasks_.pop_front();
        return task;
    }
    [[nodiscard]] std::size_t size() const {
        std::lock_guard lock(mutex_);
        return tasks_.size();
    }
private:
    mutable std::mutex mutex_;
    std::deque<OwnerTask> tasks_;
};

struct Producer final {
    explicit Producer(divisi::LiveRuntime& live) : live(live), worker([this] { run(); }) {}
    ~Producer() { stop(); }
    Producer(const Producer&) = delete;
    Producer& operator=(const Producer&) = delete;

    void stop() noexcept {
        running.store(false, std::memory_order_release);
        if (worker.joinable()) worker.join();
    }
    void run() noexcept {
        std::array<float, 128> left{};
        std::array<float, 128> right{};
        while (running.load(std::memory_order_acquire)) {
            const bool accepted = live.process(left.data(), right.data(),
                                               static_cast<std::uint32_t>(left.size()), 48'000);
            processCalls.fetch_add(1, std::memory_order_relaxed);
            if (accepted) {
                frameCount.fetch_add(left.size(), std::memory_order_relaxed);
                std::uint64_t nonzero = 0;
                for (std::size_t i = 0; i < left.size(); ++i) {
                    nonzero += (left[i] != 0.0F ? 1U : 0U) + (right[i] != 0.0F ? 1U : 0U);
                }
                nonzeroSamples.fetch_add(nonzero, std::memory_order_relaxed);
            } else {
                rejectedBlocks.fetch_add(1, std::memory_order_relaxed);
            }
            std::this_thread::sleep_for(128.0 / 48'000.0 * 1s);
        }
    }
    divisi::LiveRuntime& live;
    std::atomic_bool running{true};
    std::atomic_uint64_t processCalls{};
    std::atomic_uint64_t frameCount{};
    std::atomic_uint64_t nonzeroSamples{};
    std::atomic_uint64_t rejectedBlocks{};
    std::thread worker;
};

void writePrivateFile(const std::filesystem::path& path, std::string_view contents) {
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, S_IRUSR | S_IWUSR);
    if (fd < 0) fail("could not create owner-only grant file");
    std::string payload(contents);
    payload.push_back('\n');
    std::size_t offset = 0;
    while (offset < payload.size()) {
        const ssize_t count = ::write(fd, payload.data() + offset, payload.size() - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) {
            ::close(fd);
            fail("could not write owner-only grant file");
        }
        offset += static_cast<std::size_t>(count);
    }
    const int syncResult = ::fsync(fd);
    const int closeResult = ::close(fd);
    if (syncResult != 0 || closeResult != 0) fail("could not flush owner-only grant file");
}

[[nodiscard]] std::string optionValue(int argc, char** argv, std::string_view option) {
    for (int i = 1; i + 1 < argc; ++i) {
        if (argv[i] == option) return argv[i + 1];
    }
    fail("required option missing: " + std::string(option));
}

struct Pipe final {
    int readEnd{-1};
    int writeEnd{-1};
    Pipe() {
        int descriptors[2]{};
        if (::pipe2(descriptors, O_CLOEXEC) != 0) fail("could not create private driver pipe");
        readEnd = descriptors[0];
        writeEnd = descriptors[1];
    }
    ~Pipe() {
        if (readEnd >= 0) ::close(readEnd);
        if (writeEnd >= 0) ::close(writeEnd);
    }
    Pipe(const Pipe&) = delete;
    Pipe& operator=(const Pipe&) = delete;
};

void writeAll(int fd, std::string_view text) {
    std::size_t offset = 0;
    while (offset < text.size()) {
        const ssize_t count = ::write(fd, text.data() + offset, text.size() - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) fail("could not return private host control response");
        offset += static_cast<std::size_t>(count);
    }
}

[[nodiscard]] std::string transportName(divisi::LiveTransportSnapshot::State state) {
    switch (state) {
    case divisi::LiveTransportSnapshot::State::stopped: return "stopped";
    case divisi::LiveTransportSnapshot::State::playing: return "playing";
    case divisi::LiveTransportSnapshot::State::paused: return "paused";
    }
    return "unknown";
}

[[nodiscard]] std::string headFor(const divisi::Session& session,
                                  const ClientContext& trusted,
                                  std::string_view branch) {
    for (const auto& item : session.branches(trusted)) {
        if (item.name == branch) return item.headRevision;
    }
    return {};
}

[[nodiscard]] double cutoffFor(const divisi::Session& session,
                               const ClientContext& trusted,
                               std::string_view branch,
                               std::string_view revision = {}) {
    const auto project = session.snapshot(trusted, branch, revision);
    const auto device = std::find_if(project.devices.begin(), project.devices.end(), [](const auto& item) {
        return item.id == kFilterDevice;
    });
    if (device == project.devices.end()) fail("trusted takeover filter device disappeared");
    const auto value = device->parameters.find(kFilterParameter);
    if (value == device->parameters.end()) fail("trusted takeover filter parameter disappeared");
    return value->second;
}

[[nodiscard]] Json statsJson(const Producer& producer,
                             const divisi::IndependentObservationProvider& observations,
                             const divisi::LiveRuntime& live,
                             const divisi::Session& session,
                             const ClientContext& trusted,
                             std::size_t ownerQueueSize) {
    const auto provider = observations.stats();
    const auto transport = live.transport();
    return {
        {"producer_playing", transport.state == divisi::LiveTransportSnapshot::State::playing},
        {"producer_transport", transportName(transport.state)},
        {"producer_process_calls", producer.processCalls.load(std::memory_order_relaxed)},
        {"producer_frames", producer.frameCount.load(std::memory_order_relaxed)},
        {"producer_nonzero_samples", producer.nonzeroSamples.load(std::memory_order_relaxed)},
        {"producer_rejected_blocks", producer.rejectedBlocks.load(std::memory_order_relaxed)},
        {"realtime_pressure", provider.realtimePressure},
        {"queued_jobs", provider.queuedJobs}, {"active_jobs", provider.activeJobs},
        {"running_jobs", provider.runningJobs}, {"pressure_waits", provider.pressureWaits},
        {"effective_concurrency", provider.effectiveConcurrency},
        {"pressure_limited_jobs", provider.pressureLimitedJobs},
        {"observation_worker_count", provider.configuredWorkers},
        {"max_queued_jobs", kObservationQueueCapacity},
        {"owner_queue_depth", ownerQueueSize},
        {"main_head", headFor(session, trusted, "main")},
        {"duo_a_head", headFor(session, trusted, kTakeoverBranch)},
    };
}

struct Host final {
    divisi::Session& session;
    divisi::LiveRuntime& live;
    divisi::IndependentObservationProvider& observations;
    LocalGateway& gateway;
    const Producer& producer;
    OwnerQueue& ownerQueue;
    ClientContext trusted{ClientContext::trustedStudio()};
    std::string grantBToken;
    std::size_t releasedClients{};
    std::size_t transientDisconnects{};
    std::size_t anonymousDiscards{};
    std::map<std::string, std::pair<std::uint64_t, std::size_t>, std::less<>>
        connectionGenerations{};
    struct DisconnectCleanup {
        std::uint64_t generation{};
        divisi::SessionResult result;
    };
    std::map<std::string, DisconnectCleanup, std::less<>> disconnectCleanups{};
    std::string transientClientId{};
    std::string transientGestureToken{};
    double transientGestureValue{};
    std::uint64_t transientGestureGeneration{};
    bool finishRequested{};
    Json report = Json::object();

    void processQueue() {
        while (auto pending = ownerQueue.take()) {
            if (auto* dispatch = std::get_if<DispatchTask>(&*pending)) {
                if (dispatch->stop.stop_requested()) {
                    const auto requestId = dispatch->request.value("id", Json(nullptr));
                    dispatch->completion({{"jsonrpc", "2.0"}, {"id", requestId},
                        {"error", {{"code", -32800}, {"message", "request cancelled"},
                                    {"data", {{"code", "CANCELLED"}}}}}});
                    continue;
                }
                try {
                    dispatch->completion(session.dispatch(dispatch->request, dispatch->client));
                } catch (const std::exception& error) {
                    const auto requestId = dispatch->request.value("id", Json(nullptr));
                    dispatch->completion({{"jsonrpc", "2.0"}, {"id", requestId},
                        {"error", {{"code", -32603}, {"message", error.what()}}}});
                }
            } else if (auto* release = std::get_if<ReleaseTask>(&*pending)) {
                (void)session.revokeClient(release->clientId);
                ++releasedClients;
            } else {
                const auto& event = std::get<ConnectionTask>(*pending).event;
                const auto found = connectionGenerations.find(event.clientId);
                if (found != connectionGenerations.end() &&
                    found->second.first >= event.generation) continue;
                connectionGenerations[event.clientId] = {
                    event.generation, event.activeConnections};
                if (event.activeConnections != 0) continue;
                if (event.reconnectable) {
                    auto result = session.disconnectClient(event.clientId);
                    ++transientDisconnects;
                    disconnectCleanups[event.clientId] = {
                        event.generation, std::move(result)};
                } else {
                    (void)session.discardClient(event.clientId);
                    ++anonymousDiscards;
                }
            }
        }
    }

    [[nodiscard]] Json takeover(double value) {
        const std::string branch(kTakeoverBranch);
        const auto selected = session.selectBranch(branch, trusted);
        require(selected.ok, "Studio could not select the candidate branch for hand takeover");
        const std::string branchHead = headFor(session, trusted, branch);
        require(!branchHead.empty(), "candidate branch has no head before human takeover");
        const auto deadline = std::chrono::steady_clock::now() + 10s;
        while (std::chrono::steady_clock::now() < deadline) {
            const auto graph = live.graph_status();
            if (!graph.compiling && graph.activeBranch == branch && graph.activeRevision == branchHead) break;
            std::this_thread::sleep_for(5ms);
        }
        const auto graph = live.graph_status();
        require(!graph.compiling && graph.activeBranch == branch && graph.activeRevision == branchHead,
                "LiveRuntime did not adopt the selected candidate before human takeover");

        const divisi::ParameterAddress target{std::string(kFilterDevice), std::string(kFilterParameter)};
        auto [token, begun] = session.beginGesture(trusted, branch, target, value);
        require(begun.ok && static_cast<bool>(token), "Studio could not begin the manual parameter gesture");
        const auto changed = session.changeGesture(trusted, token.value, value);
        require(changed.ok, "Studio could not apply the manual parameter gesture");
        const auto ended = session.endGesture(trusted, token.value, "P4 staged human takeover");
        require(ended.ok && !ended.revisionId.empty(), "Studio could not commit the manual parameter takeover");
        const std::string mainHead = headFor(session, trusted, "main");
        return {{"revision", ended.revisionId}, {"cutoff_hz", cutoffFor(session, trusted, branch, ended.revisionId)},
                {"main_head", mainHead}, {"branch_head", headFor(session, trusted, branch)}};
    }

    [[nodiscard]] Json command(const Json& request) {
        const std::string op = request.value("op", std::string{});
        if (op == "stats") {
            auto stats = statsJson(producer, observations, live, session, trusted, ownerQueue.size());
            stats["transient_disconnects"] = transientDisconnects;
            stats["anonymous_discards"] = anonymousDiscards;
            return stats;
        }
        if (op == "await_connection_state") {
            const std::string clientId = request.value("client_id", std::string{});
            const std::size_t activeConnections = request.value(
                "active_connections", std::numeric_limits<std::size_t>::max());
            const std::uint64_t afterGeneration = request.value(
                "after_generation", std::uint64_t{});
            require(!clientId.empty() &&
                    activeConnections != std::numeric_limits<std::size_t>::max(),
                    "connection-state wait requires a client id and active count");
            const auto deadline = std::chrono::steady_clock::now() + 3s;
            auto state = connectionGenerations.find(clientId);
            while ((state == connectionGenerations.end() ||
                    state->second.second != activeConnections ||
                    state->second.first <= afterGeneration) &&
                   std::chrono::steady_clock::now() < deadline) {
                processQueue();
                state = connectionGenerations.find(clientId);
                if (state == connectionGenerations.end() ||
                    state->second.second != activeConnections ||
                    state->second.first <= afterGeneration) {
                    std::this_thread::sleep_for(1ms);
                }
            }
            const bool completed = state != connectionGenerations.end() &&
                state->second.second == activeConnections &&
                state->second.first > afterGeneration;
            const auto cleanup = disconnectCleanups.find(clientId);
            const bool cleanupMatches = completed && cleanup != disconnectCleanups.end() &&
                cleanup->second.generation == state->second.first;
            Json result{
                {"completed", completed},
                {"client_id", clientId},
                {"active_connections", completed ? state->second.second : 0},
                {"generation", completed ? state->second.first : 0},
                {"cleanup_performed", cleanupMatches},
                {"cleanup_generation", cleanupMatches ? cleanup->second.generation : 0},
                {"cleanup_ok", cleanupMatches && cleanup->second.result.ok},
                {"cleanup_code", cleanupMatches ? cleanup->second.result.code : ""},
                {"cleanup_session_generation",
                    cleanupMatches ? cleanup->second.result.generation : 0},
                {"transient_disconnects", transientDisconnects},
            };
            return result;
        }
        if (op == "await_disconnect_cleanup") {
            const std::string clientId = request.value("client_id", std::string{});
            const std::uint64_t afterGeneration = request.value(
                "after_generation", std::uint64_t{});
            require(!clientId.empty(), "disconnect cleanup wait requires a client id");
            const auto deadline = std::chrono::steady_clock::now() + 2s;
            auto state = connectionGenerations.find(clientId);
            auto cleanup = disconnectCleanups.find(clientId);
            const auto cleanupIsCurrent = [&] {
                return state != connectionGenerations.end() &&
                    state->second.second == 0 &&
                    state->second.first > afterGeneration &&
                    cleanup != disconnectCleanups.end() &&
                    cleanup->second.generation == state->second.first;
            };
            while (!cleanupIsCurrent() && std::chrono::steady_clock::now() < deadline) {
                processQueue();
                state = connectionGenerations.find(clientId);
                cleanup = disconnectCleanups.find(clientId);
                std::this_thread::sleep_for(1ms);
            }
            const bool completed = cleanupIsCurrent();
            divisi::SessionResult cleanupResult;
            if (completed) cleanupResult = cleanup->second.result;
            return {
                {"completed", completed},
                {"client_id", clientId},
                {"active_connections", state != connectionGenerations.end()
                    ? state->second.second : 0},
                {"generation", state != connectionGenerations.end()
                    ? state->second.first : 0},
                {"cleanup_generation", completed ? cleanup->second.generation : 0},
                {"cleanup_ok", completed && cleanupResult.ok},
                {"cleanup_code", completed ? cleanupResult.code : ""},
                {"cleanup_session_generation",
                    completed ? cleanupResult.generation : 0},
                {"transient_disconnects", transientDisconnects},
            };
        }
        if (op == "arm_transient_resource") {
            require(!transientClientId.empty() && transientGestureToken.empty(),
                    "transient resource can only be armed once for a known client");
            auto transientClient = trusted;
            transientClient.clientId = transientClientId;
            const double value = cutoffFor(session, trusted, "main");
            const divisi::ParameterAddress target{
                std::string(kFilterDevice), std::string(kFilterParameter)};
            auto [token, begun] = session.beginGesture(
                transientClient, "main", target, value);
            require(begun.ok && static_cast<bool>(token),
                    "could not begin temporary client-owned parameter gesture");
            const auto changed = session.changeGesture(
                transientClient, token.value, value);
            require(changed.ok && changed.generation == begun.generation,
                    "temporary client-owned parameter gesture was not retained");
            transientGestureToken = token.value;
            transientGestureValue = value;
            transientGestureGeneration = begun.generation;
            return {{"armed", true}, {"generation", transientGestureGeneration}};
        }
        if (op == "probe_transient_resource") {
            require(!transientGestureToken.empty(),
                    "transient resource probe ran before the gesture was armed");
            auto transientClient = trusted;
            transientClient.clientId = transientClientId;
            const auto result = session.changeGesture(
                transientClient, transientGestureToken, transientGestureValue);
            return {
                {"active", result.ok},
                {"generation", result.generation},
                {"expected_generation", transientGestureGeneration},
                {"code", result.code},
            };
        }
        if (op == "pressure") {
            const bool value = request.value("value", false);
            observations.setRealtimePressure(value);
            const auto state = observations.stats();
            return {{ "realtime_pressure", state.realtimePressure },
                    { "queued_jobs", state.queuedJobs },
                    { "pressure_waits", state.pressureWaits }};
        }
        if (op == "takeover") {
            const double value = request.value("value", 0.0);
            require(std::isfinite(value), "takeover value is not finite");
            return takeover(value);
        }
        if (op == "publish_marker") {
            const std::string marker = request.value("marker", std::string{});
            require(!marker.empty(), "monitor marker cannot be empty");
            const auto connection = connectionGenerations.find(transientClientId);
            const auto cleanup = disconnectCleanups.find(transientClientId);
            require(connection != connectionGenerations.end() &&
                    connection->second.second == 0 &&
                    cleanup != disconnectCleanups.end() &&
                    cleanup->second.generation == connection->second.first &&
                    cleanup->second.result.ok,
                    "offline monitor marker cannot be published before successful zero-connection cleanup");
            gateway.publishMonitorEvent({{"kind", "p4.duo.acceptance"}, {"marker", marker}});
            return {{"published", true}};
        }
        if (op == "revoke_b") {
            const std::size_t before = releasedClients;
            const bool revoked = gateway.revokeGrant(grantBToken);
            processQueue();
            return {{"revoked", revoked}, {"release_processed", releasedClients > before},
                    {"released_clients", releasedClients}};
        }
        if (op == "cleanup") {
            (void)gateway.revokeAllGrants();
            processQueue();
            return {{"all_grants_revoked", true}, {"released_clients", releasedClients}};
        }
        if (op == "finish") {
            const auto value = request.find("report");
            require(value != request.end() && value->is_object(), "fixture completion report is malformed");
            report = *value;
            finishRequested = true;
            return {{"accepted", true}};
        }
        fail("unknown private host-control operation");
    }
};

void closeFd(int& fd) noexcept {
    if (fd >= 0) { ::close(fd); fd = -1; }
}

[[nodiscard]] int launchDriver(const std::string& python, const std::string& driver,
                               const std::string& pythonRoot, const std::filesystem::path& socket,
                               const std::filesystem::path& grantA, const std::filesystem::path& grantB,
                               std::string_view identityA, std::string_view identityB,
                               std::string_view baseRevision,
                               Pipe& toDriver, Pipe& fromDriver) {
    const pid_t child = ::fork();
    if (child < 0) fail("could not launch isolated MCP acceptance driver");
    if (child == 0) {
        (void)::dup2(toDriver.readEnd, STDIN_FILENO);
        (void)::dup2(fromDriver.writeEnd, STDOUT_FILENO);
        ::close(toDriver.readEnd); ::close(toDriver.writeEnd);
        ::close(fromDriver.readEnd); ::close(fromDriver.writeEnd);
        (void)::setenv("PYTHONPATH", pythonRoot.c_str(), 1);
        (void)::setenv("PYTHONUNBUFFERED", "1", 1);
        (void)::unsetenv("GIT_PAT");
        ::execl(python.c_str(), python.c_str(), driver.c_str(),
            "--python", python.c_str(), "--python-root", pythonRoot.c_str(),
            "--socket", socket.c_str(), "--grant-a", grantA.c_str(),
            "--grant-b", grantB.c_str(), "--identity-a", std::string(identityA).c_str(),
            "--identity-b", std::string(identityB).c_str(), "--base-revision", std::string(baseRevision).c_str(),
            static_cast<char*>(nullptr));
        _exit(127);
    }
    return static_cast<int>(child);
}

[[nodiscard]] bool commandLine(Host& host, std::string_view line, int responseFd) {
    Json request;
    Json response;
    try {
        request = Json::parse(line);
        response = {{"id", request.value("id", Json(nullptr))}, {"ok", true},
                    {"result", host.command(request)}};
    } catch (const std::exception& error) {
        response = {{"id", request.value("id", Json(nullptr))}, {"ok", false},
                    {"error", error.what()}};
    }
    writeAll(responseFd, response.dump() + "\n");
    return host.finishRequested;
}

[[nodiscard]] int runDriver(Host& host, const std::string& python, const std::string& driver,
                            const std::string& pythonRoot,
                            const std::filesystem::path& socket,
                            const std::filesystem::path& grantA,
                            const std::filesystem::path& grantB,
                            std::string_view identityA, std::string_view identityB,
                            std::string_view baseRevision) {
    Pipe toDriver;
    Pipe fromDriver;
    const int child = launchDriver(python, driver, pythonRoot, socket, grantA, grantB,
                                   identityA, identityB, baseRevision, toDriver, fromDriver);
    closeFd(toDriver.readEnd);
    closeFd(fromDriver.writeEnd);
    const int flags = ::fcntl(fromDriver.readEnd, F_GETFL, 0);
    if (flags >= 0) (void)::fcntl(fromDriver.readEnd, F_SETFL, flags | O_NONBLOCK);

    bool childExited = false;
    bool eof = false;
    std::string buffer;
    int status = 0;
    while (!childExited || !eof || host.ownerQueue.size() > 0) {
        host.processQueue();
        pollfd descriptor{fromDriver.readEnd, POLLIN | POLLHUP, 0};
        const int ready = ::poll(&descriptor, 1, 10);
        if (ready < 0 && errno != EINTR) fail("private host control poll failed");
        if (ready > 0 && (descriptor.revents & (POLLIN | POLLHUP))) {
            std::array<char, 4096> chunk{};
            for (;;) {
                const ssize_t count = ::read(fromDriver.readEnd, chunk.data(), chunk.size());
                if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) break;
                if (count < 0) fail("could not read the MCP driver control channel");
                if (count == 0) { eof = true; break; }
                buffer.append(chunk.data(), static_cast<std::size_t>(count));
                std::size_t newline{};
                while ((newline = buffer.find('\n')) != std::string::npos) {
                    const std::string line = buffer.substr(0, newline);
                    buffer.erase(0, newline + 1);
                    if (commandLine(host, line, toDriver.writeEnd)) break;
                }
            }
        }
        if (!childExited) {
            const pid_t result = ::waitpid(child, &status, WNOHANG);
            if (result == child) childExited = true;
            else if (result < 0 && errno != EINTR) fail("could not wait for the MCP acceptance driver");
        }
        if (childExited && eof) break;
    }
    closeFd(toDriver.writeEnd);
    closeFd(fromDriver.readEnd);
    if (!childExited) {
        (void)::kill(child, SIGTERM);
        (void)::waitpid(child, &status, 0);
    }
    if (!WIFEXITED(status)) return 1;
    return WEXITSTATUS(status);
}

} // namespace

int main(int argc, char** argv) {
    std::signal(SIGPIPE, SIG_IGN);
    try {
        const std::string python = optionValue(argc, argv, "--python");
        const std::string driver = optionValue(argc, argv, "--driver");
        const std::string pythonRoot = optionValue(argc, argv, "--python-root");
        require(std::filesystem::is_regular_file(python), "requested root .venv Python interpreter is unavailable");
        require(std::filesystem::is_regular_file(driver), "P4 production driver is unavailable");
        require(std::filesystem::is_directory(pythonRoot), "Python package root is unavailable");

        ScratchDirectory scratch;
        const auto projectRoot = scratch.path() / "sandbox.divisi";
        const auto runtimeRoot = scratch.path() / "runtime";
        const auto grantAPath = scratch.path() / "agent-a.grant";
        const auto grantBPath = scratch.path() / "agent-b.grant";
        std::filesystem::create_directory(runtimeRoot);
        (void)::chmod(runtimeRoot.c_str(), S_IRWXU);

        divisi::LiveRuntime live;
        divisi::ObservationProviderOptions observationOptions;
        observationOptions.workerCount = 2;
        observationOptions.maxQueuedJobs = kObservationQueueCapacity;
        observationOptions.maxRetainedJobs = 8;
        observationOptions.maximumDurationSeconds = 30.0;
        auto observations = std::make_shared<divisi::IndependentObservationProvider>(observationOptions);
        divisi::SessionOptions sessionOptions;
        sessionOptions.live = &live;
        sessionOptions.liveInspector = &live;
        sessionOptions.observations = observations;
        auto session = divisi::Session::createDemo(projectRoot, sessionOptions);
        require(session != nullptr, "could not create the private built-in demo Session");
        const ClientContext trusted = ClientContext::trustedStudio();
        const std::string baseRevision = session->state(trusted).headRevision;
        require(!baseRevision.empty(), "private demo fixture has no immutable main revision");

        OwnerQueue ownerQueue;
        GatewayOptions gatewayOptions;
        gatewayOptions.runtimeDirectory = runtimeRoot;
        gatewayOptions.allowedPeerUid = static_cast<std::uint32_t>(::geteuid());
        gatewayOptions.requireGrant = true;
        gatewayOptions.runtimeEpoch = 1;
        gatewayOptions.capabilities = {true, false, true, false, true};
        gatewayOptions.observationsAvailable = true;
        gatewayOptions.analyzeAvailable = true;
        gatewayOptions.mediaChunkAvailable = true;
        gatewayOptions.monitorEventCapacity = 32;
        gatewayOptions.maxQueuedRequestsPerClient = 16;
        gatewayOptions.releaseClientHandler = [&ownerQueue](std::string clientId,
                                                            std::string reason,
                                                            std::uint64_t) {
            ownerQueue.enqueue(ReleaseTask{std::move(clientId), std::move(reason)});
        };
        gatewayOptions.clientConnectionHandler = [&ownerQueue](
            divisi::GatewayClientConnectionEvent event) {
            ownerQueue.enqueue(ConnectionTask{std::move(event)});
        };
        GatewayDispatchHandler dispatch = [&ownerQueue](Json request, ClientContext client,
                                                        std::stop_token stop,
                                                        GatewayCompletion completion) {
            ownerQueue.enqueue(DispatchTask{std::move(request), std::move(client), stop,
                                            std::move(completion)});
        };
        auto gateway = LocalGateway::start(std::move(gatewayOptions), std::move(dispatch));

        const auto scope = [] {
            GatewayScope value;
            value.permissions = {Permission::readProject, Permission::createBranch,
                                 Permission::writeBranch, Permission::observe};
            value.readableBranches = {"main"};
            value.media = {true, false, true, false, true};
            value.sharedMonitor = true;
            return value;
        };
        auto grantA = gateway->issueGrant("p4-duo-agent-a", scope());
        auto grantB = gateway->issueGrant("p4-duo-agent-b", scope());
        require(grantA.clientId != grantB.clientId && grantA.token != grantB.token,
                "host failed to issue distinct ephemeral client grants");
        writePrivateFile(grantAPath, grantA.token);
        writePrivateFile(grantBPath, grantB.token);

        require(live.play(), "LiveRuntime refused simulated producer playback");
        Producer producer(live);
        const auto producerDeadline = std::chrono::steady_clock::now() + 3s;
        while (producer.processCalls.load(std::memory_order_relaxed) < 16 &&
               std::chrono::steady_clock::now() < producerDeadline) std::this_thread::sleep_for(5ms);
        require(producer.processCalls.load(std::memory_order_relaxed) >= 16,
                "simulated producer did not enter LiveRuntime::process");

        Host host{*session, live, *observations, *gateway, producer, ownerQueue, trusted,
                  grantB.token};
        host.transientClientId = grantA.clientId;
        const int driverResult = runDriver(host, python, driver, pythonRoot,
            gateway->socketPath(), grantAPath, grantBPath,
            grantA.clientIdentity, grantB.clientIdentity, baseRevision);
        host.processQueue();
        gateway->stop();
        host.processQueue();
        producer.stop();
        observations->shutdown();
        require(host.finishRequested && host.report.value("status", std::string{}) == "passed",
                "P4 MCP acceptance driver did not publish a passing report");
        require(driverResult == 0, "P4 MCP acceptance driver failed");
        require(producer.processCalls.load(std::memory_order_relaxed) > 16,
                "simulated producer stopped before all acceptance work completed");
        const auto finalHeads = Json{{"main", headFor(*session, trusted, "main")},
                                     {"duo_a", headFor(*session, trusted, kTakeoverBranch)}};
        require(finalHeads.at("main") == baseRevision,
                "candidate editing or human takeover advanced the shared main branch");
        Json report{{"status", "passed"}, {"main_revision", baseRevision},
                    {"branch_heads", finalHeads},
                    {"producer_process_calls", producer.processCalls.load(std::memory_order_relaxed)},
                    {"producer_frames", producer.frameCount.load(std::memory_order_relaxed)},
                    {"producer_nonzero_samples", producer.nonzeroSamples.load(std::memory_order_relaxed)},
                    {"transient_disconnects", host.transientDisconnects},
                    {"anonymous_discards", host.anonymousDiscards},
                    {"release_processed", host.releasedClients},
                    {"acceptance", host.report}};
        std::cout << report.dump(2) << '\n';
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "P4 duo acceptance failed: " << error.what() << '\n';
        return 1;
    }
}
