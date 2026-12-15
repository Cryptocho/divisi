#include <divisi/demo.hpp>
#include <divisi/gateway.hpp>
#include <divisi/history.hpp>
#include <divisi/session.hpp>
#include <divisi/catalog.hpp>

#include <doctest/doctest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <memory>
#include <string>
#include <atomic>
#include <stdexcept>
#include <vector>
#include <utility>
#include <condition_variable>
#include <deque>
#include <exception>
#include <functional>
#include <future>
#include <thread>
#include <cstring>
#include <mutex>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace {
using Json = nlohmann::json;
using namespace divisi;

struct TempRoot {
    std::filesystem::path path = std::filesystem::temp_directory_path() /
        ("divisi-r2-scope-" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()) + ".divisi");
    ~TempRoot() { std::error_code ignored; std::filesystem::remove_all(path, ignored); }
};

[[nodiscard]] Project scopeProject() {
    auto project = make_demo_project();
    Automation lane;
    lane.id = "scope.automation";
    lane.target = {"demo.chord_bus.filter", "cutoff"};
    lane.points = {{{64, 1}, 12000.0, {}}, {{68, 1}, 10000.0, {}}, {{72, 1}, 8000.0, {}}};
    project.automation.push_back(std::move(lane));

    Pattern unique;
    unique.id = "scope.pattern.unique";
    unique.name = "Scoped phrase";
    unique.loopDuration = {16, 1};
    Note uniqueNote;
    uniqueNote.id = "scope.note.unique";
    uniqueNote.start = {1, 1};
    uniqueNote.length = {1, 1};
    uniqueNote.pitch = 60;
    unique.notes.push_back(std::move(uniqueNote));
    project.patterns.push_back(unique);
    Clip uniqueClip;
    uniqueClip.id = "scope.clip.unique";
    uniqueClip.trackId = std::string(kDemoMidSawTrackId);
    uniqueClip.start = {64, 1};
    uniqueClip.length = {16, 1};
    uniqueClip.patternId = unique.id;
    project.clips.push_back(uniqueClip);

    Pattern reused;
    reused.id = "scope.pattern.reused";
    reused.name = "Reused phrase";
    reused.loopDuration = {4, 1};
    Note reusedNote;
    reusedNote.id = "scope.note.reused";
    reusedNote.start = {1, 1};
    reusedNote.length = {1, 1};
    reusedNote.pitch = 62;
    reused.notes.push_back(std::move(reusedNote));
    project.patterns.push_back(reused);
    for (const auto& [id, start] : {std::pair{"scope.clip.reused-a", 100},
                                    std::pair{"scope.clip.reused-b", 104}}) {
        Clip clip;
        clip.id = id;
        clip.trackId = std::string(kDemoMidSawTrackId);
        clip.start = {start, 1};
        clip.length = {4, 1};
        clip.patternId = reused.id;
        project.clips.push_back(std::move(clip));
    }
    return project;
}

[[nodiscard]] Project controlChainProject(bool terminalCrossTrack) {
    auto project = scopeProject();
    auto* sourceTrack = findTrack(project, kDemoMidSawTrackId);
    if (!sourceTrack) throw std::runtime_error("control-chain fixture track is missing");
    const auto addDevice = [&](std::string id, std::string kind, Track& track) {
        Device device;
        device.id = std::move(id);
        device.kind = std::move(kind);
        for (const auto& parameter : catalog_parameters(device.kind)) {
            device.parameters.emplace(parameter.key, parameter.defaultValue);
        }
        track.deviceIds.push_back(device.id);
        project.devices.push_back(std::move(device));
    };
    addDevice("scope.macro1", "macro", *sourceTrack);
    addDevice("scope.macro2", "macro", *sourceTrack);
    std::string terminalDevice = "demo.upper_saw.high_pass";
    if (!terminalCrossTrack) {
        addDevice("scope.filter", "filter", *sourceTrack);
        terminalDevice = "scope.filter";
    }
    Modulation first;
    first.id = "scope.control.macro1-macro2";
    first.sourceDeviceId = "scope.macro1";
    first.target = {"scope.macro2", "value"};
    first.amount = 1.0;
    first.bipolar = false;
    project.modulations.push_back(std::move(first));
    Modulation second;
    second.id = "scope.control.macro2-filter";
    second.sourceDeviceId = "scope.macro2";
    second.target = {terminalDevice, "cutoff"};
    second.amount = 1.0;
    second.bipolar = false;
    Modulation cycle;
    cycle.id = "scope.control.macro2-macro1-cycle";
    cycle.sourceDeviceId = "scope.macro2";
    cycle.target = {"scope.macro1", "value"};
    cycle.amount = 0.25;
    cycle.bipolar = false;
    project.modulations.push_back(std::move(cycle));
    project.modulations.push_back(std::move(second));
    return project;
}

[[nodiscard]] Json rpc(Session& session, std::string_view method, Json params,
                       const ClientContext& client, std::string id) {
    return session.dispatch({{"jsonrpc", "2.0"}, {"id", std::move(id)},
                             {"method", method}, {"params", std::move(params)}}, client);
}

[[nodiscard]] std::string errorCode(const Json& response) {
    if (!response.contains("error")) return {};
    return response.at("error").value("data", Json::object()).value("code", std::string{});
}

[[nodiscard]] std::string createBranch(Session& session, std::string name) {
    const auto studio = ClientContext::trustedStudio();
    const auto state = session.state(studio);
    const auto response = rpc(session, "branch", {
        {"name", name}, {"from_revision", state.headRevision}, {"source_branch", "main"},
        {"private", true}, {"idempotency_key", name + "-branch"},
    }, studio, name + "-branch");
    REQUIRE_MESSAGE(response.contains("result"), response.dump());
    return response.at("result").at("head_revision").get<std::string>();
}

[[nodiscard]] ClientContext scopedClient(std::string branch, LiveEditScope scope) {
    ClientContext client;
    client.clientId = "live-scope-client";
    client.permissions = {Permission::readProject, Permission::writeBranch};
    client.readableBranches.insert(branch);
    client.liveEditScope = std::make_shared<const LiveEditScope>(std::move(scope));
    return client;
}

[[nodiscard]] Json edit(Session& session, const ClientContext& client,
                        std::string_view branch, Json operations, std::string key) {
    const auto before = session.snapshot(client, branch);
    return rpc(session, "edit", {
        {"branch", branch}, {"base_revision", before.revisionId},
        {"idempotency_key", key + "-edit"}, {"ops", std::move(operations)},
    }, client, key + "-edit-request");
}

