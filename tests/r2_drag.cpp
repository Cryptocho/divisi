#include <divisi/demo.hpp>
#include <divisi/session.hpp>

#include <doctest/doctest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <string>
#include <cstdint>
#include <tuple>
#include <utility>

namespace {
using Json = nlohmann::json;
using namespace divisi;

struct TempRoot {
    std::filesystem::path path = std::filesystem::temp_directory_path() /
        ("divisi-r2-drag-" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()) + ".divisi");
    ~TempRoot() { std::error_code ignored; std::filesystem::remove_all(path, ignored); }
};

[[nodiscard]] Project dragProject() {
    auto project = make_demo_project();
    const auto track = std::find_if(project.tracks.begin(), project.tracks.end(),
        [](const Track& value) { return value.kind == TrackKind::instrument; });
    REQUIRE(track != project.tracks.end());

    Pattern shared;
    shared.id = "drag.pattern.shared";
    shared.name = "Shared drag target";
    shared.loopDuration = {16, 1};
    for (const auto& [id, start, pitch] : {
            std::tuple{"drag.note.a", 1, 60},
            std::tuple{"drag.note.b", 3, 64},
            std::tuple{"drag.note.other", 5, 67}}) {
        Note note;
        note.id = id;
        note.start = {start, 1};
        note.length = {1, 1};
        note.pitch = static_cast<std::uint8_t>(pitch);
        note.velocity = 0.7;
        shared.notes.push_back(std::move(note));
    }
    project.patterns.push_back(shared);

    Pattern other;
    other.id = "drag.pattern.other";
    other.name = "Unrelated drag target";
    other.loopDuration = {16, 1};
    Note otherNote;
    otherNote.id = "drag.note.other-pattern";
    otherNote.start = {1, 1};
    otherNote.length = {1, 1};
    otherNote.pitch = 72;
    other.notes.push_back(std::move(otherNote));
    project.patterns.push_back(other);

    for (const auto& [id, start] : {std::pair{"drag.clip.a", 64},
                                    std::pair{"drag.clip.reused", 84}}) {
        Clip clip;
        clip.id = id;
        clip.trackId = track->id;
        clip.start = {start, 1};
        clip.length = {16, 1};
        clip.patternId = shared.id;
        project.clips.push_back(std::move(clip));
    }
    Clip unrelated;
    unrelated.id = "drag.clip.other";
    unrelated.trackId = track->id;
    unrelated.start = {104, 1};
    unrelated.length = {16, 1};
    unrelated.patternId = other.id;
    project.clips.push_back(std::move(unrelated));

    const auto filter = std::find_if(project.devices.begin(), project.devices.end(),
        [](const Device& value) { return value.kind == "filter"; });
    REQUIRE(filter != project.devices.end());
    Automation automation;
    automation.id = "drag.automation.cutoff";
    automation.target = {filter->id, "cutoff"};
    automation.points = {{{0, 1}, 1000.0, {}}, {{4, 1}, 8000.0, {}}};
    project.automation.push_back(std::move(automation));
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

[[nodiscard]] std::size_t historyCount(Session& session, const ClientContext& client,
                                       std::string_view branch) {
    static std::uint64_t sequence{};
    const auto response = rpc(session, "history", {{"branch", branch}, {"limit", 100}},
                              client, "drag-history-" + std::to_string(++sequence));
    return response.at("result").at("total_returned").get<std::size_t>();
}

[[nodiscard]] Json noteUpdate(std::string_view id, Json fields) {
    return {{"op", "note.update"}, {"pattern_id", "drag.pattern.shared"},
            {"note_id", id}, {"scope", "shared"}, {"fields", std::move(fields)}};
}

[[nodiscard]] Json clipUpdate(std::string_view id, Json fields) {
    return {{"op", "clip.update"}, {"clip_id", id}, {"fields", std::move(fields)}};
}

[[nodiscard]] Json trackUpdate(std::string_view id, Json fields) {
    return {{"op", "track.update"}, {"track_id", id}, {"fields", std::move(fields)}};
}

[[nodiscard]] Json automationPointSet(std::string_view id, Json at, double value) {
    return {{"op", "automation.point.set"}, {"automation_id", id},
            {"at", std::move(at)}, {"value", value}, {"unit", "Hz"}};
}
} // namespace

