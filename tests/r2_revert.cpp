#include <divisi/demo.hpp>
#include <divisi/journal.hpp>
#include <divisi/session.hpp>

#include <doctest/doctest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace {
using Json = nlohmann::json;

struct ScratchRepository {
    std::filesystem::path root;
    explicit ScratchRepository(std::string_view name) {
        static std::atomic_uint64_t sequence{0};
        root = std::filesystem::current_path() / "build" / "Session" / "repositories" /
               (std::string("r2-revert-") + std::string(name) + "-" +
                std::to_string(sequence.fetch_add(1)) + ".divisi");
        std::filesystem::remove_all(root);
        std::filesystem::create_directories(root.parent_path());
    }
    ~ScratchRepository() { std::filesystem::remove_all(root); }
};

[[nodiscard]] divisi::SessionOptions testOptions() {
    divisi::SessionOptions options;
    options.compileCandidate = [](const divisi::Project&) -> std::optional<std::string> {
        return std::nullopt;
    };
    return options;
}

[[nodiscard]] Json rpc(divisi::Session& session, std::string_view method, Json params,
                       const divisi::ClientContext& client, std::string id = "r2-revert") {
    return session.dispatch({{"jsonrpc", "2.0"}, {"id", std::move(id)},
                             {"method", method}, {"params", std::move(params)}}, client);
}

[[nodiscard]] std::string errorCode(const Json& response) {
    if (!response.contains("error")) return {};
    return response.at("error").value("data", Json::object()).value("code", std::string{});
}

[[nodiscard]] std::string editAndCommit(divisi::Session& session,
                                        const divisi::ClientContext& client,
                                        std::string_view branch,
                                        std::string baseRevision,
                                        Json ops,
                                        std::string key) {
    const auto edit = rpc(session, "edit", {
        {"branch", branch}, {"base_revision", baseRevision},
        {"idempotency_key", key + "-edit"}, {"label", key}, {"ops", std::move(ops)},
    }, client, key + "-stage");
    REQUIRE(edit.contains("result"));
    const auto transaction = edit.at("result").at("transaction_id").get<std::string>();
    const auto commit = rpc(session, "commit", {
        {"branch", branch}, {"transaction_id", transaction},
        {"expected_head", baseRevision}, {"idempotency_key", key + "-commit"},
    }, client, key + "-commit-request");
    REQUIRE(commit.contains("result"));
    return commit.at("result").at("revision").get<std::string>();
}

[[nodiscard]] Json setParameter(std::string target, double value, std::string unit) {
    return Json::array({{{"op", "parameter.set"}, {"target", std::move(target)},
                         {"value", value}, {"unit", std::move(unit)}}});
}

[[nodiscard]] Json reverseRequest(std::string_view branch, std::string_view expectedHead,
                                  std::string_view targetRevision, std::string key) {
    return {{"target_branch", branch}, {"expected_head", expectedHead},
            {"reverse_revision", targetRevision}, {"idempotency_key", std::move(key)}};
}

[[nodiscard]] double parameterValue(const divisi::Project& project,
                                    std::string_view deviceId, std::string_view key) {
    const auto device = std::find_if(project.devices.begin(), project.devices.end(),
        [&](const auto& item) { return item.id == deviceId; });
    REQUIRE(device != project.devices.end());
    const auto parameter = device->parameters.find(std::string(key));
    REQUIRE(parameter != device->parameters.end());
    return parameter->second;
}

[[nodiscard]] divisi::ClientContext remoteEditor() {
    divisi::ClientContext client;
    client.clientId = "remote-agent-r2-revert";
    client.permissions = {divisi::Permission::readProject,
                          divisi::Permission::createBranch,
                          divisi::Permission::writeBranch,
                          divisi::Permission::rewind};
    client.readableBranches = {"main"};
    client.writableBranches = {"main"};
    return client;
}
[[nodiscard]] divisi::ClientContext mainWriteAgent() {
    divisi::ClientContext client;
    client.clientId = "authorized-main-agent-r2";
    client.permissions = {divisi::Permission::readProject, divisi::Permission::writeMain};
    client.readableBranches = {"main"};
    return client;
}
} // namespace