[[nodiscard]] Json commit(Session& session, const ClientContext& client,
                          std::string_view branch, const Json& staged, std::string key) {
    if (!staged.contains("result")) return staged;
    return rpc(session, "commit", {
        {"branch", branch}, {"transaction_id", staged.at("result").at("transaction_id")},
        {"expected_head", staged.at("result").at("base_revision")},
        {"idempotency_key", key + "-commit"},
    }, client, key + "-commit-request");
}

[[nodiscard]] std::optional<double> parameterValue(const Project& project,
                                                   std::string_view deviceId,
                                                   std::string_view key) {
    const auto* device = findDevice(project, deviceId);
    if (!device) return std::nullopt;
    const auto found = device->parameters.find(key);
    return found == device->parameters.end() ? std::nullopt : std::optional{found->second};
}


class SocketClient {
public:
    explicit SocketClient(const std::filesystem::path& path) {
        fd_ = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd_ < 0) throw std::runtime_error("scope test socket creation failed");
        sockaddr_un address{};
        address.sun_family = AF_UNIX;
        const auto socketPath = path.string();
        if (socketPath.size() >= sizeof(address.sun_path)) {
            ::close(fd_);
            fd_ = -1;
            throw std::runtime_error("scope test socket path is too long");
        }
        std::copy(socketPath.begin(), socketPath.end(), address.sun_path);
        if (::connect(fd_, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0) {
            ::close(fd_);
            fd_ = -1;
            throw std::runtime_error("scope test socket connect failed");
        }
        timeval timeout{3, 0};
        (void)::setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    }
    ~SocketClient() { if (fd_ >= 0) ::close(fd_); }
    SocketClient(const SocketClient&) = delete;
    SocketClient& operator=(const SocketClient&) = delete;

    void send(const Json& request) {
        auto bytes = request.dump();
        bytes.push_back(static_cast<char>(10));
        std::size_t offset = 0;
        while (offset < bytes.size()) {
            const auto written = ::send(fd_, bytes.data() + offset, bytes.size() - offset,
                                        MSG_NOSIGNAL);
            if (written <= 0) throw std::runtime_error("scope test socket send failed");
            offset += static_cast<std::size_t>(written);
        }
    }

    Json receive() {
        while (true) {
            if (const auto newline = pending_.find(static_cast<char>(10)); newline != std::string::npos) {
                auto line = pending_.substr(0, newline);
                pending_.erase(0, newline + 1U);
                return Json::parse(line);
            }
            pollfd descriptor{fd_, POLLIN, 0};
            if (::poll(&descriptor, 1, 3000) <= 0) {
                throw std::runtime_error("scope test socket response timed out");
            }
            char buffer[4096];
            const auto count = ::recv(fd_, buffer, sizeof(buffer), 0);
            if (count <= 0) throw std::runtime_error("scope test socket receive failed");
            pending_.append(buffer, static_cast<std::size_t>(count));
        }
    }

private:
    int fd_{-1};
    std::string pending_;
};
class SessionDispatcher {
    using Work = std::function<void(Session&)>;
public:
    SessionDispatcher(std::filesystem::path root, Project project)
        : worker_([this, root = std::move(root), project = std::move(project)]() mutable {
            SessionOptions options;
            options.compileCandidate = [](const Project&) -> std::optional<std::string> {
                return std::nullopt;
            };
            std::unique_ptr<Session> session;
            try {
                session = Session::createNew(root, std::move(project), std::move(options));
                initialized_.set_value();
            } catch (...) {
                initialized_.set_exception(std::current_exception());
                return;
            }
            for (;;) {
                Work work;
                {
                    std::unique_lock lock(mutex_);
                    changed_.wait(lock, [this] { return stopping_ || !pending_.empty(); });
                    if (stopping_ && pending_.empty()) return;
                    work = std::move(pending_.front());
                    pending_.pop_front();
                }
                work(*session);
            }
        }) {
        try {
            initialized_.get_future().get();
        } catch (...) {
            if (worker_.joinable()) worker_.join();
            throw;
        }
    }

    ~SessionDispatcher() {
        {
            std::lock_guard lock(mutex_);
            stopping_ = true;
        }
        changed_.notify_all();
        if (worker_.joinable()) worker_.join();
    }

    void dispatch(Json request, ClientContext client, std::stop_token stopToken,
                  GatewayCompletion completion) {
        {
            std::lock_guard lock(mutex_);
            pending_.push_back(
                [request = std::move(request), client = std::move(client), stopToken,
                 completion = std::move(completion)](Session& session) mutable {
                    const Json id = request.value("id", Json(nullptr));
                    if (stopToken.stop_requested()) {
                        completion({{"jsonrpc", "2.0"}, {"id", id},
                                    {"error", {{"code", -32800}, {"message", "request cancelled"},
                                               {"data", {{"code", "CANCELLED"}}}}}});
                        return;
                    }
                    Json response;
                    try {
                        response = session.dispatch(request, client);
                    } catch (...) {
                        response = {{"jsonrpc", "2.0"}, {"id", id},
                                    {"error", {{"code", -32603}, {"message", "Session dispatch failed"}}}};
                    }
                    completion(std::move(response));
                });
        }
        changed_.notify_one();
    }

private:
    std::promise<void> initialized_;
    std::mutex mutex_;
    std::condition_variable changed_;
    std::deque<Work> pending_;
    bool stopping_{false};
    std::thread worker_;
};
} // namespace