TEST_CASE("timeline note leases protect selected identities and parent mappings") {
    TempRoot root;
    auto session = Session::createNew(root.path, dragProject());
    const auto studio = ClientContext::trustedStudio();
    ClientContext remote;
    remote.clientId = "drag.remote";
    remote.permissions = {Permission::readProject, Permission::writeMain};
    remote.readableBranches.insert("main");

    const auto mainState = session->state(studio);
    const auto stagedBeforeLease = edit(*session, remote, "main",
        Json::array({noteUpdate("drag.note.a", {{"pitch", 61}})}), "drag-staged-before-lease");
    REQUIRE(stagedBeforeLease.contains("result"));

    const auto branchResult = rpc(*session, "branch", {
        {"name", "drag-feature"}, {"source_branch", "main"},
        {"from_revision", mainState.headRevision}, {"private", false},
        {"idempotency_key", "drag-feature-create-key"},
    }, studio, "drag-feature-create");
    REQUIRE(branchResult.contains("result"));

    auto [lease, started] = session->beginTimelineObjectLease(
        studio, "main", mainState.headRevision, {}, "drag.clip.a",
        "drag.pattern.shared", {"drag.note.a", "drag.note.b"});
    REQUIRE(started.ok);
    REQUIRE_FALSE(lease.empty());

    const auto stagedConflict = commit(*session, remote, "main", stagedBeforeLease,
                                       "drag-staged-conflict");
    CHECK(errorCode(stagedConflict) == "HUMAN_OVERRIDE");

    const auto selectedDelete = edit(*session, remote, "main", Json::array({Json{
        {"op", "note.delete"}, {"pattern_id", "drag.pattern.shared"},
        {"note_id", "drag.note.a"}, {"scope", "shared"},
    }}), "drag-selected-delete");
    CHECK(errorCode(selectedDelete) == "HUMAN_OVERRIDE");
    const auto velocityConflict = edit(*session, remote, "main",
        Json::array({noteUpdate("drag.note.b", {{"velocity", 0.2}})}), "drag-selected-velocity");
    CHECK(errorCode(velocityConflict) == "HUMAN_OVERRIDE");
    const auto mappingConflict = edit(*session, remote, "main",
        Json::array({clipUpdate("drag.clip.a", {{"pattern_id", "drag.pattern.other"}})}),
        "drag-parent-remap");
    CHECK(errorCode(mappingConflict) == "HUMAN_OVERRIDE");

    const auto unrelatedNote = edit(*session, remote, "main",
        Json::array({noteUpdate("drag.note.other", {{"pitch", 68}})}), "drag-unrelated-note");
    REQUIRE(unrelatedNote.contains("result"));
    CHECK(commit(*session, remote, "main", unrelatedNote, "drag-unrelated-note-commit").contains("result"));

    const auto otherBranchNote = edit(*session, studio, "drag-feature",
        Json::array({noteUpdate("drag.note.a", {{"pitch", 62}})}), "drag-other-branch");
    REQUIRE(otherBranchNote.contains("result"));
    CHECK(commit(*session, studio, "drag-feature", otherBranchNote,
                 "drag-other-branch-commit").contains("result"));

    REQUIRE(session->endTimelineObjectLease(studio, lease).ok);
    const auto afterCancel = edit(*session, remote, "main",
        Json::array({noteUpdate("drag.note.a", {{"velocity", 0.4}})}), "drag-released-note");
    REQUIRE(afterCancel.contains("result"));
    CHECK(commit(*session, remote, "main", afterCancel, "drag-released-note-commit").contains("result"));
    const auto historyBeforeBatch = historyCount(*session, remote, "main");
    const auto multiNoteBatch = edit(*session, remote, "main", Json::array({
        noteUpdate("drag.note.a", {{"pitch", 61}}),
        noteUpdate("drag.note.b", {{"pitch", 65}}),
    }), "drag-single-commit-batch");
    REQUIRE(multiNoteBatch.contains("result"));
    CHECK(commit(*session, remote, "main", multiNoteBatch, "drag-single-commit-batch").contains("result"));
    CHECK(historyCount(*session, remote, "main") == historyBeforeBatch + 1);

    const auto remappedLeaseHead = session->state(studio).headRevision;
    auto [remapLease, remapStarted] = session->beginTimelineObjectLease(
        studio, "main", remappedLeaseHead, {}, "drag.clip.a",
        "drag.pattern.shared", {"drag.note.a"});
    REQUIRE(remapStarted.ok);
    CHECK(session->selectBranch("drag-feature", studio).ok);
    CHECK(session->endTimelineObjectLease(studio, remapLease).code == "NOT_FOUND");
}

