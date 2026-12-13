#include <divisi/demo.hpp>
#include <divisi/engine.hpp>
#include <divisi/commands.hpp>
#include <divisi/kit.hpp>
#include <divisi/live.hpp>
#include <divisi/session.hpp>
#include <divisi/media.hpp>

#include <doctest/doctest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <fstream>
#include <iterator>
#include <atomic>
#include <filesystem>
#include <string>
#include <stdexcept>
#include <utility>
#include <vector>

namespace {
using Json = nlohmann::json;

struct RecordingLiveSink final : divisi::LiveSink {
    std::vector<std::pair<std::string, std::string>> publications;
    std::vector<std::string> projectIds;
    std::vector<std::size_t> trackCounts;
    std::vector<std::string> masterTrackIds;
    bool publish_committed_snapshot(divisi::LiveCommittedSnapshot snapshot) override {
        publications.emplace_back(snapshot.branch, snapshot.revision);
        projectIds.push_back(snapshot.project ? snapshot.project->id : std::string{});
        trackCounts.push_back(snapshot.project ? snapshot.project->tracks.size() : 0);
        std::string masterId;
        if (snapshot.project) {
            const auto master = std::find_if(snapshot.project->tracks.begin(), snapshot.project->tracks.end(),
                [](const auto& track) { return track.kind == divisi::TrackKind::master; });
            if (master != snapshot.project->tracks.end()) masterId = master->id;
        }
        masterTrackIds.push_back(std::move(masterId));
        return true;
    }
    bool parameter_gesture_begin(const divisi::LiveParameterGesture&) noexcept override { return true; }
    bool parameter_gesture_change(const divisi::LiveParameterGesture&) noexcept override { return true; }
    bool parameter_gesture_cancel(const divisi::LiveParameterGesture&) noexcept override { return true; }
    bool parameter_gesture_end(const divisi::LiveParameterGesture&) noexcept override { return true; }
    bool submit_agent_parameter(const divisi::LiveParameterGesture&) noexcept override { return true; }
    bool invalidate_agent_target(const divisi::LiveParameterTarget&, std::uint64_t) noexcept override { return true; }
};

struct ScopedObservationProvider final : divisi::ObservationProvider {
    std::string owner;
    std::string projectId;
    std::filesystem::path root;
    static constexpr std::string_view jobId = "observation-test-job";