TEST_CASE("explicit live-edit scope confines staged edits, commits, and main writes") {
    TempRoot root;
    SessionOptions options;
    options.compileCandidate = [](const Project&) -> std::optional<std::string> { return std::nullopt; };
    auto session = Session::createNew(root.path, scopeProject(), std::move(options));
    const auto branchHead = createBranch(*session, "scope-parameter");

    LiveEditScope parameterScope;
    parameterScope.branch = "scope-parameter";
    parameterScope.trackId = std::string(kDemoChordBusTrackId);
    parameterScope.deviceId = "demo.chord_bus.filter";
    parameterScope.parameterId = "cutoff";
    parameterScope.operations = {LiveEditOperation::parameterSet};
    const auto client = scopedClient("scope-parameter", parameterScope);
    REQUIRE(session->snapshot(client, "scope-parameter").revisionId == branchHead);

    const auto staged = edit(*session, client, "scope-parameter", Json::array({{
        {"op", "parameter.set"}, {"target", "demo.chord_bus.filter/cutoff"},
        {"value", 6000.0}, {"unit", "Hz"},
    }}), "allowed-parameter");
    REQUIRE(staged.contains("result"));
    const auto committed = commit(*session, client, "scope-parameter", staged, "allowed-parameter");
    REQUIRE(committed.contains("result"));
    REQUIRE(committed["result"].contains("live_edit_change"));
    CHECK(committed["result"]["live_edit_change"]["branch"] == "scope-parameter");
    CHECK(committed["result"]["live_edit_change"]["track_id"] == kDemoChordBusTrackId);
    CHECK(committed["result"]["live_edit_change"]["operations"] == Json::array({"parameter.set"}));
    CHECK(parameterValue(session->snapshot(client, "scope-parameter"),
                         "demo.chord_bus.filter", "cutoff") == doctest::Approx(6000.0));

    const auto stagedForCommit = edit(*session, client, "scope-parameter", Json::array({{
        {"op", "parameter.set"}, {"target", "demo.chord_bus.filter/cutoff"},
        {"value", 5000.0}, {"unit", "Hz"},
    }}), "commit-scope-revalidation");
    REQUIRE(stagedForCommit.contains("result"));
    auto narrowerAtCommit = client;
    auto otherParameterScope = parameterScope;
    otherParameterScope.parameterId = "resonance";
    narrowerAtCommit.liveEditScope = std::make_shared<const LiveEditScope>(otherParameterScope);
    CHECK(errorCode(commit(*session, narrowerAtCommit, "scope-parameter", stagedForCommit,
                           "commit-scope-revalidation")) == "PERMISSION_DENIED");
    CHECK(commit(*session, client, "scope-parameter", stagedForCommit,
                 "commit-scope-revalidation-retry").contains("result"));
    const auto otherParameter = edit(*session, client, "scope-parameter", Json::array({{
        {"op", "parameter.set"}, {"target", "demo.upper_saw.high_pass/cutoff"},
        {"value", 4000.0}, {"unit", "Hz"},
    }}), "outside-track");
    CHECK(errorCode(otherParameter) == "PERMISSION_DENIED");
    const auto structural = edit(*session, client, "scope-parameter", Json::array({{
        {"op", "track.rename"}, {"track_id", "demo.chord_bus"}, {"name", "renamed"},
    }}), "unsupported-structure");
    CHECK(errorCode(structural) == "PERMISSION_DENIED");
    const auto otherBranch = rpc(*session, "edit", {
        {"branch", "main"}, {"base_revision", session->state(ClientContext::trustedStudio()).headRevision},
        {"idempotency_key", "wrong-branch"}, {"ops", Json::array()},
    }, client, "wrong-branch-request");
    CHECK(errorCode(otherBranch) == "PERMISSION_DENIED");
    CHECK(errorCode(rpc(*session, "undo", {
        {"branch", "scope-parameter"}, {"idempotency_key", "blocked-undo"},
    }, client, "blocked-undo")) == "PERMISSION_DENIED");
    CHECK(errorCode(rpc(*session, "merge", {
        {"branch", "scope-parameter"}, {"idempotency_key", "blocked-merge"},
    }, client, "blocked-merge")) == "PERMISSION_DENIED");

    LiveEditScope timeless;
    timeless.branch = "scope-parameter";
    timeless.trackId = std::string(kDemoChordBusTrackId);
    timeless.deviceId = "demo.chord_bus.filter";
    timeless.parameterId = "cutoff";
    timeless.startQn = MusicalTime{64, 1};
    timeless.endQn = MusicalTime{72, 1};
    timeless.operations = {LiveEditOperation::parameterSet};
    const auto timedBaseClient = scopedClient("scope-parameter", timeless);
    const auto timedBaseEdit = edit(*session, timedBaseClient, "scope-parameter", Json::array({{
        {"op", "parameter.set"}, {"target", "demo.chord_bus.filter/cutoff"},
        {"value", 5000.0}, {"unit", "Hz"},
    }}), "timed-base-denied");
    CHECK(errorCode(timedBaseEdit) == "PERMISSION_DENIED");

    LiveEditScope mainScope = parameterScope;
    mainScope.branch = "main";
    mainScope.mainWriteOptIn = true;
    mainScope.confirmedMainWrite = true;
    ClientContext mainClient;
    mainClient.clientId = "confirmed-main-live-client";
    mainClient.permissions = {Permission::readProject, Permission::writeMain};
    mainClient.readableBranches = {"main"};
    mainClient.liveEditScope = std::make_shared<const LiveEditScope>(mainScope);
    const auto mainStaged = edit(*session, mainClient, "main", Json::array({{
        {"op", "parameter.set"}, {"target", "demo.chord_bus.filter/cutoff"},
        {"value", 5500.0}, {"unit", "Hz"},
    }}), "confirmed-main-write");
    REQUIRE(mainStaged.contains("result"));
    CHECK(commit(*session, mainClient, "main", mainStaged, "confirmed-main-write").contains("result"));

    mainScope.confirmedMainWrite = false;
    ClientContext unconfirmedMain = mainClient;
    unconfirmedMain.liveEditScope = std::make_shared<const LiveEditScope>(mainScope);
    CHECK(errorCode(edit(*session, unconfirmedMain, "main", Json::array({{
        {"op", "parameter.set"}, {"target", "demo.chord_bus.filter/cutoff"},
        {"value", 5000.0}, {"unit", "Hz"},
    }}), "unconfirmed-main-denied")) == "PERMISSION_DENIED");
}