TEST_CASE("timeline clip leases cover multi-selection but not other clips and release on client loss") {
    TempRoot root;
    auto session = Session::createNew(root.path, dragProject());
    const auto studio = ClientContext::trustedStudio();
    ClientContext remote;
    remote.clientId = "drag.remote.clips";
    remote.permissions = {Permission::readProject, Permission::writeMain};
    remote.readableBranches.insert("main");

    const auto head = session->state(studio).headRevision;
    auto [lease, started] = session->beginTimelineObjectLease(
        studio, "main", head, {"drag.clip.a", "drag.clip.reused"});
    REQUIRE(started.ok);

    const auto selectedClip = edit(*session, remote, "main",
        Json::array({clipUpdate("drag.clip.reused", {{"start", {{"numerator", 88}, {"denominator", 1}}}})}),
        "drag-selected-clip");
    CHECK(errorCode(selectedClip) == "HUMAN_OVERRIDE");
    const auto unrelatedClip = edit(*session, remote, "main",
        Json::array({clipUpdate("drag.clip.other", {{"start", {{"numerator", 108}, {"denominator", 1}}}})}),
        "drag-unrelated-clip");
    REQUIRE(unrelatedClip.contains("result"));
    CHECK(commit(*session, remote, "main", unrelatedClip, "drag-unrelated-clip-commit").contains("result"));

    REQUIRE(session->releaseClient(studio.clientId).ok);
    const auto afterRelease = edit(*session, remote, "main",
        Json::array({clipUpdate("drag.clip.a", {{"start", {{"numerator", 68}, {"denominator", 1}}}})}),
        "drag-release-client");
    REQUIRE(afterRelease.contains("result"));
    CHECK(commit(*session, remote, "main", afterRelease, "drag-release-client-commit").contains("result"));
    CHECK(session->endTimelineObjectLease(studio, lease).code == "NOT_FOUND");
}

TEST_CASE("timeline object lease requires trusted Studio and matching displayed revision") {
    TempRoot root;
    auto session = Session::createNew(root.path, dragProject());
    const auto studio = ClientContext::trustedStudio();
    ClientContext remote;
    remote.clientId = "drag.remote.lease";
    remote.permissions = {Permission::readProject, Permission::writeMain};
    remote.readableBranches.insert("main");
    const auto head = session->state(studio).headRevision;

    const auto [forbidden, denied] = session->beginTimelineObjectLease(
        remote, "main", head, {"drag.clip.a"});
    CHECK(forbidden.empty());
    CHECK(denied.code == "PERMISSION_DENIED");
    const auto [stale, staleResult] = session->beginTimelineObjectLease(
        studio, "main", "not-the-current-revision", {"drag.clip.a"});
    CHECK(stale.empty());
    CHECK(staleResult.code == "STALE_REVISION");
}