    Json submit(std::string_view method, const Json& params, const divisi::Project& snapshot,
                const std::filesystem::path& projectRoot,
                const divisi::ClientContext& client) override {
        if (method == "listen" || method == "observe") {
            owner = client.clientId;
            projectId = snapshot.id;
            root = projectRoot;
            return {{"job_id", jobId}, {"observation_id", jobId}, {"state", "queued"}};
        }
        if (params.value("observation_id", std::string{}) != jobId ||
            client.clientId != owner || snapshot.id != projectId ||
            projectRoot.lexically_normal() != root.lexically_normal()) {
            return {{"code", "NOT_FOUND"}};
        }
        if (method == "observation.status") return {{"job_id", jobId}, {"state", "completed"}};
        if (method == "observation.get") return {{"job_id", jobId}, {"result", "owned"}};
        if (method == "observation.cancel") return {{"job_id", jobId}, {"cancelled", true}};
        return {{"code", "UNSUPPORTED"}};
    }
};

struct ScratchRepository {
    std::filesystem::path root;
    explicit ScratchRepository(std::string_view name) {
        static std::atomic_uint64_t sequence{0};
        root = std::filesystem::current_path() / "build" / "Session" / "repositories" /
               (std::string(name) + "-" + std::to_string(sequence.fetch_add(1)) + ".divisi");
        std::filesystem::remove_all(root);
        std::filesystem::create_directories(root.parent_path());
    }
    ~ScratchRepository() { std::filesystem::remove_all(root); }
};

struct ScratchPath {
    std::filesystem::path path;
    bool directory{false};
    ScratchPath(std::filesystem::path value, bool isDirectory = false)
        : path(std::move(value)), directory(isDirectory) {}
    ScratchPath(const ScratchPath&) = delete;
    ScratchPath& operator=(const ScratchPath&) = delete;
    ScratchPath(ScratchPath&& other) noexcept
        : path(std::move(other.path)), directory(other.directory) {
        other.directory = false;
        other.path.clear();
    }
    ScratchPath& operator=(ScratchPath&&) = delete;
    ~ScratchPath() {
        std::error_code ignored;
        if (directory) std::filesystem::remove_all(path, ignored);
        else std::filesystem::remove(path, ignored);
    }
};

[[nodiscard]] ScratchPath writeTestWav(const std::filesystem::path& parent,
                                       std::string_view name,
                                       std::size_t frames,
                                       std::uint32_t sampleRate,
                                       std::uint32_t variant = 0) {
    const auto path = parent / (std::string(name) + ".wav");
    std::vector<divisi::Stereo> samples(frames);
    for (std::size_t i = 0; i < samples.size(); ++i) {
        const auto value = static_cast<float>((i * 37U + variant * 19U) % 997U) / 997.0F - 0.5F;
        samples[i] = {value * 0.4F, -value * 0.25F};
    }
    const auto written = divisi::write_wav(path, samples, sampleRate,
                                            divisi::WavEncoding::float32);
    if (!written) throw std::runtime_error(written.error().message);
    return ScratchPath(path);
}

void mutateSameSize(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("could not read test asset for mutation");
    std::vector<char> bytes{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    if (bytes.size() < 64) throw std::runtime_error("test WAV is unexpectedly short");
    bytes[bytes.size() / 2U] ^= 0x01;
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    if (!output) throw std::runtime_error("could not mutate test asset");
}

[[nodiscard]] divisi::SessionOptions testOptions() {
    divisi::SessionOptions options;
    options.compileCandidate = [](const divisi::Project&) -> std::optional<std::string> { return std::nullopt; };
    return options;
}

[[nodiscard]] Json rpc(divisi::Session& session, std::string_view method, Json params,
                       const divisi::ClientContext& client, std::string id = "test") {
    return session.dispatch({{"jsonrpc", "2.0"}, {"id", std::move(id)},
                             {"method", method}, {"params", std::move(params)}}, client);
}

[[nodiscard]] std::string errorCode(const Json& response) {
    if (!response.contains("error")) return {};
    return response.at("error").value("data", Json::object()).value("code", std::string{});
}

[[nodiscard]] const divisi::Clip& clipOnTrack(const divisi::Project& project, std::string_view trackId) {
    const auto it = std::find_if(project.clips.begin(), project.clips.end(), [&](const auto& clip) {
        return clip.trackId == trackId;
    });
    REQUIRE(it != project.clips.end());
    return *it;
}

[[nodiscard]] const divisi::Note& noteById(const divisi::Project& project,
                                           std::string_view patternId, std::string_view noteId) {
    const auto pattern = std::find_if(project.patterns.begin(), project.patterns.end(), [&](const auto& value) {
        return value.id == patternId;
    });
    REQUIRE(pattern != project.patterns.end());
    const auto note = std::find_if(pattern->notes.begin(), pattern->notes.end(), [&](const auto& value) {
        return value.id == noteId;
    });
    REQUIRE(note != pattern->notes.end());
    return *note;
}

[[nodiscard]] divisi::Device& device(divisi::Project& project, std::string_view id) {
    const auto it = std::find_if(project.devices.begin(), project.devices.end(), [&](const auto& value) {
        return value.id == id;
    });
    REQUIRE(it != project.devices.end());
    return *it;
}

[[nodiscard]] divisi::ClientContext candidateClient(std::string id = "agent-a") {
    divisi::ClientContext client;
    client.clientId = std::move(id);
    client.permissions = {divisi::Permission::readProject, divisi::Permission::createBranch,
                          divisi::Permission::writeBranch, divisi::Permission::rewind};
    client.readableBranches = {"main"};
    return client;
}

[[nodiscard]] std::string commitEdit(divisi::Session& session, const divisi::ClientContext& client,
                                     std::string branch, std::string baseRevision,
                                     Json ops, std::string key) {
    const auto edited = rpc(session, "edit", {
        {"branch", branch}, {"base_revision", baseRevision}, {"idempotency_key", key + "-edit"},
        {"label", key}, {"ops", std::move(ops)},
    }, client, key + "-edit-request");
    REQUIRE(edited.contains("result"));
    const auto tx = edited.at("result").at("transaction_id").get<std::string>();
    const auto committed = rpc(session, "commit", {
        {"branch", branch}, {"transaction_id", tx}, {"expected_head", baseRevision},
        {"idempotency_key", key + "-commit"},
    }, client, key + "-commit-request");
    REQUIRE(committed.contains("result"));
    return committed.at("result").at("revision").get<std::string>();
}
} // namespace

TEST_CASE("A02 shared Pattern edits and instance-only edits undo back to shared references") {
    ScratchRepository scratch("a02-pattern");
    auto project = divisi::make_demo_project(divisi::DemoVariant::dry);
    const std::string trackId{divisi::kDemoMidSawTrackId};
    const auto sourceClip = clipOnTrack(project, trackId);
    const std::string patternId = sourceClip.patternId;
    const auto& sourcePattern = *std::find_if(project.patterns.begin(), project.patterns.end(), [&](const auto& p) {
        return p.id == patternId;
    });
    REQUIRE(!sourcePattern.notes.empty());
    const std::string noteId = sourcePattern.notes.front().id;
    const int pitch = sourcePattern.notes.front().pitch;
    REQUIRE(pitch < 127);
    for (int i = 1; i < 4; ++i) {
        auto copy = sourceClip;
        copy.id = "demo.mid_saw.shared_copy_" + std::to_string(i);
        copy.start = divisi::MusicalTime{128 * i, 1};
        project.clips.push_back(std::move(copy));
    }

    auto session = divisi::Session::createNew(scratch.root, std::move(project), testOptions());
    const auto user = divisi::ClientContext::trustedStudio();
    const auto base = session->state(user).headRevision;
    const Json editParams = {
        {"branch", "main"}, {"base_revision", base}, {"idempotency_key", "a02-shared-edit"},
        {"label", "Edit shared source"},
        {"ops", Json::array({{{"op", "note.update"}, {"pattern_id", patternId}, {"note_id", noteId},
            {"scope", "shared"}, {"fields", {{"pitch", pitch + 1}}}}})},
    };
    const auto staged1 = rpc(*session, "edit", editParams, user, "a02-edit-1");
    const auto staged2 = rpc(*session, "edit", editParams, user, "a02-edit-2");
    REQUIRE(staged1.contains("result"));
    REQUIRE(staged2.contains("result"));
    CHECK(staged1.at("result").at("transaction_id") == staged2.at("result").at("transaction_id"));
    const auto tx = staged1.at("result").at("transaction_id").get<std::string>();
    const Json commitParams = {{"branch", "main"}, {"transaction_id", tx}, {"expected_head", base},
                              {"idempotency_key", "a02-shared-commit"}};
    const auto commit1 = rpc(*session, "commit", commitParams, user, "a02-commit-1");
    const auto commit2 = rpc(*session, "commit", commitParams, user, "a02-commit-2");
    REQUIRE(commit1.contains("result"));
    REQUIRE(commit2.contains("result"));
    CHECK(commit1.at("result").at("revision") == commit2.at("result").at("revision"));

    const auto shared = session->snapshot(user);
    CHECK(std::count_if(shared.clips.begin(), shared.clips.end(), [&](const auto& clip) {
        return clip.patternId == patternId;
    }) == 4);
    CHECK(noteById(shared, patternId, noteId).pitch == pitch + 1);
    const auto instanceBase = session->state(user).headRevision;
    const auto onlyClip = clipOnTrack(shared, trackId).id;
    const auto instanceRevision = commitEdit(*session, user, "main", instanceBase,
        Json::array({{{"op", "note.update"}, {"pattern_id", patternId}, {"note_id", noteId},
            {"scope", "clip"}, {"clip_id", onlyClip}, {"new_pattern_id", "demo.mid_saw.one_instance"},
            {"fields", {{"pitch", pitch + 2}}}}}), "a02-instance");
    REQUIRE(!instanceRevision.empty());
    const auto instance = session->snapshot(user);
    CHECK(std::count_if(instance.clips.begin(), instance.clips.end(), [&](const auto& clip) {
        return clip.patternId == patternId;
    }) == 3);
    CHECK(std::count_if(instance.clips.begin(), instance.clips.end(), [](const auto& clip) {
        return clip.patternId == "demo.mid_saw.one_instance";
    }) == 1);
    REQUIRE(session->undo(user, "main").ok);
    const auto restored = session->snapshot(user);
    CHECK(std::count_if(restored.clips.begin(), restored.clips.end(), [&](const auto& clip) {
        return clip.patternId == patternId;
    }) == 4);
    CHECK(std::none_of(restored.patterns.begin(), restored.patterns.end(), [](const auto& value) {
        return value.id == "demo.mid_saw.one_instance";
    }));
    CHECK(noteById(restored, patternId, noteId).pitch == pitch + 1);
}

TEST_CASE("A08 gestures rebase over unrelated edits; generations block same-target writes and selective merge preserves manual value") {
    ScratchRepository scratch("a08-override");
    auto project = divisi::make_demo_project();
    device(project, "demo.chord_bus.filter").parameters["cutoff"] = 8'000.0;
    auto session = divisi::Session::createNew(scratch.root, std::move(project), testOptions());
    const auto user = divisi::ClientContext::trustedStudio();
    auto agent = candidateClient();
    const auto base = session->state(user).headRevision;
    const auto branch = rpc(*session, "branch", {
        {"name", "take-b"}, {"from_revision", base}, {"private", true}, {"idempotency_key", "a08-branch"},
    }, agent, "a08-branch");
    REQUIRE(branch.contains("result"));
    const std::string candidateBranch = branch.at("result").at("branch").get<std::string>();
    const auto candidateRevision = commitEdit(*session, agent, candidateBranch, base,
        Json::array({
            {{"op", "parameter.set"}, {"target", "demo.chord_bus.filter/cutoff"}, {"value", 12'000.0}, {"unit", "Hz"}},
            {{"op", "modulation.connect"}, {"id", "agent.mod.to_upper_filter"}, {"source", "demo.chord_bus.envelope"},
             {"target", "demo.upper_saw.high_pass/cutoff"}, {"depth", -3.0}, {"unit", "octave"}},
        }), "a08-candidate");
    agent.permissions.insert(divisi::Permission::merge);
    agent.mergeTargets = {"main"};

    const auto staged = rpc(*session, "edit", {
        {"branch", "main"}, {"base_revision", base}, {"idempotency_key", "a08-staged-write"},
        {"ops", Json::array({{{"op", "parameter.set"}, {"target", "demo.chord_bus.filter/cutoff"},
            {"value", 12'000.0}, {"unit", "Hz"}}})},
    }, user, "a08-stage-write");
    REQUIRE(staged.contains("result"));
    auto [gesture, begun] = session->beginGesture(user, "main", {"demo.chord_bus.filter", "cutoff"}, 8'000.0);
    REQUIRE(begun.ok);
    const auto remoteMutation = rpc(*session, "merge", {
        {"source_branch", candidateBranch}, {"source_revision", candidateRevision},
        {"target_branch", "main"}, {"base_revision", base}, {"expected_head", base},
        {"idempotency_key", "a08-remote-mutation"},
    }, agent, "a08-remote-mutation");
    CHECK(errorCode(remoteMutation) == "HUMAN_OVERRIDE");
    CHECK(remoteMutation.at("error").at("data").at("targets").at(0).at("target") ==
          "demo.chord_bus.filter/cutoff");
    CHECK(session->state(user).headRevision == base);
    CHECK(session->state(user).dirty);
    REQUIRE(session->changeGesture(user, gesture.value, 9'200.0).ok);

    const auto deleteBranch = rpc(*session, "branch", {
        {"name", "take-delete"}, {"from_revision", base}, {"idempotency_key", "a08-delete-branch"},
    }, agent, "a08-delete-branch");
    REQUIRE(deleteBranch.contains("result"));
    const auto deleteBranchName = deleteBranch.at("result").at("branch").get<std::string>();
    const auto deleteRevision = commitEdit(*session, agent, deleteBranchName, base,
        Json::array({{{"op", "device.remove"}, {"device_id", "demo.chord_bus.filter"}}}),
        "a08-delete-target");
    const auto remoteDelete = rpc(*session, "merge", {
        {"source_branch", deleteBranchName}, {"source_revision", deleteRevision},
        {"target_branch", "main"}, {"base_revision", base}, {"expected_head", base},
        {"idempotency_key", "a08-remote-delete"},
    }, agent, "a08-remote-delete");
    CHECK(errorCode(remoteDelete) == "HUMAN_OVERRIDE");
    CHECK(session->state(user).headRevision == base);
    CHECK(session->state(user).dirty);
    REQUIRE(session->changeGesture(user, gesture.value, 9'300.0).ok);
    const auto superseded = rpc(*session, "commit", {
        {"branch", "main"}, {"transaction_id", staged.at("result").at("transaction_id")},
        {"expected_head", base}, {"idempotency_key", "a08-superseded-commit"},
    }, user, "a08-superseded-commit");
    CHECK(errorCode(superseded) == "HUMAN_OVERRIDE");
    CHECK(superseded.at("error").at("data").at("targets").at(0).at("target") ==
          "demo.chord_bus.filter/cutoff");
    const auto historyBefore = rpc(*session, "history", {{"branch", "main"}}, user);
    const auto revisionCount = historyBefore.at("result").at("revisions").size();
    REQUIRE(session->changeGesture(user, gesture.value, 9'300.0).ok);
    REQUIRE(session->changeGesture(user, gesture.value, 9'400.0).ok);
    CHECK(session->state(user).headRevision == base);
    const auto historyAfter = rpc(*session, "history", {{"branch", "main"}}, user);
    CHECK(historyAfter.at("result").at("revisions").size() == revisionCount);

    const auto projectDuringDrag = session->snapshot(user);
    const auto& midClip = clipOnTrack(projectDuringDrag, divisi::kDemoMidSawTrackId);
    const auto& midPattern = *std::find_if(projectDuringDrag.patterns.begin(), projectDuringDrag.patterns.end(), [&](const auto& p) {
        return p.id == midClip.patternId;
    });
    const std::string patternId = midPattern.id;
    const std::string noteId = midPattern.notes.front().id;
    const int oldPitch = midPattern.notes.front().pitch;
    const auto noteHead = session->state(user).headRevision;
    const auto noteCommit = commitEdit(*session, user, "main", noteHead,
        Json::array({{{"op", "note.update"}, {"pattern_id", patternId}, {"note_id", noteId},
            {"scope", "shared"}, {"fields", {{"pitch", oldPitch + 1}}}}}), "a08-unrelated-note");
    REQUIRE(!noteCommit.empty());
    REQUIRE(session->changeGesture(user, gesture.value, 9'600.0).ok);
    REQUIRE(session->endGesture(user, gesture.value, "Manual cutoff").ok);
    CHECK_FALSE(session->state(user).dirty);

    REQUIRE(session->undo(user, "main").ok);
    const auto undoGesture = session->snapshot(user);
    const auto undoFilter = std::find_if(undoGesture.devices.begin(), undoGesture.devices.end(), [](const auto& d) {
        return d.id == "demo.chord_bus.filter";
    });
    REQUIRE(undoFilter != undoGesture.devices.end());
    CHECK(undoFilter->parameters.at("cutoff") == doctest::Approx(8'000.0));
    CHECK(noteById(undoGesture, patternId, noteId).pitch == oldPitch + 1);
    REQUIRE(session->redo(user, "main").ok);

    const auto beforeNoOp = session->state(user).headRevision;
    auto [noOpGesture, noOpBegin] = session->beginGesture(user, "main", {"demo.chord_bus.filter", "cutoff"}, 9'600.0);
    REQUIRE(noOpBegin.ok);
    const auto noOp = session->endGesture(user, noOpGesture.value);
    REQUIRE(noOp.ok);
    CHECK(noOp.transactionId.empty());
    CHECK(noOp.revisionId == beforeNoOp);
    CHECK_FALSE(session->state(user).dirty);
    const auto targetHead = session->state(user).headRevision;

    const auto candidateDiff = session->diff(agent, candidateBranch, base, candidateRevision, 0, 100);
    Json selector;
    for (const auto& change : candidateDiff.at("changes")) {
        const auto& item = change.at("selector");
        if (item.value("entity", std::string{}) == "modulation" &&
            item.value("id", std::string{}) == "agent.mod.to_upper_filter") selector = item;
    }
    REQUIRE(!selector.is_null());
    const auto merge = rpc(*session, "merge", {
        {"source_branch", candidateBranch}, {"source_revision", candidateRevision},
        {"target_branch", "main"}, {"base_revision", base}, {"expected_head", targetHead},
        {"idempotency_key", "a08-selective-merge"},
        {"selections", Json::array({{{"selector", selector}, {"decision", "takeCandidate"}}})},
    }, user, "a08-merge");
    REQUIRE(merge.contains("result"));
    divisi::ClientContext mainReader;
    mainReader.clientId = "main-reader";
    mainReader.permissions = {divisi::Permission::readProject};
    mainReader.readableBranches = {"main"};
    const auto hiddenSecondParent = rpc(*session, "inspect", {
        {"branch", "main"}, {"revision", candidateRevision}, {"object", "summary"},
    }, mainReader, "a08-hidden-second-parent");
    CHECK(errorCode(hiddenSecondParent) == "PERMISSION_DENIED");
    const auto visibleHistory = rpc(*session, "history", {{"branch", "main"}}, mainReader,
                                    "a08-visible-first-parent-history");
    REQUIRE(visibleHistory.contains("result"));
    CHECK(std::none_of(visibleHistory.at("result").at("revisions").begin(),
                       visibleHistory.at("result").at("revisions").end(), [&](const auto& revision) {
        return revision.at("revision") == candidateRevision;
    }));
    const auto merged = session->snapshot(user);
    const auto filter = std::find_if(merged.devices.begin(), merged.devices.end(), [](const auto& d) {
        return d.id == "demo.chord_bus.filter";
    });
    REQUIRE(filter != merged.devices.end());
    CHECK(filter->parameters.at("cutoff") == doctest::Approx(9'600.0));
    CHECK(noteById(merged, patternId, noteId).pitch == oldPitch + 1);
    CHECK(std::any_of(merged.modulations.begin(), merged.modulations.end(), [](const auto& m) {
        return m.id == "agent.mod.to_upper_filter";
    }));
    REQUIRE(session->canUndo(user, "main"));
    REQUIRE(session->undo(user, "main").ok);
    const auto mergeUndo = session->snapshot(user);
    const auto undoMergedFilter = std::find_if(mergeUndo.devices.begin(), mergeUndo.devices.end(), [](const auto& d) {
        return d.id == "demo.chord_bus.filter";
    });
    REQUIRE(undoMergedFilter != mergeUndo.devices.end());
    CHECK(undoMergedFilter->parameters.at("cutoff") == doctest::Approx(9'600.0));
    CHECK(noteById(mergeUndo, patternId, noteId).pitch == oldPitch + 1);
    CHECK(std::none_of(mergeUndo.modulations.begin(), mergeUndo.modulations.end(), [](const auto& m) {
        return m.id == "agent.mod.to_upper_filter";
    }));
    CHECK(session->canRedo(user, "main"));
    CHECK(session->redo(user, "main").ok);
}

TEST_CASE("A08 deleting a gesture target during drag releases the lease") {
    ScratchRepository scratch("a08-target-delete");
    auto session = divisi::Session::createDemo(scratch.root, testOptions());
    const auto user = divisi::ClientContext::trustedStudio();
    const auto base = session->state(user).headRevision;
    auto [gesture, begun] = session->beginGesture(user, "main", {"demo.chord_bus.filter", "cutoff"}, 12'000.0);
    REQUIRE(begun.ok);
    REQUIRE(session->changeGesture(user, gesture.value, 9'600.0).ok);
    REQUIRE(!commitEdit(*session, user, "main", base,
        Json::array({{{"op", "device.remove"}, {"device_id", "demo.chord_bus.filter"}}}), "a08-remove-target").empty());
    CHECK(session->changeGesture(user, gesture.value, 9'000.0).code == "NOT_FOUND");
    CHECK_FALSE(session->state(user).dirty);
    CHECK(session->cancelGesture(user, gesture.value).code == "NOT_FOUND");
}

TEST_CASE("A09 invalid batches are atomic and request retries are idempotent") {
    ScratchRepository scratch("a09-transaction");
    auto session = divisi::Session::createDemo(scratch.root, testOptions());
    const auto user = divisi::ClientContext::trustedStudio();
    const auto base = session->state(user).headRevision;
    const auto before = rpc(*session, "history", {{"branch", "main"}}, user);
    REQUIRE(before.contains("result"));
    const auto initialCount = before.at("result").at("revisions").size();

    const auto badRange = rpc(*session, "edit", {
        {"branch", "main"}, {"base_revision", base}, {"idempotency_key", "a09-bad-range"},
        {"ops", Json::array({
            {{"op", "parameter.set"}, {"target", "demo.chord_bus.filter/cutoff"}, {"value", 9'000.0}, {"unit", "Hz"}},
            {{"op", "parameter.set"}, {"target", "demo.chord_bus.filter/cutoff"}, {"value", 99'000.0}, {"unit", "Hz"}},
        })},
    }, user, "a09-bad-range");
    CHECK(errorCode(badRange) == "INVALID_EDIT");
    CHECK(session->state(user).headRevision == base);
    const auto badCycle = rpc(*session, "edit", {
        {"branch", "main"}, {"base_revision", base}, {"idempotency_key", "a09-bad-cycle"},
        {"ops", Json::array({
            {{"op", "parameter.set"}, {"target", "demo.chord_bus.filter/cutoff"}, {"value", 9'100.0}, {"unit", "Hz"}},
            {{"op", "routing.output.set"}, {"track_id", "demo.chord_bus"}, {"output_id", "demo.reverb_return"}},
            {{"op", "routing.output.set"}, {"track_id", "demo.reverb_return"}, {"output_id", "demo.chord_bus"}},
        })},
    }, user, "a09-bad-cycle");
    CHECK(errorCode(badCycle) == "INVALID_EDIT");
    CHECK(session->state(user).headRevision == base);

    const Json editParams = {
        {"branch", "main"}, {"base_revision", base}, {"idempotency_key", "a09-valid-edit"},
        {"label", "One idempotent edit"},
        {"ops", Json::array({{{"op", "parameter.set"}, {"target", "demo.chord_bus.filter/cutoff"},
            {"value", 9'200.0}, {"unit", "Hz"}}})},
    };
    const auto edit1 = rpc(*session, "edit", editParams, user, "a09-edit-1");
    const auto edit2 = rpc(*session, "edit", editParams, user, "a09-edit-2");
    REQUIRE(edit1.contains("result"));
    REQUIRE(edit2.contains("result"));
    CHECK(edit1.at("result").at("transaction_id") == edit2.at("result").at("transaction_id"));
    const auto tx = edit1.at("result").at("transaction_id").get<std::string>();
    const Json commitParams = {{"branch", "main"}, {"transaction_id", tx}, {"expected_head", base},
                              {"idempotency_key", "a09-valid-commit"}};
    const auto commit1 = rpc(*session, "commit", commitParams, user, "a09-commit-1");
    const auto commit2 = rpc(*session, "commit", commitParams, user, "a09-commit-2");
    REQUIRE(commit1.contains("result"));
    REQUIRE(commit2.contains("result"));
    CHECK(commit1.at("result").at("revision") == commit2.at("result").at("revision"));
    const auto after = rpc(*session, "history", {{"branch", "main"}}, user);
    CHECK(after.at("result").at("revisions").size() == initialCount + 1);
}

TEST_CASE("Session permissions scope branches and explicit revision reads") {
    ScratchRepository scratch("permission-scope");
    auto session = divisi::Session::createDemo(scratch.root, testOptions());
    const auto trusted = divisi::ClientContext::trustedStudio();
    auto agent = candidateClient("agent-scope");
    const auto base = session->state(trusted).headRevision;
    const auto deniedMain = rpc(*session, "edit", {
        {"branch", "main"}, {"base_revision", base}, {"idempotency_key", "scope-main-edit"},
        {"ops", Json::array({{{"op", "parameter.set"}, {"target", "demo.chord_bus.filter/cutoff"},
            {"value", 8'000.0}, {"unit", "Hz"}}})},
    }, agent, "scope-main-write");
    CHECK(errorCode(deniedMain) == "PERMISSION_DENIED");

    divisi::ClientContext reader;
    reader.clientId = "reader";
    reader.permissions = {divisi::Permission::readProject};
    reader.readableBranches = {"main"};
    const auto deniedBranch = rpc(*session, "branch", {
        {"name", "readonly-branch"}, {"from_revision", base}, {"idempotency_key", "scope-deny-create"},
    }, reader, "scope-denied-create");
    CHECK(errorCode(deniedBranch) == "PERMISSION_DENIED");

    const auto created = rpc(*session, "branch", {
        {"name", "private-agent"}, {"from_revision", base}, {"idempotency_key", "scope-private"},
    }, agent, "scope-create");
    REQUIRE(created.contains("result"));
    const std::string privateBranch = created.at("result").at("branch").get<std::string>();
    const auto privateRevision = commitEdit(*session, agent, privateBranch, base,
        Json::array({{{"op", "parameter.set"}, {"target", "demo.chord_bus.filter/cutoff"},
            {"value", 7'500.0}, {"unit", "Hz"}}}), "scope-private-edit");
    REQUIRE(!privateRevision.empty());
    const auto hiddenBranch = rpc(*session, "inspect", {
        {"branch", privateBranch}, {"revision", privateRevision}, {"object", "summary"},
    }, reader, "scope-hidden-branch");
    CHECK(errorCode(hiddenBranch) == "PERMISSION_DENIED");
    const auto hiddenRevision = rpc(*session, "inspect", {
        {"branch", "main"}, {"revision", privateRevision}, {"object", "summary"},
    }, reader, "scope-hidden-revision");
    CHECK(errorCode(hiddenRevision) == "PERMISSION_DENIED");
    CHECK(rpc(*session, "inspect", {{"object", "summary"}}, reader, "scope-no-implicit-branch").contains("error"));
    const auto branches = rpc(*session, "branches", Json::object(), reader, "scope-branches");
    REQUIRE(branches.contains("result"));
    CHECK(std::none_of(branches.at("result").at("branches").begin(), branches.at("result").at("branches").end(),
        [&](const auto& branch) { return branch.at("name") == privateBranch; }));
    CHECK_FALSE(session->canUndo(reader, privateBranch));
}

TEST_CASE("Session reopens durable repository and exposes project asset roots") {
    ScratchRepository scratch("session-reopen");
    auto session = divisi::Session::createDemo(scratch.root, testOptions());
    const auto user = divisi::ClientContext::trustedStudio();
    CHECK(session->projectRoot() == scratch.root);
    CHECK(session->assetRoot() == scratch.root / "assets");
    const auto initial = session->state(user).headRevision;
    const auto revisionA = commitEdit(*session, user, "main", initial,
        Json::array({{{"op", "parameter.set"}, {"target", "demo.chord_bus.filter/cutoff"},
            {"value", 9'400.0}, {"unit", "Hz"}}}), "session-edit-a");
    const auto revisionB = commitEdit(*session, user, "main", revisionA,
        Json::array({{{"op", "parameter.set"}, {"target", "demo.chord_bus.filter/cutoff"},
            {"value", 9'200.0}, {"unit", "Hz"}}}), "session-edit-b");
    REQUIRE(session->undo(user, "main").ok); // undo B before reopening
    const auto undoBHead = session->state(user).headRevision;
    CHECK(session->snapshot(user).revisionId == undoBHead);
    session.reset();

    auto reopened = divisi::Session::open(scratch.root, testOptions());
    CHECK(reopened->state(user).headRevision == undoBHead);
    CHECK(reopened->assetRoot() == scratch.root / "assets");
    CHECK(reopened->canUndo(user, "main"));
    CHECK(reopened->canRedo(user, "main"));
    REQUIRE(reopened->redo(user, "main").ok);
    auto snapshot = reopened->snapshot(user);
    auto filter = std::find_if(snapshot.devices.begin(), snapshot.devices.end(), [](const auto& d) {
        return d.id == "demo.chord_bus.filter";
    });
    REQUIRE(filter != snapshot.devices.end());
    CHECK(filter->parameters.at("cutoff") == doctest::Approx(9'200.0));
    REQUIRE(reopened->undo(user, "main").ok);
    snapshot = reopened->snapshot(user);
    filter = std::find_if(snapshot.devices.begin(), snapshot.devices.end(), [](const auto& d) {
        return d.id == "demo.chord_bus.filter";
    });
    REQUIRE(filter != snapshot.devices.end());
    CHECK(filter->parameters.at("cutoff") == doctest::Approx(9'400.0));
    REQUIRE(reopened->undo(user, "main").ok);
    snapshot = reopened->snapshot(user);
    filter = std::find_if(snapshot.devices.begin(), snapshot.devices.end(), [](const auto& d) {
        return d.id == "demo.chord_bus.filter";
    });
    REQUIRE(filter != snapshot.devices.end());
    CHECK(filter->parameters.at("cutoff") == doctest::Approx(12'000.0));
}
TEST_CASE("inactive candidate commits never publish to Live; explicit branch selection does") {
    ScratchRepository scratch("live-branch-isolation");
    RecordingLiveSink live;
    auto options = testOptions();
    options.live = &live;
    auto session = divisi::Session::createDemo(scratch.root, options);
    const auto user = divisi::ClientContext::trustedStudio();
    const auto agent = candidateClient("live-agent");
    const auto mainRevision = session->state(user).headRevision;
    REQUIRE(live.publications.size() == 1);
    CHECK(live.publications.back().first == "main");

    const auto created = rpc(*session, "branch", {
        {"name", "private-listen"}, {"from_revision", mainRevision},
        {"idempotency_key", "live-branch"},
    }, agent, "live-branch");
    REQUIRE(created.contains("result"));
    const auto branch = created.at("result").at("branch").get<std::string>();
    const auto candidateRevision = commitEdit(*session, agent, branch, mainRevision,
        Json::array({{{"op", "parameter.set"}, {"target", "demo.chord_bus.filter/cutoff"},
            {"value", 10'500.0}, {"unit", "Hz"}}}), "live-candidate-edit");
    REQUIRE(!candidateRevision.empty());
    CHECK(live.publications.size() == 1);
    CHECK(session->state(user).activeBranch == "main");
    CHECK(session->state(user).headRevision == mainRevision);
    REQUIRE(session->undo(agent, branch).ok);
    CHECK(live.publications.size() == 1);
    CHECK(session->state(user).headRevision == mainRevision);

    const auto selected = session->selectBranch(branch, user);
    REQUIRE(selected.ok);
    REQUIRE(live.publications.size() == 2);
    CHECK(live.publications.back().first == branch);
    CHECK(live.publications.back().second == selected.revisionId);
    REQUIRE(session->redo(agent, branch).ok);
    REQUIRE(live.publications.size() == 3);
    CHECK(live.publications.back().first == branch);
    const auto selectedMain = session->selectBranch("main", user);
    REQUIRE(selectedMain.ok);
    REQUIRE(live.publications.size() == 4);
    CHECK(live.publications.back().first == "main");
    CHECK(live.publications.back().second == mainRevision);
}

TEST_CASE("empty new project gets a fresh Master and replaces the prior Live snapshot") {
    ScratchRepository demoScratch("empty-project-demo");
    ScratchRepository emptyScratch("empty-project-new");
    RecordingLiveSink live;
    divisi::SessionOptions options;
    options.live = &live;
    const auto user = divisi::ClientContext::trustedStudio();
    auto demo = divisi::Session::createDemo(demoScratch.root, options);
    const auto oldProjectId = demo->state(user).projectId;
    REQUIRE(live.publications.size() == 1);
    demo.reset();

    auto session = divisi::Session::createNew(emptyScratch.root, divisi::Project{}, options);
    const auto initial = session->snapshot(user);
    REQUIRE(live.publications.size() == 2);
    CHECK(live.projectIds.back() == initial.id);
    CHECK(live.projectIds.back() != oldProjectId);
    CHECK(live.trackCounts.back() == 1);
    CHECK_FALSE(live.masterTrackIds.back().empty());
    CHECK(initial.name == "Untitled");
    REQUIRE(initial.tracks.size() == 1);
    CHECK(initial.tracks.front().kind == divisi::TrackKind::master);
    CHECK(initial.tracks.front().id == live.masterTrackIds.back());
    std::string compileError;
    auto engine = divisi::Engine::compile(initial, {}, {}, &compileError);
    REQUIRE(engine != nullptr);

    const auto base = session->state(user).headRevision;
    const auto renamed = rpc(*session, "edit", {
        {"branch", "main"}, {"base_revision", base}, {"idempotency_key", "new-master-rename"},
        {"ops", Json::array({{{"op", "track.rename"}, {"track_id", initial.tracks.front().id},
            {"name", "Main Output"}}})},
    }, user, "new-master-rename");
    REQUIRE(renamed.contains("result"));
    const auto tx = renamed.at("result").at("transaction_id").get<std::string>();
    const auto commit = rpc(*session, "commit", {
        {"branch", "main"}, {"transaction_id", tx}, {"expected_head", base},
        {"idempotency_key", "new-master-rename-commit"},
    }, user, "new-master-rename-commit");
    REQUIRE(commit.contains("result"));
    const auto after = session->snapshot(user);
    REQUIRE(after.tracks.size() == 1);
    CHECK(after.tracks.front().name == "Main Output");
    CHECK(live.publications.size() == 3);
    CHECK(live.projectIds.back() == initial.id);
}
TEST_CASE("observation job controls require the job owner, not a repeated branch") {
    ScratchRepository scratch("observation-controls");
    auto provider = std::make_shared<ScopedObservationProvider>();
    auto options = testOptions();
    options.observations = provider;
    auto session = divisi::Session::createDemo(scratch.root, options);
    divisi::ClientContext owner;
    owner.clientId = "observer-owner";
    owner.permissions = {divisi::Permission::readProject, divisi::Permission::observe};
    owner.readableBranches = {"main"};
    const auto submitted = rpc(*session, "listen", {{"branch", "main"}}, owner, "observation-submit");
    REQUIRE(submitted.contains("result"));
    const auto jobId = submitted.at("result").at("observation_id").get<std::string>();

    const auto status = rpc(*session, "observation.status", {{"observation_id", jobId}},
                            owner, "observation-status");
    REQUIRE(status.contains("result"));
    CHECK(status.at("result").at("state") == "completed");
    const auto artifact = rpc(*session, "observation.get", {{"observation_id", jobId}},
                              owner, "observation-get");
    REQUIRE(artifact.contains("result"));
    CHECK(artifact.at("result").at("result") == "owned");
    const auto cancelled = rpc(*session, "observation.cancel", {{"observation_id", jobId}},
                               owner, "observation-cancel");
    REQUIRE(cancelled.contains("result"));
    CHECK(cancelled.at("result").at("cancelled"));

    divisi::ClientContext other;
    other.clientId = "other-observer";
    other.permissions = {divisi::Permission::observe};
    const auto foreign = rpc(*session, "observation.status", {{"observation_id", jobId}},
                             other, "observation-foreign");
    REQUIRE(foreign.contains("result"));
    CHECK(foreign.at("result").at("code") == "NOT_FOUND");
}

TEST_CASE("P2 audio clip import preserves source frames, clones history/assets, and undoes once") {
    ScratchRepository scratch("p2-audio-clip");
    const auto sourceParent = scratch.root.parent_path();
    auto source = writeTestWav(sourceParent, scratch.root.filename().string() + "-source",
                               44'100, 44'100);
    const auto clonePath = sourceParent / (scratch.root.filename().string() + "-save-as.divisi");
    ScratchPath clone(clonePath, true);
    const auto wrongClonePath = sourceParent / (scratch.root.filename().string() + "-wrong-save-as");
    ScratchPath wrongClone(wrongClonePath, true);
    std::filesystem::remove_all(wrongClonePath);
    std::filesystem::remove_all(clonePath);

    auto session = divisi::Session::createNew(scratch.root, divisi::Project{}, testOptions());
    const auto user = divisi::ClientContext::trustedStudio();
    const auto initial = session->state(user).headRevision;
    divisi::AudioClipImportRequest request;
    request.sourcePath = source.path;
    request.branch = "main";
    request.expectedHead = initial;
    request.start = divisi::MusicalTime{1, 1};
    request.sourceStartFrame = 4'410;
    request.sourceEndFrame = 22'050;
    const auto imported = session->importAudioClip(user, request);
    REQUIRE(imported.ok);
    CHECK(imported.trackId.size() > 0);
    CHECK(imported.clipId.size() > 0);
    CHECK(imported.assetId.size() > 0);
    CHECK(imported.contentHash.size() == 64);

    const auto project = session->snapshot(user);
    REQUIRE(project.assets.size() == 1);
    REQUIRE(project.clips.size() == 1);
    const auto& asset = project.assets.front();
    CHECK(asset.id == imported.assetId);
    CHECK(asset.contentHash == imported.contentHash);
    CHECK(asset.uri == "assets/" + imported.contentHash);
    CHECK(asset.mediaType == "audio/wav");
    CHECK(asset.sampleRate == 44'100);
    CHECK(asset.channels == 2);
    CHECK(asset.frames == 44'100);
    const auto& clip = project.clips.front();
    CHECK(clip.id == imported.clipId);
    CHECK(clip.trackId == imported.trackId);
    CHECK(clip.assetId == imported.assetId);
    CHECK(clip.timebase == divisi::ClipTimebase::absolute);
    CHECK(clip.sourceStartFrame == 4'410);
    CHECK(clip.sourceEndFrame == 22'050);
    CHECK(clip.absoluteFrameAnchor == 24'000);
    CHECK(clip.absoluteDurationFrames == 19'200); // 0.4 s at the 48 kHz project rate
    const auto importedTrack = std::find_if(project.tracks.begin(), project.tracks.end(), [&](const auto& track) {
        return track.id == imported.trackId;
    });
    REQUIRE(importedTrack != project.tracks.end());
    CHECK(importedTrack->kind == divisi::TrackKind::audio);

    const auto statuses = session->assetStatuses(user, "main");
    REQUIRE(statuses.size() == 1);
    CHECK(statuses.front().status == "available");
    CHECK(statuses.front().sampleRate == 44'100);
    CHECK(statuses.front().mediaType == "audio/wav");
    CHECK(statuses.front().frames == 44'100);
    divisi::DecodeOptions decodeOptions;
    decodeOptions.sourceStartFrame = 4'410;
    decodeOptions.sourceEndFrame = 22'050;
    decodeOptions.targetSampleRate = 48'000;
    const auto resampled = divisi::decode_audio_file(
        session->assetRoot() / imported.contentHash, decodeOptions);
    REQUIRE(resampled);
    CHECK(resampled->sourceSampleRate == 44'100);
    CHECK(resampled->sampleRate == 48'000);
    CHECK(resampled->sourceFrames == 44'100);
    CHECK(resampled->sourceStartFrame == 4'410);
    CHECK(resampled->sourceEndFrame == 22'050);
    CHECK(resampled->samples.size() == 19'200);

    const auto untrusted = candidateClient("untrusted-importer");
    CHECK(session->importAudioClip(untrusted, request).code == "PERMISSION_DENIED");
    CHECK(rpc(*session, "asset.import", {{"source_path", source.path.string()}},
              user, "asset-path-rpc-is-not-exposed").contains("error"));

    const auto wrongSave = session->saveAs(wrongClonePath, user, true);
    INFO("wrong-suffix Save As code: " << wrongSave.code << ", message: " << wrongSave.message);
    CHECK_FALSE(wrongSave.ok);
    CHECK(wrongSave.code == "SAVE_AS_FAILED");
    CHECK_FALSE(std::filesystem::exists(wrongClonePath));
    CHECK(session->projectRoot().lexically_normal() == scratch.root.lexically_normal());
    CHECK(session->saveAs(clonePath, user).code == "CONFIRMATION_REQUIRED");
    CHECK(session->projectRoot().lexically_normal() == scratch.root.lexically_normal());
    const auto saved = session->saveAs(clonePath, user, true);
    INFO("confirmed Save As code: " << saved.code << ", message: " << saved.message);
    REQUIRE(saved.ok);
    CHECK(session->projectRoot().lexically_normal() == clonePath.lexically_normal());
    session.reset();

    auto reopened = divisi::Session::open(clonePath, testOptions());
    CHECK(reopened->state(user).projectId == project.id);
    CHECK(reopened->assetRoot() == clonePath / "assets");
    CHECK(reopened->snapshot(user).clips.size() == 1);
    REQUIRE(reopened->assetStatuses(user).size() == 1);
    CHECK(reopened->assetStatuses(user).front().status == "available");
    REQUIRE(reopened->canUndo(user, "main"));
    REQUIRE(reopened->undo(user, "main").ok);
    const auto undone = reopened->snapshot(user);
    CHECK(undone.clips.empty());
    CHECK(undone.assets.empty());
    CHECK(undone.tracks.size() == 1); // the Master is retained; imported audio track is one undo
}

TEST_CASE("P2 asset status survives reopen; missing same-hash relink and confirmed replacement are safe") {
    ScratchRepository scratch("p2-asset-repair");
    const auto sourceParent = scratch.root.parent_path();
    auto source = writeTestWav(sourceParent, scratch.root.filename().string() + "-original",
                               44'100, 44'100, 1);
    auto replacement = writeTestWav(sourceParent, scratch.root.filename().string() + "-replacement",
                                    44'100, 44'100, 2);
    auto session = divisi::Session::createNew(scratch.root, divisi::Project{}, testOptions());
    const auto user = divisi::ClientContext::trustedStudio();
    divisi::AudioClipImportRequest import;
    import.sourcePath = source.path;
    import.branch = "main";
    import.expectedHead = session->state(user).headRevision;
    import.sourceStartFrame = 100;
    import.sourceEndFrame = 12'000;
    const auto first = session->importAudioClip(user, import);
    REQUIRE(first.ok);
    const auto assetPath = session->assetRoot() / first.contentHash;
    const auto importedHead = first.revisionId;
    REQUIRE(std::filesystem::exists(assetPath));

    std::filesystem::remove(assetPath);
    session.reset();
    auto reopened = divisi::Session::open(scratch.root, testOptions());
    auto statuses = reopened->assetStatuses(user, "main");
    REQUIRE(statuses.size() == 1);
    CHECK(statuses.front().status == "missing");

    divisi::AssetRelinkRequest relink;
    relink.assetId = first.assetId;
    relink.sourcePath = source.path;
    relink.expectedSha256 = first.contentHash;
    relink.branch = "main";
    relink.expectedHead = importedHead;
    const auto restored = reopened->relinkAssetSource(user, relink);
    REQUIRE(restored.ok);
    CHECK(restored.revisionId == importedHead); // restoring identical bytes does not create a fake edit
    CHECK(reopened->assetStatuses(user, "main").front().status == "available");

    reopened.reset();
    mutateSameSize(assetPath);
    reopened = divisi::Session::open(scratch.root, testOptions());
    statuses = reopened->assetStatuses(user, "main");
    REQUIRE(statuses.size() == 1);
    CHECK(statuses.front().status == "mismatch");
    CHECK(statuses.front().frames == 44'100);
    relink.expectedHead = reopened->state(user).headRevision;
    const auto unsafeRelink = reopened->relinkAssetSource(user, relink);
    CHECK_FALSE(unsafeRelink.ok); // immutable corrupt hash objects are never overwritten
    CHECK(reopened->assetStatuses(user, "main").front().status == "mismatch");

    divisi::AssetReplacementRequest replace;
    replace.assetId = first.assetId;
    replace.sourcePath = replacement.path;
    replace.branch = "main";
    replace.expectedHead = reopened->state(user).headRevision;
    CHECK(reopened->replaceAsset(user, replace).code == "CONFIRMATION_REQUIRED");
    CHECK(reopened->state(user).headRevision == replace.expectedHead);
    replace.confirmed = true;
    const auto replaced = reopened->replaceAsset(user, replace);
    REQUIRE(replaced.ok);
    CHECK(replaced.assetId == first.assetId);
    CHECK(replaced.contentHash != first.contentHash);
    statuses = reopened->assetStatuses(user, "main");
    REQUIRE(statuses.size() == 1);
    CHECK(statuses.front().status == "available");
    CHECK(statuses.front().sampleRate == 44'100);
    CHECK(statuses.front().frames == 44'100);
    const auto current = reopened->snapshot(user);
    REQUIRE(current.clips.size() == 1);
    CHECK(current.clips.front().sourceStartFrame == 100);
    CHECK(current.clips.front().sourceEndFrame == 12'000);
    CHECK(current.clips.front().assetId == first.assetId);
}

TEST_CASE("P2 arbitrary sampler import binds a named pad and original source-frame trim in one undo") {
    ScratchRepository scratch("p2-sampler-import");
    auto source = writeTestWav(scratch.root.parent_path(),
        scratch.root.filename().string() + "-kick-source", 8'000, 44'100, 3);
    auto session = divisi::Session::createNew(scratch.root, divisi::Project{}, testOptions());
    const auto user = divisi::ClientContext::trustedStudio();
    divisi::SamplerPadImportRequest request;
    request.sourcePath = source.path;
    request.branch = "main";
    request.expectedHead = session->state(user).headRevision;
    request.deviceKind = "sampler";
    request.key = 36;
    request.rootKey = 36;
    request.sourceStartFrame = 100;
    request.sourceEndFrame = 4'000;
    request.gain = 0.5;
    request.chokeGroup = "closed-hat";
    const auto imported = session->importSamplerPad(user, request);
    REQUIRE(imported.ok);
    CHECK(imported.padIds.size() == 1);
    CHECK(imported.trackId.size() > 0);
    CHECK(imported.deviceId.size() > 0);
    const auto project = session->snapshot(user);
    CHECK(project.clips.empty()); // sample binding does not add an audible timeline clip
    REQUIRE(project.assets.size() == 1);
    CHECK(project.assets.front().sampleRate == 44'100);
    CHECK(project.assets.front().frames == 8'000);
    const auto device = std::find_if(project.devices.begin(), project.devices.end(), [&](const auto& item) {
        return item.id == imported.deviceId;
    });
    REQUIRE(device != project.devices.end());
    CHECK(device->kind == "sampler");
    REQUIRE(device->pads.size() == 1);
    CHECK(device->pads.front().id == imported.padIds.front());
    CHECK(device->pads.front().assetId == imported.assetId);
    CHECK(device->pads.front().startFrame == 100);
    CHECK(device->pads.front().endFrame == 4'000);
    CHECK(device->pads.front().key == 36);
    CHECK(device->pads.front().extensions.rawValues.contains("name"));
    CHECK(std::find(device->assetIds.begin(), device->assetIds.end(), imported.assetId) != device->assetIds.end());
    REQUIRE(session->assetStatuses(user).size() == 1);
    CHECK(session->assetStatuses(user).front().status == "available");
    REQUIRE(session->undo(user, "main").ok);
    const auto undone = session->snapshot(user);
    CHECK(undone.assets.empty());
    CHECK(undone.devices.empty());
    CHECK(undone.tracks.size() == 1);
}

TEST_CASE("P2 wavetable import uses stable synth asset order without adding a clip") {
    ScratchRepository scratch("p2-wavetable-import");
    auto source = writeTestWav(scratch.root.parent_path(),
        scratch.root.filename().string() + "-cycle", 2'048, 44'100, 4);
    auto session = divisi::Session::createDemo(scratch.root, testOptions());
    const auto user = divisi::ClientContext::trustedStudio();
    const auto before = session->snapshot(user);
    const auto synth = std::find_if(before.devices.begin(), before.devices.end(), [](const auto& device) {
        return device.kind == "synth";
    });
    REQUIRE(synth != before.devices.end());
    const auto clipsBefore = before.clips.size();
    divisi::WavetableImportRequest request;
    request.sourcePath = source.path;
    request.branch = "main";
    request.expectedHead = before.revisionId;
    request.deviceId = synth->id;
    request.assetIndex = synth->assetIds.size();
    const auto imported = session->importWavetableAsset(user, request);
    REQUIRE(imported.ok);
    REQUIRE(imported.assetIndex);
    CHECK(*imported.assetIndex == synth->assetIds.size());
    const auto after = session->snapshot(user);
    CHECK(after.clips.size() == clipsBefore);
    const auto updatedSynth = std::find_if(after.devices.begin(), after.devices.end(), [&](const auto& device) {
        return device.id == synth->id;
    });
    REQUIRE(updatedSynth != after.devices.end());
    CHECK(updatedSynth->assetIds.at(*imported.assetIndex) == imported.assetId);
    const auto asset = std::find_if(after.assets.begin(), after.assets.end(), [&](const auto& item) {
        return item.id == imported.assetId;
    });
    REQUIRE(asset != after.assets.end());
    CHECK(asset->sampleRate == 44'100);
    CHECK(asset->channels == 2);
    CHECK(asset->frames == 2'048);
    const auto wavetableStatuses = session->assetStatuses(user);
    REQUIRE(wavetableStatuses.size() == before.assets.size() + 1);
    CHECK(wavetableStatuses.back().status == "available");
    REQUIRE(session->undo(user, "main").ok);
    const auto undone = session->snapshot(user);
    CHECK(undone.assets.size() == before.assets.size());
    const auto undoneSynth = std::find_if(undone.devices.begin(), undone.devices.end(), [&](const auto& device) {
        return device.id == synth->id;
    });
    REQUIRE(undoneSynth != undone.devices.end());
    CHECK(undoneSynth->assetIds == synth->assetIds);
}

TEST_CASE("P2 reference import creates a non-audible reference track unless explicitly included") {
    ScratchRepository scratch("p2-reference-import");
    auto source = writeTestWav(scratch.root.parent_path(),
        scratch.root.filename().string() + "-reference", 2'048, 48'000, 5);
    auto session = divisi::Session::createNew(scratch.root, divisi::Project{}, testOptions());
    const auto user = divisi::ClientContext::trustedStudio();
    divisi::AudioClipImportRequest request;
    request.sourcePath = source.path;
    request.branch = "main";
    request.expectedHead = session->state(user).headRevision;
    request.sourceEndFrame = 2'048;
    request.referenceTrack = true;
    const auto imported = session->importAudioClip(user, request);
    REQUIRE(imported.ok);
    const auto project = session->snapshot(user);
    const auto track = std::find_if(project.tracks.begin(), project.tracks.end(), [&](const auto& item) {
        return item.id == imported.trackId;
    });
    REQUIRE(track != project.tracks.end());
    CHECK(track->kind == divisi::TrackKind::reference);
    REQUIRE(project.clips.size() == 1);

    const auto decoded = divisi::load_project_assets(project, session->projectRoot());
    REQUIRE(decoded);
    const auto views = divisi::make_audio_asset_views(*decoded);
    divisi::EngineCompileOptions options;
    options.assets = views;
    std::string error;
    auto excluded = divisi::Engine::compile(project, {}, options, &error);
    REQUIRE_MESSAGE(excluded, error);
    std::vector<float> left(512), right(512);
    REQUIRE(excluded->render(left.data(), right.data(), 512));
    CHECK(std::all_of(left.begin(), left.end(), [](float sample) { return sample == 0.0F; }));

    options.includeReferenceTracks = true;
    auto included = divisi::Engine::compile(project, {}, options, &error);
    REQUIRE_MESSAGE(included, error);
    REQUIRE(included->render(left.data(), right.data(), 512));
    CHECK(std::any_of(left.begin(), left.end(), [](float sample) { return sample != 0.0F; }));
}

TEST_CASE("Session gestures resolve new catalog defaults on sparse legacy synths without bulk materialization") {
    ScratchRepository scratch("session-sparse-synth-parameter");
    auto session = divisi::Session::createDemo(scratch.root, testOptions());
    const auto user = divisi::ClientContext::trustedStudio();
    const auto initial = session->snapshot(user);
    const auto synth = std::find_if(initial.devices.begin(), initial.devices.end(), [](const auto& device) {
        return device.kind == "synth";
    });
    REQUIRE(synth != initial.devices.end());
    CHECK_FALSE(synth->parameters.contains("macro1"));

    const auto catalog = divisi::deviceCatalog();
    const auto synthSpec = std::find_if(catalog.begin(), catalog.end(), [](const Json& item) {
        return item.value("kind", std::string{}) == "synth";
    });
    REQUIRE(synthSpec != catalog.end());
    const auto parameters = synthSpec->value("parameters", Json::array());
    const auto macro = std::find_if(parameters.begin(), parameters.end(), [](const Json& item) {
        return item.value("key", std::string{}) == "macro1";
    });
    REQUIRE(macro != parameters.end());
    const double defaultValue = macro->at("default").get<double>();
    const double changedValue = macro->at("max").get<double>() != defaultValue
        ? macro->at("max").get<double>() : macro->at("min").get<double>();

    auto [gesture, begun] = session->beginGesture(user, "main",
        {synth->id, "macro1"}, defaultValue);
    REQUIRE(begun.ok);
    const auto preview = session->snapshot(user);
    const auto previewSynth = std::find_if(preview.devices.begin(), preview.devices.end(), [&](const auto& device) {
        return device.id == synth->id;
    });
    REQUIRE(previewSynth != preview.devices.end());
    CHECK_FALSE(previewSynth->parameters.contains("macro1")); // no bulk materialization on begin/preview
    REQUIRE(session->changeGesture(user, gesture.value, changedValue).ok);
    REQUIRE(session->endGesture(user, gesture.value).ok);
    auto edited = session->snapshot(user);
    const auto editedSynth = std::find_if(edited.devices.begin(), edited.devices.end(), [&](const auto& device) {
        return device.id == synth->id;
    });
    REQUIRE(editedSynth != edited.devices.end());
    REQUIRE(editedSynth->parameters.contains("macro1"));
    CHECK(editedSynth->parameters.at("macro1") == doctest::Approx(changedValue));
    REQUIRE(session->undo(user, "main").ok);
    const auto undone = session->snapshot(user);
    const auto undoneSynth = std::find_if(undone.devices.begin(), undone.devices.end(), [&](const auto& device) {
        return device.id == synth->id;
    });
    REQUIRE(undoneSynth != undone.devices.end());
    CHECK_FALSE(undoneSynth->parameters.contains("macro1"));
}

TEST_CASE("P2 built-in Drop Kit imports generated WAV assets and stable named pads in one undo") {
    ScratchRepository scratch("p2-built-in-kit");
    auto session = divisi::Session::createNew(scratch.root, divisi::Project{}, testOptions());
    const auto user = divisi::ClientContext::trustedStudio();
    divisi::BuiltInKitRequest request;
    request.branch = "main";
    request.expectedHead = session->state(user).headRevision;
    const auto instantiated = session->instantiateBuiltInKit(user, request);
    REQUIRE(instantiated.ok);
    CHECK(instantiated.deviceId.size() > 0);
    CHECK(instantiated.trackId.size() > 0);
    CHECK(instantiated.assetIds.size() == divisi::kBuiltInDrumSoundCount);
    CHECK(instantiated.padIds.size() == divisi::kBuiltInDrumSoundCount);
    const auto project = session->snapshot(user);
    CHECK(project.clips.empty());
    CHECK(project.assets.size() == divisi::kBuiltInDrumSoundCount);
    CHECK(project.devices.size() == 1);
    CHECK(project.tracks.size() == 2);
    const auto rack = std::find_if(project.devices.begin(), project.devices.end(), [&](const auto& device) {
        return device.id == instantiated.deviceId;
    });
    REQUIRE(rack != project.devices.end());
    CHECK(rack->kind == "drums");
    REQUIRE(rack->pads.size() == divisi::kBuiltInDrumSoundCount);
    for (const auto& pad : rack->pads) {
        CHECK(std::find(instantiated.padIds.begin(), instantiated.padIds.end(), pad.id) !=
              instantiated.padIds.end());
        CHECK(pad.endFrame > pad.startFrame);
        CHECK(pad.extensions.rawValues.contains("name"));
    }
    const auto statuses = session->assetStatuses(user);
    REQUIRE(statuses.size() == divisi::kBuiltInDrumSoundCount);
    CHECK(std::all_of(statuses.begin(), statuses.end(), [](const auto& status) {
        return status.status == "available" && status.sampleRate == 48'000 && status.channels == 2;
    }));
    const auto untrusted = candidateClient("untrusted-kit-instantiator");
    request.expectedHead = session->state(user).headRevision;
    CHECK(session->instantiateBuiltInKit(untrusted, request).code == "PERMISSION_DENIED");
    REQUIRE(session->undo(user, "main").ok);
    const auto undone = session->snapshot(user);
    CHECK(undone.assets.empty());
    CHECK(undone.devices.empty());
    CHECK(undone.tracks.size() == 1);
}

TEST_CASE("Session resolves missing legacy synth B controls from explicit A values for every gesture phase") {
    ScratchRepository scratch("session-legacy-synth-child-gesture");
    auto project = divisi::make_demo_project(divisi::DemoVariant::dry);
    const auto synth = std::find_if(project.devices.begin(), project.devices.end(), [](const auto& device) {
        return device.kind == "synth";
    });
    REQUIRE(synth != project.devices.end());
    const std::string synthId = synth->id;
    synth->parameters["unison"] = 1.0;
    synth->parameters.erase("osc2_unison");
    auto session = divisi::Session::createNew(scratch.root, std::move(project), testOptions());
    const auto user = divisi::ClientContext::trustedStudio();
    const auto base = session->state(user).headRevision;
    const divisi::ParameterAddress child{synthId, "osc2_unison"};

    auto [cancelToken, cancelBegin] = session->beginGesture(user, "main", child, 1.0);
    REQUIRE(cancelBegin.ok);
    const auto afterBegin = session->snapshot(user);
    const auto begunSynth = std::find_if(afterBegin.devices.begin(), afterBegin.devices.end(),
        [&](const auto& device) { return device.id == synthId; });
    REQUIRE(begunSynth != afterBegin.devices.end());
    CHECK_FALSE(begunSynth->parameters.contains("osc2_unison"));
    REQUIRE(session->cancelGesture(user, cancelToken.value).ok);
    auto afterCancel = session->snapshot(user);
    const auto cancelledSynth = std::find_if(afterCancel.devices.begin(), afterCancel.devices.end(),
        [&](const auto& device) { return device.id == synthId; });
    REQUIRE(cancelledSynth != afterCancel.devices.end());
    CHECK(cancelledSynth->parameters.at("unison") == doctest::Approx(1.0));
    CHECK_FALSE(cancelledSynth->parameters.contains("osc2_unison"));

    auto [gesture, begun] = session->beginGesture(user, "main", child, 1.0);
    REQUIRE(begun.ok);
    divisi::ClientContext agent;
    agent.clientId = "legacy-child-conflict";
    agent.permissions = {divisi::Permission::readProject, divisi::Permission::writeMain};
    agent.readableBranches = {"main"};
    agent.writableBranches = {"main"};
    const auto staged = rpc(*session, "edit", {
        {"branch", "main"}, {"base_revision", base},
        {"idempotency_key", "legacy-parent-write-edit"},
        {"ops", Json::array({{{"op", "parameter.set"},
            {"target", synthId + "/unison"}, {"value", 2.0}, {"unit", "voices"}}})},
    }, agent, "legacy-parent-write-edit-request");
    REQUIRE(staged.contains("result"));
    const auto transactionId = staged.at("result").at("transaction_id").get<std::string>();
    const auto blocked = rpc(*session, "commit", {
        {"branch", "main"}, {"transaction_id", transactionId}, {"expected_head", base},
        {"idempotency_key", "legacy-parent-write-commit"},
    }, agent, "legacy-parent-write-commit-request");
    CHECK(errorCode(blocked) == "HUMAN_OVERRIDE");
    CHECK(session->state(user).headRevision == base);
    CHECK(session->state(user).dirty);

    REQUIRE(session->changeGesture(user, gesture.value, 3.0).ok);
    REQUIRE(session->endGesture(user, gesture.value).ok);
    auto authored = session->snapshot(user);
    const auto authoredSynth = std::find_if(authored.devices.begin(), authored.devices.end(),
        [&](const auto& device) { return device.id == synthId; });
    REQUIRE(authoredSynth != authored.devices.end());
    CHECK(authoredSynth->parameters.at("unison") == doctest::Approx(1.0));
    CHECK(authoredSynth->parameters.at("osc2_unison") == doctest::Approx(3.0));
    REQUIRE(session->undo(user, "main").ok);
    const auto undone = session->snapshot(user);
    const auto undoneSynth = std::find_if(undone.devices.begin(), undone.devices.end(),
        [&](const auto& device) { return device.id == synthId; });
    REQUIRE(undoneSynth != undone.devices.end());
    CHECK(undoneSynth->parameters.at("unison") == doctest::Approx(1.0));
    CHECK_FALSE(undoneSynth->parameters.contains("osc2_unison"));
}