TEST_CASE("bounded automation and track-note scopes check curve support and reused patterns") {
    TempRoot root;
    SessionOptions options;
    options.compileCandidate = [](const Project&) -> std::optional<std::string> { return std::nullopt; };
    auto session = Session::createNew(root.path, scopeProject(), std::move(options));

    const auto automationBranchHead = createBranch(*session, "scope-automation");
    CHECK_FALSE(automationBranchHead.empty());
    LiveEditScope automationScope;
    automationScope.branch = "scope-automation";
    automationScope.trackId = std::string(kDemoChordBusTrackId);
    automationScope.deviceId = "demo.chord_bus.filter";
    automationScope.parameterId = "cutoff";
    automationScope.startQn = MusicalTime{64, 1};
    automationScope.endQn = MusicalTime{72, 1};
    automationScope.operations = {LiveEditOperation::automationPoints};
    const auto automationClient = scopedClient("scope-automation", automationScope);
    const auto automationEdit = edit(*session, automationClient, "scope-automation", Json::array({{
        {"op", "automation.point.set"}, {"automation_id", "scope.automation"},
        {"at", {{"numerator", 68}, {"denominator", 1}}},
        {"value", 7000.0}, {"unit", "Hz"},
    }}), "bounded-automation-allowed");
    REQUIRE(automationEdit.contains("result"));
    const auto automationCommit = commit(*session, automationClient, "scope-automation",
                                         automationEdit, "bounded-automation-allowed");
    REQUIRE(automationCommit.contains("result"));
    REQUIRE(automationCommit["result"].contains("live_edit_change"));
    CHECK(automationCommit["result"]["live_edit_change"]["start_qn"]["numerator"] == 64);
    CHECK(automationCommit["result"]["live_edit_change"]["start_qn"]["denominator"] == 1);
    CHECK(automationCommit["result"]["live_edit_change"]["end_qn"]["numerator"] == 72);
    CHECK(automationCommit["result"]["live_edit_change"]["end_qn"]["denominator"] == 1);
    const auto beyondEnd = edit(*session, automationClient, "scope-automation", Json::array({{
        {"op", "automation.point.set"}, {"automation_id", "scope.automation"},
        {"at", {{"numerator", 72}, {"denominator", 1}}},
        {"value", 6000.0}, {"unit", "Hz"},
    }}), "bounded-automation-outside");
    CHECK(errorCode(beyondEnd) == "PERMISSION_DENIED");

    const auto notesBranchHead = createBranch(*session, "scope-notes");
    CHECK_FALSE(notesBranchHead.empty());
    LiveEditScope notesScope;
    notesScope.branch = "scope-notes";
    notesScope.trackId = std::string(kDemoMidSawTrackId);
    notesScope.startQn = MusicalTime{64, 1};
    notesScope.endQn = MusicalTime{72, 1};
    notesScope.operations = {LiveEditOperation::trackNotes};
    const auto notesClient = scopedClient("scope-notes", notesScope);
    const auto noteEdit = edit(*session, notesClient, "scope-notes", Json::array({{
        {"op", "note.update"}, {"pattern_id", "scope.pattern.unique"},
        {"note_id", "scope.note.unique"}, {"scope", "shared"},
        {"fields", {{"pitch", 61}}},
    }}), "bounded-note-allowed");
    REQUIRE(noteEdit.contains("result"));
    const auto noteCommit = commit(*session, notesClient, "scope-notes", noteEdit,
                                   "bounded-note-allowed");
    REQUIRE(noteCommit.contains("result"));
    REQUIRE(noteCommit["result"].contains("live_edit_change"));
    CHECK(noteCommit["result"]["live_edit_change"]["start_qn"]["numerator"] == 65);
    CHECK(noteCommit["result"]["live_edit_change"]["start_qn"]["denominator"] == 1);
    CHECK(noteCommit["result"]["live_edit_change"]["end_qn"]["numerator"] == 66);
    CHECK(noteCommit["result"]["live_edit_change"]["end_qn"]["denominator"] == 1);
    const auto outOfRangeNote = edit(*session, notesClient, "scope-notes", Json::array({{
        {"op", "note.update"}, {"pattern_id", "scope.pattern.unique"},
        {"note_id", "scope.note.unique"}, {"scope", "shared"},
        {"fields", {{"start", {{"numerator", 8}, {"denominator", 1}}}}},
    }}), "bounded-note-outside");
    CHECK(errorCode(outOfRangeNote) == "PERMISSION_DENIED");

    const auto reusedPattern = edit(*session, notesClient, "scope-notes", Json::array({{
        {"op", "note.update"}, {"pattern_id", "scope.pattern.reused"},
        {"note_id", "scope.note.reused"}, {"scope", "shared"},
        {"fields", {{"pitch", 63}}},
    }}), "reused-pattern-denied");
    CHECK(errorCode(reusedPattern) == "PERMISSION_DENIED");
}

TEST_CASE("transitive control dependencies confine live scopes and trigger terminal HUMAN_OVERRIDE") {
    TempRoot sameRoot;
    SessionOptions sameOptions;
    sameOptions.compileCandidate = [](const Project&) -> std::optional<std::string> { return std::nullopt; };
    auto sameSession = Session::createNew(sameRoot.path, controlChainProject(false),
                                         std::move(sameOptions));
    REQUIRE_FALSE(createBranch(*sameSession, "control-same-scope").empty());
    LiveEditScope sameScope;
    sameScope.branch = "control-same-scope";
    sameScope.trackId = std::string(kDemoMidSawTrackId);
    sameScope.operations = {LiveEditOperation::parameterSet};
    const auto sameClient = scopedClient("control-same-scope", sameScope);
    const auto sameStaged = edit(*sameSession, sameClient, "control-same-scope", Json::array({{
        {"op", "parameter.set"}, {"target", "scope.macro1/value"},
        {"value", 0.7}, {"unit", "normalized"},
    }}), "same-scope-control-chain");
    REQUIRE(sameStaged.contains("result"));
    CHECK(commit(*sameSession, sameClient, "control-same-scope", sameStaged,
                 "same-scope-control-chain").contains("result"));

    TempRoot crossRoot;
    SessionOptions crossOptions;
    crossOptions.compileCandidate = [](const Project&) -> std::optional<std::string> { return std::nullopt; };
    auto crossSession = Session::createNew(crossRoot.path, controlChainProject(true),
                                           std::move(crossOptions));
    REQUIRE_FALSE(createBranch(*crossSession, "control-cross-scope").empty());
    LiveEditScope crossScope = sameScope;
    crossScope.branch = "control-cross-scope";
    const auto crossClient = scopedClient("control-cross-scope", crossScope);
    const auto crossStaged = edit(*crossSession, crossClient, "control-cross-scope", Json::array({{
        {"op", "parameter.set"}, {"target", "scope.macro1/value"},
        {"value", 0.7}, {"unit", "normalized"},
    }}), "cross-track-control-chain");
    CHECK(errorCode(crossStaged) == "PERMISSION_DENIED");

    TempRoot gestureRoot;
    SessionOptions gestureOptions;
    gestureOptions.compileCandidate = [](const Project&) -> std::optional<std::string> { return std::nullopt; };
    const auto gestureProject = controlChainProject(true);
    auto gestureSession = Session::createNew(gestureRoot.path, gestureProject,
                                             std::move(gestureOptions));
    const auto studio = ClientContext::trustedStudio();
    const ParameterAddress terminalTarget{"demo.upper_saw.high_pass", "cutoff"};
    const auto* terminalDevice = findDevice(gestureProject, terminalTarget.deviceId);
    REQUIRE(terminalDevice != nullptr);
    const auto [gesture, begun] = gestureSession->beginGesture(
        studio, "main", terminalTarget, terminalDevice->parameters.at("cutoff"));
    REQUIRE(begun.ok);
    ClientContext legacyWriter;
    legacyWriter.clientId = "terminal-gesture-control-writer";
    legacyWriter.permissions = {Permission::readProject, Permission::writeMain};
    legacyWriter.readableBranches = {"main"};
    legacyWriter.writableBranches = {"main"};
    const auto base = gestureSession->state(studio).headRevision;
    const auto overridden = rpc(*gestureSession, "edit", {
        {"branch", "main"}, {"base_revision", base},
        {"idempotency_key", "terminal-control-override"},
        {"ops", Json::array({{{"op", "parameter.set"},
            {"target", "scope.macro1/value"}, {"value", 0.7}, {"unit", "normalized"}}})},
    }, legacyWriter, "terminal-control-override-request");
    CHECK_MESSAGE(errorCode(overridden) == "HUMAN_OVERRIDE", overridden.dump());
    CHECK(gestureSession->cancelGesture(studio, gesture.value).ok);
}