TEST_CASE("timeline leases protect mixer tracks and whole automation lanes") {
    TempRoot root;
    const auto project = dragProject();
    auto session = Session::createNew(root.path, project);
    const auto studio = ClientContext::trustedStudio();
    ClientContext remote;
    remote.clientId = "drag.remote.mixer-automation";
    remote.permissions = {Permission::readProject, Permission::writeMain};
    remote.readableBranches.insert("main");

    const auto head = session->state(studio).headRevision;
    const auto trackId = std::find_if(project.tracks.begin(), project.tracks.end(),
        [](const Track& value) { return value.kind == TrackKind::instrument; })->id;
    auto [lease, started] = session->beginTimelineObjectLease(
        studio, "main", head, {}, {}, {}, {}, {trackId}, {"drag.automation.cutoff"});
    REQUIRE(started.ok);
    REQUIRE_FALSE(lease.empty());

    const auto filter = std::find_if(project.devices.begin(), project.devices.end(),
        [](const Device& value) { return value.kind == "filter"; });
    REQUIRE(filter != project.devices.end());
    const auto [blockedWrite, blockedWriteResult] = session->beginGesture(
        studio, "main", {filter->id, "cutoff"}, 12000.0,
        "drag.automation.cutoff", 1.0, 48000);
    CHECK(blockedWrite.value.empty());
    CHECK(blockedWriteResult.code == "HUMAN_OVERRIDE");

    const auto [duplicateTrack, duplicateTrackResult] = session->beginTimelineObjectLease(
        studio, "main", head, {}, {}, {}, {}, {trackId});
    CHECK(duplicateTrack.empty());
    CHECK(duplicateTrackResult.code == "HUMAN_OVERRIDE");
    const auto [duplicateAutomation, duplicateAutomationResult] = session->beginTimelineObjectLease(
        studio, "main", head, {}, {}, {}, {}, {}, {"drag.automation.cutoff"});
    CHECK(duplicateAutomation.empty());
    CHECK(duplicateAutomationResult.code == "HUMAN_OVERRIDE");

    const auto faderEdit = edit(*session, remote, "main",
        Json::array({trackUpdate(trackId, {{"fader_db", -3.0}})}), "drag-leased-fader");
    CHECK(errorCode(faderEdit) == "HUMAN_OVERRIDE");
    const auto curveEdit = edit(*session, remote, "main",
        Json::array({automationPointSet("drag.automation.cutoff", {{"numerator", 0}, {"denominator", 1}},
                                        2400.0)}), "drag-leased-automation");
    CHECK(errorCode(curveEdit) == "HUMAN_OVERRIDE");

    const auto unrelatedEdit = edit(*session, remote, "main",
        Json::array({noteUpdate("drag.note.other", {{"pitch", 68}})}), "drag-unrelated-to-new-leases");
    REQUIRE(unrelatedEdit.contains("result"));
    CHECK(commit(*session, remote, "main", unrelatedEdit, "drag-unrelated-to-new-leases-commit")
              .contains("result"));

    REQUIRE(session->releaseClient(studio.clientId).ok);
    CHECK(session->endTimelineObjectLease(studio, lease).code == "NOT_FOUND");
    const auto releasedFaderEdit = edit(*session, remote, "main",
        Json::array({trackUpdate(trackId, {{"fader_db", -3.0}})}), "drag-released-fader");
    REQUIRE(releasedFaderEdit.contains("result"));
    CHECK(commit(*session, remote, "main", releasedFaderEdit, "drag-released-fader-commit")
              .contains("result"));
    const auto releasedCurveEdit = edit(*session, remote, "main",
        Json::array({automationPointSet("drag.automation.cutoff", {{"numerator", 0}, {"denominator", 1}},
                                        2400.0)}), "drag-released-automation");
    REQUIRE(releasedCurveEdit.contains("result"));
    CHECK(commit(*session, remote, "main", releasedCurveEdit, "drag-released-automation-commit")
              .contains("result"));

    const auto [writeGesture, writeGestureResult] = session->beginGesture(
        studio, "main", {filter->id, "cutoff"}, 12000.0,
        "drag.automation.cutoff", 1.0, 48000);
    REQUIRE(writeGestureResult.ok);
    const auto [blockedPointLease, blockedPointLeaseResult] = session->beginTimelineObjectLease(
        studio, "main", session->state(studio).headRevision, {}, {}, {}, {}, {},
        {"drag.automation.cutoff"});
    CHECK(blockedPointLease.empty());
    CHECK(blockedPointLeaseResult.code == "HUMAN_OVERRIDE");
    CHECK(session->cancelGesture(studio, writeGesture.value).ok);

    const auto staleHead = head;
    const auto [staleLease, staleLeaseResult] = session->beginTimelineObjectLease(
        studio, "main", staleHead, {}, {}, {}, {}, {trackId});
    CHECK(staleLease.empty());
    CHECK(staleLeaseResult.code == "STALE_REVISION");
}