TEST_CASE("R2 trusted rewind reverse preserves unrelated edits, replays idempotently, and reopens with undo history") {
    ScratchRepository scratch("preserve-reopen");
    auto session = divisi::Session::createNew(scratch.root, divisi::make_demo_project(), testOptions());
    const auto studio = divisi::ClientContext::trustedStudio();
    const auto base = session->state(studio).headRevision;
    const auto original = session->snapshot(studio);
    const auto originalFilter = parameterValue(original, "demo.chord_bus.filter", "cutoff");
    const auto originalHighPass = parameterValue(original, "demo.upper_saw.high_pass", "cutoff");

    const auto agent = mainWriteAgent();
    const auto target = editAndCommit(*session, agent, "main", base,
        setParameter("demo.chord_bus.filter/cutoff", 13'000.0, "Hz"), "reverse-target-edit");
    const auto manual = editAndCommit(*session, studio, "main", target,
        setParameter("demo.upper_saw.high_pass/cutoff", 1'500.0, "Hz"), "reverse-unrelated-edit");
    const auto request = reverseRequest("main", manual, target, "reverse-target-key");
    const auto reversed = rpc(*session, "rewind", request, studio, "reverse-target-request");
    REQUIRE(reversed.contains("result"));
    const auto reverseRevision = reversed.at("result").at("revision").get<std::string>();
    CHECK(reversed.at("result").at("reversed_revision") == target);
    CHECK(reversed.at("result").at("reversed_author") == agent.clientId);
    CHECK(reversed.at("result").at("reversed_label") == "reverse-target-edit");
    CHECK(!reversed.at("result").at("changes").empty());
    CHECK(session->state(studio).headRevision == reverseRevision);

    auto snapshot = session->snapshot(studio);
    CHECK(parameterValue(snapshot, "demo.chord_bus.filter", "cutoff") == doctest::Approx(originalFilter));
    CHECK(parameterValue(snapshot, "demo.upper_saw.high_pass", "cutoff") == doctest::Approx(1'500.0));

    const auto replay = rpc(*session, "rewind", request, studio, "reverse-target-request");
    REQUIRE(replay.contains("result"));
    CHECK(replay.at("result").at("revision") == reverseRevision);
    CHECK(session->state(studio).headRevision == reverseRevision);
    auto reusedKey = request;
    reusedKey["expected_head"] = reverseRevision;
    const auto rejectedReplay = rpc(*session, "rewind", reusedKey, studio,
                                    "reverse-key-reused-request");
    CHECK(errorCode(rejectedReplay) == "IDEMPOTENCY_KEY_REUSED");
    CHECK(session->state(studio).headRevision == reverseRevision);
    auto duplicate = reverseRequest("main", reverseRevision, target, "reverse-target-new-key");
    const auto alreadyReversed = rpc(*session, "rewind", duplicate, studio, "reverse-target-new-request");
    CHECK(errorCode(alreadyReversed) == "ALREADY_REVERSED");
    CHECK(alreadyReversed.at("error").at("data").at("reverse_revision") == target);
    CHECK(session->state(studio).headRevision == reverseRevision);

    auto history = rpc(*session, "history", {{"branch", "main"}}, studio, "reverse-history-before-reopen");
    REQUIRE(history.contains("result"));
    const auto historyItems = history.at("result").at("revisions");
    CHECK(historyItems.size() == 4);
    CHECK(std::any_of(historyItems.begin(), historyItems.end(), [&](const Json& item) {
        return item.value("revision", std::string{}) == target;
    }));
    CHECK(historyItems.front().value("revision", std::string{}) == reverseRevision);

    session.reset();
    auto reopened = divisi::Session::open(scratch.root, testOptions());
    CHECK(reopened->state(studio).headRevision == reverseRevision);
    CHECK(reopened->canUndo(studio, "main"));
    CHECK(reopened->canRedo(studio, "main"));
    snapshot = reopened->snapshot(studio);
    CHECK(parameterValue(snapshot, "demo.chord_bus.filter", "cutoff") == doctest::Approx(originalFilter));
    CHECK(parameterValue(snapshot, "demo.upper_saw.high_pass", "cutoff") == doctest::Approx(1'500.0));

    REQUIRE(reopened->undo(studio, "main").ok);
    snapshot = reopened->snapshot(studio);
    CHECK(parameterValue(snapshot, "demo.chord_bus.filter", "cutoff") == doctest::Approx(originalFilter));
    CHECK(parameterValue(snapshot, "demo.upper_saw.high_pass", "cutoff") == doctest::Approx(originalHighPass));
    REQUIRE(reopened->redo(studio, "main").ok);
    REQUIRE(reopened->redo(studio, "main").ok);
    snapshot = reopened->snapshot(studio);
    CHECK(parameterValue(snapshot, "demo.chord_bus.filter", "cutoff") == doctest::Approx(13'000.0));
    CHECK(parameterValue(snapshot, "demo.upper_saw.high_pass", "cutoff") == doctest::Approx(1'500.0));
}

TEST_CASE("R2 reverse commit rejects stale heads, same-key conflicts, unreachable edits, gestures, and remote callers") {
    const auto studio = divisi::ClientContext::trustedStudio();
    {
        ScratchRepository scratch("conflicts");
        auto session = divisi::Session::createNew(scratch.root, divisi::make_demo_project(), testOptions());
        const auto base = session->state(studio).headRevision;
        const auto target = editAndCommit(*session, studio, "main", base,
            setParameter("demo.chord_bus.filter/cutoff", 10'000.0, "Hz"), "same-key-target");

        const auto stale = rpc(*session, "rewind",
            reverseRequest("main", base, target, "stale-reverse"), studio, "stale-reverse-request");
        CHECK(errorCode(stale) == "STALE_REVISION");
        CHECK(stale.at("error").at("data").at("expected_head") == base);
        CHECK(stale.at("error").at("data").at("current_head") == target);

        const auto conflictingHead = editAndCommit(*session, studio, "main", target,
            setParameter("demo.chord_bus.filter/cutoff", 11'000.0, "Hz"), "same-key-manual");
        const auto beforeReverse = session->state(studio).headRevision;
        const auto conflict = rpc(*session, "rewind",
            reverseRequest("main", conflictingHead, target, "conflicting-reverse"),
            studio, "conflicting-reverse-request");
        CHECK(errorCode(conflict) == "UNDO_CONFLICT");
        CHECK(conflict.at("error").at("data").at("reverse_revision") == target);
        CHECK_FALSE(conflict.at("error").at("data").at("conflicts").empty());
        CHECK(session->state(studio).headRevision == beforeReverse);
    }

    {
        ScratchRepository scratch("reachability-permissions");
        auto session = divisi::Session::createNew(scratch.root, divisi::make_demo_project(), testOptions());
        const auto base = session->state(studio).headRevision;
        const auto created = rpc(*session, "branch", {
            {"name", "other-edit-branch"}, {"from_revision", base},
            {"idempotency_key", "other-edit-branch-key"}, {"private", true},
        }, studio, "other-edit-branch-request");
        REQUIRE(created.contains("result"));
        const auto target = editAndCommit(*session, studio, "other-edit-branch", base,
            setParameter("demo.chord_bus.filter/cutoff", 9'000.0, "Hz"), "other-branch-target");

        const auto unreachable = rpc(*session, "rewind",
            reverseRequest("main", base, target, "unreachable-reverse"), studio,
            "unreachable-reverse-request");
        CHECK(errorCode(unreachable) == "REVISION_NOT_REACHABLE");
        CHECK(unreachable.at("error").at("data").at("reverse_revision") == target);
        CHECK(session->state(studio).headRevision == base);
        const auto missing = rpc(*session, "rewind",
            reverseRequest("main", base, std::string(64, 'f'), "missing-reverse"),
            studio, "missing-reverse-request");
        CHECK(errorCode(missing) == "NOT_FOUND");
        CHECK(missing.at("error").at("data").at("reverse_revision") == std::string(64, 'f'));


        const auto rootEdit = rpc(*session, "rewind",
            reverseRequest("main", base, base, "root-reverse"), studio, "root-reverse-request");
        CHECK(errorCode(rootEdit) == "NOT_REVERSIBLE");

        auto remote = remoteEditor();
        const auto unauthorized = rpc(*session, "rewind",
            reverseRequest("main", base, base, "remote-reverse"), remote, "remote-reverse-request");
        CHECK(errorCode(unauthorized) == "PERMISSION_DENIED");
        CHECK(session->state(studio).headRevision == base);

        const auto legacy = rpc(*session, "rewind", {
            {"revision", base}, {"name", "legacy-rewind"},
            {"idempotency_key", "legacy-rewind-key"},
        }, studio, "legacy-rewind-request");
        REQUIRE(legacy.contains("result"));
        CHECK(legacy.at("result").at("branch") == "legacy-rewind");
        CHECK(legacy.at("result").at("rewound_from") == base);
    }
}
TEST_CASE("R2 reverse commit rejects existing undo/redo history actions as targets") {
    ScratchRepository scratch("non-edit-target");
    const auto studio = divisi::ClientContext::trustedStudio();
    auto session = divisi::Session::createNew(scratch.root, divisi::make_demo_project(), testOptions());
    const auto base = session->state(studio).headRevision;
    const auto edited = editAndCommit(*session, studio, "main", base,
        setParameter("demo.chord_bus.filter/cutoff", 9'500.0, "Hz"), "non-edit-source");
    const auto undo = session->undo(studio, "main");
    REQUIRE(undo.ok);
    CHECK(undo.revisionId != edited);
    const auto head = session->state(studio).headRevision;
    const auto rejected = rpc(*session, "rewind",
        reverseRequest("main", head, undo.revisionId, "non-edit-reverse"),
        studio, "non-edit-reverse-request");
    CHECK(errorCode(rejected) == "NOT_REVERSIBLE");
    CHECK(rejected.at("error").at("data").at("reverse_revision") == undo.revisionId);
    CHECK(rejected.at("error").at("data").at("history_action") == "undo");
}


TEST_CASE("R2 reverse refuses ABA manual edits after reopening while preserving the edit") {
    ScratchRepository scratch("aba-reopen");
    const auto studio = divisi::ClientContext::trustedStudio();
    const auto agent = mainWriteAgent();
    auto session = divisi::Session::createNew(scratch.root, divisi::make_demo_project(), testOptions());
    const auto original = parameterValue(session->snapshot(studio),
                                         "demo.chord_bus.filter", "cutoff");
    const auto base = session->state(studio).headRevision;
    const auto target = editAndCommit(*session, agent, "main", base,
        setParameter("demo.chord_bus.filter/cutoff", 13'000.0, "Hz"), "aba-target-edit");
    const auto reversed = rpc(*session, "rewind",
        reverseRequest("main", target, target, "aba-reverse"),
        studio, "aba-reverse-request");
    REQUIRE(reversed.contains("result"));
    const auto reverseHead = reversed.at("result").at("revision").get<std::string>();
    CHECK(parameterValue(session->snapshot(studio), "demo.chord_bus.filter", "cutoff") ==
          doctest::Approx(original));

    const auto manualHead = editAndCommit(*session, studio, "main", reverseHead,
        setParameter("demo.chord_bus.filter/cutoff", 13'000.0, "Hz"), "aba-manual-edit");
    session.reset();
    auto reopened = divisi::Session::open(scratch.root, testOptions());
    CHECK(reopened->state(studio).headRevision == manualHead);
    CHECK(parameterValue(reopened->snapshot(studio), "demo.chord_bus.filter", "cutoff") ==
          doctest::Approx(13'000.0));

    const auto retry = rpc(*reopened, "rewind",
        reverseRequest("main", manualHead, target, "aba-reverse-new-key"),
        studio, "aba-reverse-after-reopen");
    CHECK(errorCode(retry) == "ALREADY_REVERSED");
    CHECK(retry.at("error").at("data").at("reverse_revision") == target);
    CHECK(reopened->state(studio).headRevision == manualHead);
    CHECK(parameterValue(reopened->snapshot(studio), "demo.chord_bus.filter", "cutoff") ==
          doctest::Approx(13'000.0));
}

TEST_CASE("R2 reverse detects zero net change when a manual edit already restored the target state") {
    ScratchRepository scratch("net-no-op");
    const auto studio = divisi::ClientContext::trustedStudio();
    const auto agent = mainWriteAgent();
    auto session = divisi::Session::createNew(scratch.root, divisi::make_demo_project(), testOptions());
    const auto original = parameterValue(session->snapshot(studio),
                                         "demo.chord_bus.filter", "cutoff");
    const auto base = session->state(studio).headRevision;
    const auto target = editAndCommit(*session, agent, "main", base,
        setParameter("demo.chord_bus.filter/cutoff", 13'000.0, "Hz"), "net-no-op-target");
    const auto manual = editAndCommit(*session, studio, "main", target,
        setParameter("demo.chord_bus.filter/cutoff", original, "Hz"), "net-no-op-manual");
    const auto historyBefore = rpc(*session, "history", {{"branch", "main"}}, studio,
                                   "net-no-op-history-before");
    REQUIRE(historyBefore.contains("result"));
    const auto headBefore = session->state(studio).headRevision;

    const auto rejected = rpc(*session, "rewind",
        reverseRequest("main", manual, target, "net-no-op-reverse"),
        studio, "net-no-op-reverse-request");
    CHECK(errorCode(rejected) == "ALREADY_REVERSED");
    CHECK(rejected.at("error").at("data").at("reverse_revision") == target);
    CHECK(session->state(studio).headRevision == headBefore);
    CHECK(parameterValue(session->snapshot(studio), "demo.chord_bus.filter", "cutoff") ==
          doctest::Approx(original));

    const auto historyAfter = rpc(*session, "history", {{"branch", "main"}}, studio,
                                  "net-no-op-history-after");
    REQUIRE(historyAfter.contains("result"));
    CHECK(historyAfter.at("result").at("revisions").size() ==
          historyBefore.at("result").at("revisions").size());
}

TEST_CASE("R2 reverse commit refuses to interrupt a matching trusted Studio gesture") {
    ScratchRepository scratch("gesture");
    const auto studio = divisi::ClientContext::trustedStudio();
    auto session = divisi::Session::createNew(scratch.root, divisi::make_demo_project(), testOptions());
    const auto base = session->state(studio).headRevision;
    const auto target = editAndCommit(*session, studio, "main", base,
        setParameter("demo.chord_bus.filter/cutoff", 9'000.0, "Hz"), "gesture-reverse-target");
    auto [gesture, begun] = session->beginGesture(studio, "main",
        {"demo.chord_bus.filter", "cutoff"}, 9'000.0);
    REQUIRE(begun.ok);
    REQUIRE(session->changeGesture(studio, gesture.value, 9'200.0).ok);

    const auto blocked = rpc(*session, "rewind",
        reverseRequest("main", target, target, "gesture-reverse-key"), studio,
        "gesture-reverse-request");
    CHECK(errorCode(blocked) == "HUMAN_OVERRIDE");
    CHECK(blocked.at("error").at("data").at("reverse_revision") == target);
    CHECK(blocked.at("error").at("data").at("targets").size() == 1);
    CHECK(session->state(studio).headRevision == target);
    CHECK(session->changeGesture(studio, gesture.value, 9'300.0).ok);
    CHECK(session->cancelGesture(studio, gesture.value).ok);
    CHECK(session->state(studio).headRevision == target);
}

TEST_CASE("R2 historical reverse can restore a protected playback-mask state") {
    ScratchRepository scratch("verified-history-mask");
    auto project = divisi::make_demo_project(divisi::DemoVariant::dry);
    const auto master = std::find_if(project.tracks.begin(), project.tracks.end(),
        [](const divisi::Track& track) { return track.kind == divisi::TrackKind::master; });
    REQUIRE(master != project.tracks.end());
    divisi::Track audioTrack;
    audioTrack.id = "r2.revert.mask.audio";
    audioTrack.name = "Mask fixture";
    audioTrack.kind = divisi::TrackKind::audio;
    audioTrack.order = 11;
    audioTrack.outputId = master->id;
    project.tracks.push_back(audioTrack);

    divisi::Asset audioAsset;
    audioAsset.id = "r2.revert.mask.asset";
    audioAsset.contentHash = std::string(64, 'b');
    audioAsset.mediaType = "audio/wav";
    audioAsset.uri = "assets/" + audioAsset.contentHash;
    audioAsset.sampleRate = 48'000;
    audioAsset.channels = 2;
    audioAsset.frames = 480;
    project.assets.push_back(audioAsset);

    divisi::Clip clip;
    clip.id = "r2.revert.mask.clip";
    clip.trackId = audioTrack.id;
    clip.timebase = divisi::ClipTimebase::absolute;
    clip.assetId = audioAsset.id;
    clip.sourceStartFrame = 0;
    clip.sourceEndFrame = audioAsset.frames;
    clip.absoluteDurationFrames = audioAsset.frames;
    clip.length = {1, 1};
    project.clips.push_back(clip);

    auto initial = divisi::Session::createNew(scratch.root, std::move(project), testOptions());
    const auto studio = divisi::ClientContext::trustedStudio();
    const auto base = initial->state(studio).headRevision;
    initial.reset();

    auto repository = divisi::Repository::open(scratch.root);
    auto masked = repository.loadRevision(base);
    auto maskedClip = std::find_if(masked.clips.begin(), masked.clips.end(),
        [](const divisi::Clip& item) { return item.id == "r2.revert.mask.clip"; });
    REQUIRE(maskedClip != masked.clips.end());
    divisi::ClipPlaybackMask mask;
    mask.takeId = "take.r2.revert";
    mask.sampleRate = 48'000;
    mask.anchorFrame = 0;
    mask.windows = {{100, 200}};
    maskedClip->playbackMask.push_back(std::move(mask));
    const auto target = repository.commit(
        "main", base, std::move(masked),
        divisi::CommitInfo{"recording-agent", "Verified playback mask", {}});
    repository.close();

    auto session = divisi::Session::open(scratch.root, testOptions());
    const auto reversed = rpc(*session, "rewind",
        reverseRequest("main", target.id, target.id, "reverse-mask-history"),
        studio, "reverse-mask-history-request");
    REQUIRE_MESSAGE(reversed.contains("result"), reversed.dump());
    CHECK(session->state(studio).headRevision ==
          reversed.at("result").at("revision").get<std::string>());
    const auto restored = session->snapshot(studio);
    const auto restoredClip = std::find_if(restored.clips.begin(), restored.clips.end(),
        [](const divisi::Clip& item) { return item.id == "r2.revert.mask.clip"; });
    REQUIRE(restoredClip != restored.clips.end());
    CHECK(restoredClip->playbackMask.empty());
}