TEST_CASE("Gateway grants reject empty, broad, timeless, and unconfirmed live scopes") {
    TempRoot root;
    std::filesystem::create_directories(root.path);
    std::filesystem::permissions(root.path, std::filesystem::perms::owner_all,
                                 std::filesystem::perm_options::replace);
    GatewayOptions options;
    options.runtimeDirectory = root.path;
    options.requireGrant = true;
    auto server = LocalGateway::start(std::move(options),
        [](Json, ClientContext, std::stop_token, GatewayCompletion complete) {
            complete(Json::object());
        });

    LiveEditScope live;
    live.branch = "take-a";
    live.trackId = "track-a";
    live.operations = {LiveEditOperation::trackNotes};
    GatewayScope grant;
    grant.permissions = {Permission::readProject, Permission::writeBranch};
    grant.readableBranches = {"take-a"};
    grant.liveEditScope = std::make_shared<const LiveEditScope>(live);
    CHECK(!server->issueGrant("scoped-client", grant).token.empty());

    auto broad = grant;
    broad.writableBranches = {"take-a"};
    CHECK_THROWS_AS((void)server->issueGrant("broad-scope", broad), std::invalid_argument);
    auto empty = grant;
    live.operations.clear();
    empty.liveEditScope = std::make_shared<const LiveEditScope>(live);
    CHECK_THROWS_AS((void)server->issueGrant("empty-scope", empty), std::invalid_argument);
    auto missingTrack = grant;
    auto emptyTrackScope = *grant.liveEditScope;
    emptyTrackScope.trackId.clear();
    missingTrack.liveEditScope = std::make_shared<const LiveEditScope>(emptyTrackScope);
    CHECK_THROWS_AS((void)server->issueGrant("missing-track", missingTrack), std::invalid_argument);
    auto slashTrack = grant;
    auto slashTrackScope = *grant.liveEditScope;
    slashTrackScope.trackId = "track/a";
    slashTrack.liveEditScope = std::make_shared<const LiveEditScope>(slashTrackScope);
    CHECK_THROWS_AS((void)server->issueGrant("slash-track", slashTrack), std::invalid_argument);
    auto unpairedDevice = grant;
    auto unpairedDeviceScope = *grant.liveEditScope;
    unpairedDeviceScope.deviceId = "device-a";
    unpairedDevice.liveEditScope = std::make_shared<const LiveEditScope>(unpairedDeviceScope);
    CHECK_THROWS_AS((void)server->issueGrant("unpaired-device", unpairedDevice), std::invalid_argument);
    auto reversedRange = grant;
    auto reversedRangeScope = *grant.liveEditScope;
    reversedRangeScope.startQn = MusicalTime{8, 1};
    reversedRangeScope.endQn = MusicalTime{4, 1};
    reversedRange.liveEditScope = std::make_shared<const LiveEditScope>(reversedRangeScope);
    CHECK_THROWS_AS((void)server->issueGrant("reversed-range", reversedRange), std::invalid_argument);
    auto openRange = grant;
    auto openRangeScope = *grant.liveEditScope;
    openRangeScope.startQn = MusicalTime{4, 1};
    openRange.liveEditScope = std::make_shared<const LiveEditScope>(openRangeScope);
    CHECK_THROWS_AS((void)server->issueGrant("open-range", openRange), std::invalid_argument);

    auto timeless = grant;
    live.operations = {LiveEditOperation::parameterSet};
    live.deviceId = "device-a";
    live.parameterId = "cutoff";
    live.startQn = MusicalTime{4, 1};
    live.endQn = MusicalTime{8, 1};
    timeless.liveEditScope = std::make_shared<const LiveEditScope>(live);
    CHECK_THROWS_AS((void)server->issueGrant("timeless-scope", timeless), std::invalid_argument);

    auto main = grant;
    live.branch = "main";
    live.startQn.reset();
    live.endQn.reset();
    live.operations = {LiveEditOperation::parameterSet};
    live.mainWriteOptIn = true;
    live.confirmedMainWrite = false;
    main.permissions = {Permission::readProject, Permission::writeMain};
    main.readableBranches = {"main"};
    main.liveEditScope = std::make_shared<const LiveEditScope>(live);
    CHECK_THROWS_AS((void)server->issueGrant("unconfirmed-main", main), std::invalid_argument);
    live.confirmedMainWrite = true;
    main.liveEditScope = std::make_shared<const LiveEditScope>(live);
    CHECK(!server->issueGrant("confirmed-main", main).token.empty());
    server->stop();
}

TEST_CASE("Gateway emits a validated live-edit activity only for matching committed scope data") {
    TempRoot root;
    std::filesystem::create_directories(root.path);
    std::filesystem::permissions(root.path, std::filesystem::perms::owner_all,
                                 std::filesystem::perm_options::replace);
    std::mutex activityMutex;
    std::condition_variable activityChanged;
    std::vector<GatewayActivityEvent> activities;
    GatewayOptions options;
    options.runtimeDirectory = root.path;
    options.requireGrant = true;
    options.activityHandler = [&](GatewayActivityEvent event) {
        {
            std::lock_guard lock(activityMutex);
            activities.push_back(std::move(event));
        }
        activityChanged.notify_all();
    };
    std::atomic<int> dispatchCount{0};
    auto server = LocalGateway::start(std::move(options),
        [&](Json request, ClientContext, std::stop_token, GatewayCompletion complete) {
            const auto index = dispatchCount.fetch_add(1);
            const std::string track = index == 1 ? "track-outside" : "track-a";
            const int startQn = index == 2 ? 63 : 64;
            const int endQn = index == 2 ? 65 : 72;
            Json result{{"branch", "take-a"}, {"revision", "r2"},
                {"live_edit_change", {{"branch", "take-a"}, {"track_id", track},
                    {"device_id", nullptr}, {"parameter_id", nullptr},
                    {"start_qn", {{"numerator", startQn}, {"denominator", 1}}},
                    {"end_qn", {{"numerator", endQn}, {"denominator", 1}}},
                    {"operations", Json::array({"track.notes"})}}}};
            if (index == 3) result.erase("revision");
            if (index == 4) result.erase("branch");
            complete({{"jsonrpc", "2.0"}, {"id", request.at("id")},
                      {"result", std::move(result)}});
        });

    LiveEditScope scope;
    scope.branch = "take-a";
    scope.trackId = "track-a";
    scope.operations = {LiveEditOperation::trackNotes};
    scope.startQn = MusicalTime{64, 1};
    scope.endQn = MusicalTime{72, 1};
    GatewayScope grantScope;
    grantScope.permissions = {Permission::readProject, Permission::writeBranch};
    grantScope.readableBranches = {"take-a"};
    grantScope.liveEditScope = std::make_shared<const LiveEditScope>(scope);
    const auto grant = server->issueGrant("activity-client", grantScope);
    SocketClient client(server->socketPath());
    client.send({{"jsonrpc", "2.0"}, {"id", 1}, {"method", "gateway.handshake"},
        {"params", {{"api_version", 1}, {"client_identity", grant.clientIdentity},
            {"grant", grant.token},
            {"live_edit_scope", {{"branch", "main"}, {"track_id", "hostile-track"},
                {"operations", Json::array({"parameter.set"})}}},
            {"capabilities", {{"audio", false}, {"image", false},
                {"structured_data", true}, {"local_file_refs", false}}}}}});
    const auto hello = client.receive();
    REQUIRE(hello.contains("result"));
    CHECK(std::find(hello["result"]["methods"].begin(), hello["result"]["methods"].end(),
                    "commit") != hello["result"]["methods"].end());
    CHECK(hello["result"]["scope"]["writable_branches"].empty());
    CHECK(hello["result"]["scope"]["live_edit_scope"]["branch"] == "take-a");
    CHECK(hello["result"]["scope"]["live_edit_scope"]["track_id"] == "track-a");

    const auto sendCommit = [&](int id) {
        client.send({{"jsonrpc", "2.0"}, {"id", id}, {"method", "commit"},
            {"params", {{"branch", "take-a"}, {"expected_head", "r1"},
                {"revision", "fabricated-old-revision"},
                {"transaction_id", "tx-" + std::to_string(id)}}}});
        return client.receive();
    };
    REQUIRE(sendCommit(2).contains("result"));
    const auto waitForCommitActivity = [&](std::size_t count) {
        std::unique_lock lock(activityMutex);
        return activityChanged.wait_for(lock, std::chrono::seconds(3), [&] {
            return std::count_if(activities.begin(), activities.end(),
                [](const GatewayActivityEvent& event) {
                    return event.kind == GatewayActivityKind::rpcResponse &&
                           event.method == "commit";
                }) >= static_cast<std::ptrdiff_t>(count);
        });
    };
    REQUIRE(waitForCommitActivity(1));
    {
        std::lock_guard lock(activityMutex);
        const auto event = std::find_if(activities.begin(), activities.end(),
            [](const GatewayActivityEvent& item) {
                return item.kind == GatewayActivityKind::rpcResponse && item.method == "commit";
            });
        REQUIRE(event != activities.end());
        REQUIRE(event->liveEditChange.has_value());
        CHECK(event->branch == "take-a");
        CHECK(event->revision == "r2");
        CHECK(event->revision != "fabricated-old-revision");
        CHECK(event->hostGrant);
        CHECK(event->liveEditChange->trackId == "track-a");
        CHECK(event->liveEditChange->operations.contains(LiveEditOperation::trackNotes));
        REQUIRE(event->liveEditChange->startQn.has_value());
        REQUIRE(event->liveEditChange->endQn.has_value());
        CHECK(event->liveEditChange->startQn->numerator == 64);
        CHECK(event->liveEditChange->endQn->numerator == 72);
    }

    REQUIRE(sendCommit(3).contains("result"));
    REQUIRE(waitForCommitActivity(2));
    {
        std::lock_guard lock(activityMutex);
        std::size_t commitCount = 0;
        const GatewayActivityEvent* latest = nullptr;
        for (const auto& event : activities) {
            if (event.kind != GatewayActivityKind::rpcResponse || event.method != "commit") continue;
            if (++commitCount == 2) latest = &event;
        }
        REQUIRE(latest != nullptr);
        CHECK_FALSE(latest->liveEditChange.has_value());
    }

    REQUIRE(sendCommit(4).contains("result"));
    REQUIRE(waitForCommitActivity(3));
    {
        std::lock_guard lock(activityMutex);
        std::size_t commitCount = 0;
        const GatewayActivityEvent* latest = nullptr;
        for (const auto& event : activities) {
            if (event.kind != GatewayActivityKind::rpcResponse || event.method != "commit") continue;
            if (++commitCount == 3) latest = &event;
        }
        REQUIRE(latest != nullptr);
        CHECK_FALSE(latest->liveEditChange.has_value());
    }

    REQUIRE(sendCommit(5).contains("result"));
    REQUIRE(waitForCommitActivity(4));
    {
        std::lock_guard lock(activityMutex);
        std::size_t commitCount = 0;
        const GatewayActivityEvent* latest = nullptr;
        for (const auto& event : activities) {
            if (event.kind != GatewayActivityKind::rpcResponse || event.method != "commit") continue;
            if (++commitCount == 4) latest = &event;
        }
        REQUIRE(latest != nullptr);
        CHECK(latest->branch == "take-a");
        CHECK(latest->revision.empty());
        CHECK_FALSE(latest->liveEditChange.has_value());
    }

    REQUIRE(sendCommit(6).contains("result"));
    REQUIRE(waitForCommitActivity(5));
    {
        std::lock_guard lock(activityMutex);
        std::size_t commitCount = 0;
        const GatewayActivityEvent* latest = nullptr;
        for (const auto& event : activities) {
            if (event.kind != GatewayActivityKind::rpcResponse || event.method != "commit") continue;
            if (++commitCount == 5) latest = &event;
        }
        REQUIRE(latest != nullptr);
        CHECK(latest->branch.empty());
        CHECK(latest->revision.empty());
        CHECK_FALSE(latest->liveEditChange.has_value());
    }
    server->stop();
}

TEST_CASE("real Session commits carry only trusted result revisions into live activity") {
    TempRoot root;
    const auto runtime = root.path / "gateway";
    std::filesystem::create_directories(runtime);
    std::filesystem::permissions(runtime, std::filesystem::perms::owner_all,
                                 std::filesystem::perm_options::replace);
    SessionDispatcher dispatcher(root.path / "session.divisi", scopeProject());
    std::mutex activityMutex;
    std::condition_variable activityChanged;
    std::vector<GatewayActivityEvent> activities;
    GatewayOptions options;
    options.runtimeDirectory = runtime;
    options.requireGrant = true;
    options.activityHandler = [&](GatewayActivityEvent event) {
        {
            std::lock_guard lock(activityMutex);
            activities.push_back(std::move(event));
        }
        activityChanged.notify_all();
    };
    auto server = LocalGateway::start(std::move(options),
        [&dispatcher](Json request, ClientContext client, std::stop_token stopToken,
                      GatewayCompletion complete) {
            dispatcher.dispatch(std::move(request), std::move(client), stopToken,
                                std::move(complete));
        });

    LiveEditScope live;
    live.branch = "main";
    live.trackId = std::string(kDemoChordBusTrackId);
    live.operations = {LiveEditOperation::parameterSet};
    live.mainWriteOptIn = true;
    live.confirmedMainWrite = true;
    GatewayScope grantScope;
    grantScope.permissions = {Permission::readProject, Permission::writeMain};
    grantScope.readableBranches = {"main"};
    grantScope.liveEditScope = std::make_shared<const LiveEditScope>(live);
    const auto grant = server->issueGrant("session-activity-client", grantScope);
    SocketClient client(server->socketPath());
    client.send({{"jsonrpc", "2.0"}, {"id", 1}, {"method", "gateway.handshake"},
        {"params", {{"api_version", 1}, {"client_identity", grant.clientIdentity},
            {"grant", grant.token},
            {"capabilities", {{"audio", false}, {"image", false},
                {"structured_data", true}, {"local_file_refs", false}}}}}});
    const auto hello = client.receive();
    REQUIRE(hello.contains("result"));
    CHECK(hello["result"]["scope"]["writable_branches"].empty());
    CHECK(hello["result"]["scope"]["live_edit_scope"]["track_id"] == kDemoChordBusTrackId);

    const auto sendRpc = [&](int id, std::string_view method, Json params) {
        client.send({{"jsonrpc", "2.0"}, {"id", id}, {"method", method},
                     {"params", std::move(params)}});
        return client.receive();
    };
    const auto summary = sendRpc(2, "inspect", {{"branch", "main"}, {"object", "summary"}});
    REQUIRE(summary.contains("result"));
    const auto baseRevision = summary["result"].value("revision", std::string{});
    REQUIRE_FALSE(baseRevision.empty());
    const auto staged = sendRpc(3, "edit", {
        {"branch", "main"}, {"base_revision", baseRevision},
        {"label", "activity projection regression"},
        {"idempotency_key", "activity-projection-real-session-edit"},
        {"ops", Json::array({{{"op", "parameter.set"},
            {"target", "demo.chord_bus.filter/cutoff"}, {"value", 10'500.0}, {"unit", "Hz"}}})},
    });
    REQUIRE(staged.contains("result"));
    const auto committed = sendRpc(4, "commit", {
        {"branch", "main"}, {"expected_head", baseRevision},
        {"revision", "fabricated-old-revision"},
        {"transaction_id", staged["result"].at("transaction_id")},
        {"idempotency_key", "activity-projection-real-session-commit"},
    });
    REQUIRE(committed.contains("result"));
    const auto& result = committed["result"];
    const auto committedRevision = result.value("revision", std::string{});
    REQUIRE_FALSE(committedRevision.empty());
    REQUIRE(result.contains("live_edit_change"));
    CHECK(result["live_edit_change"]["branch"] == "main");
    CHECK(result["live_edit_change"]["track_id"] == kDemoChordBusTrackId);
    CHECK(result["live_edit_change"]["operations"] == Json::array({"parameter.set"}));
    CHECK_FALSE(result["live_edit_change"].contains("label"));
    CHECK_FALSE(result["live_edit_change"].contains("transaction_id"));
    CHECK_FALSE(result["live_edit_change"].contains("value"));

    const auto waitForMethod = [&](std::string_view method, std::size_t count) {
        std::unique_lock lock(activityMutex);
        return activityChanged.wait_for(lock, std::chrono::seconds(3), [&] {
            return std::count_if(activities.begin(), activities.end(),
                [method](const GatewayActivityEvent& event) {
                    return event.kind == GatewayActivityKind::rpcResponse && event.method == method;
                }) >= static_cast<std::ptrdiff_t>(count);
        });
    };
    REQUIRE(waitForMethod("commit", 1));
    std::optional<GatewayActivityEvent> commitActivity;
    {
        std::lock_guard lock(activityMutex);
        const auto found = std::find_if(activities.begin(), activities.end(),
            [](const GatewayActivityEvent& event) {
                return event.kind == GatewayActivityKind::rpcResponse && event.method == "commit";
            });
        REQUIRE(found != activities.end());
        commitActivity = *found;
    }
    REQUIRE(commitActivity->liveEditChange.has_value());
    CHECK(commitActivity->hostGrant);
    CHECK(commitActivity->activityIdentity == grant.clientIdentity);
    CHECK(commitActivity->permissions.contains(Permission::writeMain));
    CHECK(commitActivity->branch == "main");
    CHECK(commitActivity->revision == committedRevision);
    CHECK(commitActivity->revision != "fabricated-old-revision");
    CHECK(commitActivity->liveEditChange->branch == "main");
    CHECK(commitActivity->liveEditChange->trackId == kDemoChordBusTrackId);
    CHECK(commitActivity->liveEditChange->operations.contains(LiveEditOperation::parameterSet));

    const auto status = sendRpc(5, "inspect", {{"branch", "main"}, {"object", "summary"}});
    REQUIRE(status.contains("result"));
    REQUIRE(waitForMethod("inspect", 2));
    {
        std::lock_guard lock(activityMutex);
        const auto found = std::find_if(activities.rbegin(), activities.rend(),
            [](const GatewayActivityEvent& event) {
                return event.kind == GatewayActivityKind::rpcResponse && event.method == "inspect";
            });
        REQUIRE(found != activities.rend());
        CHECK(found->revision == committedRevision);
        CHECK_FALSE(found->liveEditChange.has_value());
    }
    server->stop();
}

TEST_CASE("anonymous/default Gateway handshake cannot carry or synthesize a live scope") {
    TempRoot root;
    std::filesystem::create_directories(root.path);
    std::filesystem::permissions(root.path, std::filesystem::perms::owner_all,
                                 std::filesystem::perm_options::replace);
    GatewayOptions options;
    options.runtimeDirectory = root.path;
    GatewayScope anonymous;
    anonymous.permissions = {Permission::readProject, Permission::writeMain};
    anonymous.readableBranches = {"main"};
    LiveEditScope hostOnly;
    hostOnly.branch = "main";
    hostOnly.trackId = "track-main";
    hostOnly.deviceId = "device-main";
    hostOnly.parameterId = "cutoff";
    hostOnly.operations = {LiveEditOperation::parameterSet};
    hostOnly.mainWriteOptIn = true;
    hostOnly.confirmedMainWrite = true;
    anonymous.liveEditScope = std::make_shared<const LiveEditScope>(hostOnly);
    options.defaultScope = anonymous;
    auto server = LocalGateway::start(std::move(options),
        [](Json request, ClientContext, std::stop_token, GatewayCompletion complete) {
            complete({{"jsonrpc", "2.0"}, {"id", request.at("id")}, {"result", Json::object()}});
        });
    SocketClient client(server->socketPath());
    client.send({{"jsonrpc", "2.0"}, {"id", 1}, {"method", "gateway.handshake"},
        {"params", {{"api_version", 1}, {"client_identity", "anonymous-client"},
            {"live_edit_scope", {{"branch", "main"}, {"track_id", "hostile-track"},
                {"operations", Json::array({"parameter.set"})}}},
            {"capabilities", {{"audio", false}, {"image", false},
                {"structured_data", true}, {"local_file_refs", false}}}}}});
    const auto hello = client.receive();
    REQUIRE(hello.contains("result"));
    CHECK(hello["result"]["scope"]["live_edit_scope"].is_null());
    CHECK(std::find(hello["result"]["scope"]["permissions"].begin(),
                    hello["result"]["scope"]["permissions"].end(), "writeMain") ==
          hello["result"]["scope"]["permissions"].end());
    CHECK(std::find(hello["result"]["methods"].begin(), hello["result"]["methods"].end(),
                    "commit") == hello["result"]["methods"].end());
    server->stop();
}

TEST_CASE("R2 live-edit parameter scopes include linked legacy synth oscillator-two controls") {
    TempRoot root;
    auto project = make_demo_project(DemoVariant::dry);
    const auto synth = std::find_if(project.devices.begin(), project.devices.end(),
        [](const Device& device) { return device.kind == "synth"; });
    REQUIRE(synth != project.devices.end());
    const std::string synthId = synth->id;
    synth->parameters["unison"] = 1.0;
    synth->parameters.erase("osc2_unison");
    std::string trackId;
    for (const auto& track : project.tracks) {
        if (std::find(track.deviceIds.begin(), track.deviceIds.end(), synthId) !=
            track.deviceIds.end()) {
            trackId = track.id;
            break;
        }
    }
    REQUIRE_FALSE(trackId.empty());
    SessionOptions options;
    options.compileCandidate = [](const Project&) -> std::optional<std::string> {
        return std::nullopt;
    };
    auto session = Session::createNew(root.path, std::move(project), std::move(options));
    const auto branchHead = createBranch(*session, "scope-synth-alias");

    LiveEditScope scope;
    scope.branch = "scope-synth-alias";
    scope.trackId = trackId;
    scope.deviceId = synthId;
    scope.parameterId = "unison";
    scope.operations = {LiveEditOperation::parameterSet};
    const auto client = scopedClient("scope-synth-alias", std::move(scope));
    REQUIRE(session->snapshot(client, "scope-synth-alias").revisionId == branchHead);

    const auto staged = edit(*session, client, "scope-synth-alias", Json::array({{
        {"op", "parameter.set"}, {"target", synthId + "/unison"},
        {"value", 2.0}, {"unit", "voices"},
    }}), "scoped-synth-parent");
    REQUIRE_MESSAGE(staged.contains("result"), staged.dump());
    const auto committed = commit(*session, client, "scope-synth-alias", staged,
                                  "scoped-synth-parent");
    REQUIRE_MESSAGE(committed.contains("result"), committed.dump());
    CHECK(committed["result"]["live_edit_change"]["parameter_id"] == "unison");
    const auto directChild = edit(*session, client, "scope-synth-alias", Json::array({{
        {"op", "parameter.set"}, {"target", synthId + "/osc2_unison"},
        {"value", 3.0}, {"unit", "voices"},
    }}), "scoped-synth-child");
    CHECK(errorCode(directChild) == "PERMISSION_DENIED");
}

TEST_CASE("R2 live-edit parent scope ignores an explicitly overridden synth oscillator-two value") {
    TempRoot root;
    auto project = make_demo_project(DemoVariant::dry);
    const auto synth = std::find_if(project.devices.begin(), project.devices.end(),
        [](const Device& device) { return device.kind == "synth"; });
    REQUIRE(synth != project.devices.end());
    const std::string synthId = synth->id;
    synth->parameters["unison"] = 1.0;
    synth->parameters["osc2_unison"] = 3.0;
    std::string trackId;
    for (const auto& track : project.tracks) {
        if (std::find(track.deviceIds.begin(), track.deviceIds.end(), synthId) !=
            track.deviceIds.end()) {
            trackId = track.id;
            break;
        }
    }
    REQUIRE_FALSE(trackId.empty());
    SessionOptions options;
    options.compileCandidate = [](const Project&) -> std::optional<std::string> {
        return std::nullopt;
    };
    auto session = Session::createNew(root.path, std::move(project), std::move(options));
    (void)createBranch(*session, "scope-synth-explicit");

    LiveEditScope scope;
    scope.branch = "scope-synth-explicit";
    scope.trackId = trackId;
    scope.deviceId = synthId;
    scope.parameterId = "unison";
    scope.operations = {LiveEditOperation::parameterSet};
    const auto client = scopedClient("scope-synth-explicit", std::move(scope));
    const auto staged = edit(*session, client, "scope-synth-explicit", Json::array({{
        {"op", "parameter.set"}, {"target", synthId + "/unison"},
        {"value", 2.0}, {"unit", "voices"},
    }}), "scoped-explicit-synth-parent");
    REQUIRE_MESSAGE(staged.contains("result"), staged.dump());
    const auto committed = commit(*session, client, "scope-synth-explicit", staged,
                                  "scoped-explicit-synth-parent");
    REQUIRE_MESSAGE(committed.contains("result"), committed.dump());
}
