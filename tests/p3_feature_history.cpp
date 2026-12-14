#include <divisi/history.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace divisi;
using namespace divisi::history;
using Json = nlohmann::json;

Asset audioAsset(std::string id, char hashByte, std::uint64_t frames = 1000) {
    Asset asset;
    asset.id = std::move(id);
    asset.contentHash = std::string(64, hashByte);
    asset.mediaType = "audio/wav";
    asset.uri = "assets/" + asset.id + ".wav";
    asset.sampleRate = 48000;
    asset.channels = 2;
    asset.frames = frames;
    return asset;
}

Project historyFixture() {
    Project project;
    project.id = "project.feature-history";
    project.name = "Feature history";

    Track audio;
    audio.id = "track.audio";
    audio.name = "Audio";
    audio.kind = TrackKind::audio;
    audio.order = 0;
    audio.outputId = "track.master";

    Track master;
    master.id = "track.master";
    master.name = "Master";
    master.kind = TrackKind::master;
    master.order = 1;
    project.tracks = {audio, master};
    project.assets = {audioAsset("asset.old", 'a')};

    Clip source;
    source.id = "clip.old";
    source.trackId = "track.audio";
    source.start = MusicalTime{0};
    source.length = MusicalTime{4};
    source.timebase = ClipTimebase::absolute;
    source.assetId = "asset.old";
    source.sourceStartFrame = 0;
    source.sourceEndFrame = 1000;
    source.absoluteFrameAnchor = 0;
    source.absoluteDurationFrames = 1000;
    project.clips.push_back(source);
    return project;
}

ClipPlaybackMask maskFor(std::string takeId = "take.1") {
    ClipPlaybackMask mask;
    mask.takeId = std::move(takeId);
    mask.sampleRate = 48000;
    mask.anchorFrame = 0;
    mask.windows = {{100, 200}};
    return mask;
}

Clip punchClip(std::string clipId = "clip.take", std::string assetId = "asset.take",
               std::string takeId = "take.1") {
    Clip clip;
    clip.id = std::move(clipId);
    clip.trackId = "track.audio";
    clip.start = MusicalTime{4};
    clip.length = MusicalTime{1};
    clip.timebase = ClipTimebase::absolute;
    clip.assetId = std::move(assetId);
    clip.sourceStartFrame = 0;
    clip.sourceEndFrame = 100;
    clip.absoluteFrameAnchor = 1000;
    clip.absoluteDurationFrames = 100;
    clip.extensions.rawValues["audio_take_provenance"] =
        Json{{"take_id", takeId}, {"route_index", 0}, {"partial", false}}.dump();
    return clip;
}

Project punchCandidate(const Project& base) {
    Project candidate = base;
    candidate.assets.push_back(audioAsset("asset.take", 'b', 100));
    findClip(candidate, "clip.old")->playbackMask.push_back(maskFor());
    candidate.clips.push_back(punchClip());
    return candidate;
}

TrackFreeze freezeFor(std::string assetId = "asset.freeze", char hashByte = 'c') {
    TrackFreeze freeze;
    freeze.assetId = std::move(assetId);
    freeze.contentHash = std::string(64, hashByte);
    freeze.sourceRevision = "rev.source";
    freeze.dependencyHash = std::string(64, 'd');
    freeze.sampleRate = 48000;
    freeze.seed = 17;
    freeze.programEndFrame = 100;
    freeze.tailFrames = 20;
    freeze.tailTruncated = false;
    return freeze;
}

Asset freezeAsset(const TrackFreeze& freeze) {
    Asset asset = audioAsset(freeze.assetId, freeze.contentHash.front(),
                             freeze.programEndFrame + freeze.tailFrames);
    asset.contentHash = freeze.contentHash;
    return asset;
}

ChangeSelector makeSelector(ChangeEntity entity, std::string id, std::string field) {
    return {entity, std::move(id), std::move(field), {}, {}, std::nullopt, std::nullopt};
}

const Change* findChange(const std::vector<Change>& changes, ChangeEntity entity,
                         const std::string& id, const std::string& field) {
    const auto found = std::find_if(changes.begin(), changes.end(), [&](const Change& change) {
        return change.selector.entity == entity && change.selector.id == id &&
               change.selector.field == field;
    });
    return found == changes.end() ? nullptr : &*found;
}

bool hasConflictReason(const MergeResult& result, const std::string& reason) {
    return std::any_of(result.conflicts.begin(), result.conflicts.end(),
                       [&](const MergeConflict& conflict) { return conflict.reason == reason; });
}

TEST_CASE("playback mask is one version-derived diff field and punch inverse restores v1") {
    const Project base = historyFixture();
    const Project punched = punchCandidate(base);

    const auto changes = diff(base, punched);
    const Change* maskChange = findChange(changes, ChangeEntity::clip, "clip.old", "playback_mask");
    REQUIRE(maskChange != nullptr);
    REQUIRE(maskChange->after.has_value());
    CHECK(maskChange->after->is_array());
    CHECK(std::count_if(changes.begin(), changes.end(), [](const Change& change) {
        return change.selector.entity == ChangeEntity::clip && change.selector.id == "clip.old";
    }) == 1);
    CHECK(findChange(changes, ChangeEntity::project, base.id, "schema_version") == nullptr);
    CHECK(toJson(base).at("schema_version") == 1);
    CHECK(toJson(punched).at("schema_version") == 2);

    const auto undone = reverse(punched, base, punched);
    REQUIRE(undone.ok());
    CHECK(undone.project.clips.size() == base.clips.size());
    CHECK(undone.project.assets.size() == base.assets.size());
    CHECK(findClip(undone.project, "clip.old")->playbackMask.empty());
    CHECK(toJson(undone.project).at("schema_version") == 1);

    const auto redone = forward(undone.project, base, punched);
    REQUIRE(redone.ok());
    REQUIRE(findClip(redone.project, "clip.old") != nullptr);
    CHECK(findClip(redone.project, "clip.old")->playbackMask.size() == 1);
    CHECK(findClip(redone.project, "clip.take") != nullptr);
    CHECK(toJson(redone.project).at("schema_version") == 2);
}

TEST_CASE("take mask, provenance clips, and their assets merge atomically") {
    const Project base = historyFixture();
    const Project punched = punchCandidate(base);
    Project current = base;
    Track* currentTrack = findTrack(current, "track.audio");
    currentTrack->faderDb = -3.0;
    currentTrack->pan = 0.25;

    const auto merged = merge(base, current, punched);
    REQUIRE(merged.ok());
    CHECK(findTrack(merged.project, "track.audio")->faderDb == doctest::Approx(-3.0));
    CHECK(findTrack(merged.project, "track.audio")->pan == doctest::Approx(0.25));
    REQUIRE(findClip(merged.project, "clip.old") != nullptr);
    CHECK(findClip(merged.project, "clip.old")->playbackMask.size() == 1);
    CHECK(findClip(merged.project, "clip.take") != nullptr);
    CHECK(std::any_of(merged.project.assets.begin(), merged.project.assets.end(),
                      [](const Asset& asset) { return asset.id == "asset.take"; }));
    CHECK(toJson(merged.project).at("schema_version") == 2);

    const ChangeSelector maskSelector = makeSelector(ChangeEntity::clip, "clip.old", "playback_mask");
    const auto selected = selectiveMerge(base, base, punched,
                                         {{maskSelector, SelectionDecision::takeCandidate}});
    REQUIRE(selected.ok());
    CHECK(findClip(selected.project, "clip.take") != nullptr);
    CHECK(std::any_of(selected.project.assets.begin(), selected.project.assets.end(),
                      [](const Asset& asset) { return asset.id == "asset.take"; }));

    const ChangeSelector newClipSelector = makeSelector(ChangeEntity::clip, "clip.take", "$entity");
    const auto partial = selectiveMerge(base, base, punched,
        {{maskSelector, SelectionDecision::takeCandidate},
         {newClipSelector, SelectionDecision::keepCurrent}});
    CHECK_FALSE(partial.ok());
    CHECK(hasConflictReason(partial, "partial_audio_take_selection"));
    CHECK(findClip(partial.project, "clip.take") == nullptr);

    const ChangeSelector takeAssetSelector = makeSelector(ChangeEntity::asset, "asset.take", "$entity");
    const auto assetPartial = selectiveMerge(base, base, punched,
        {{maskSelector, SelectionDecision::takeCandidate},
         {takeAssetSelector, SelectionDecision::keepCurrent}});
    CHECK_FALSE(assetPartial.ok());
    CHECK(hasConflictReason(assetPartial, "partial_audio_take_selection"));
    CHECK(findClip(assetPartial.project, "clip.take") == nullptr);

    const auto skipped = selectiveMerge(base, base, punched,
        {{maskSelector, SelectionDecision::keepCurrent}});
    REQUIRE(skipped.ok());
    CHECK(skipped.applied.empty());
    CHECK(findClip(skipped.project, "clip.take") == nullptr);
}

TEST_CASE("mask additions conflict with concurrent source-bound changes but not fader edits") {
    const Project base = historyFixture();
    const Project punched = punchCandidate(base);
    Project sourceChanged = base;
    findClip(sourceChanged, "clip.old")->sourceStartFrame = 10;
    findClip(sourceChanged, "clip.old")->sourceEndFrame = 990;
    const auto stale = merge(base, sourceChanged, punched);
    CHECK_FALSE(stale.ok());
    CHECK(hasConflictReason(stale, "playback_mask_source_boundary_conflict"));
    CHECK(findClip(stale.project, "clip.old")->sourceStartFrame == 10);
    CHECK(findClip(stale.project, "clip.old")->playbackMask.empty());

    Project endpointCandidate = base;
    findClip(endpointCandidate, "clip.old")->sourceEndFrame = 900;
    const auto endpointStale = merge(base, punched, endpointCandidate);
    CHECK_FALSE(endpointStale.ok());
    CHECK(hasConflictReason(endpointStale, "playback_mask_source_boundary_conflict"));
    CHECK(findClip(endpointStale.project, "clip.old")->sourceEndFrame == 1000);
    CHECK(findClip(endpointStale.project, "clip.old")->playbackMask.size() == 1);

    Project faderCandidate = punched;
    findTrack(faderCandidate, "track.audio")->faderDb = -2.0;
    const auto unrelated = selectiveMerge(base, sourceChanged, faderCandidate,
        {{makeSelector(ChangeEntity::track, "track.audio", "fader_db"),
          SelectionDecision::takeCandidate}});
    CHECK(unrelated.ok());
    CHECK(findTrack(unrelated.project, "track.audio")->faderDb == doctest::Approx(-2.0));
    CHECK(findClip(unrelated.project, "clip.old")->playbackMask.empty());
}

TEST_CASE("freeze binding and managed material are dependencies for binding and whole-track restores") {
    const Project base = historyFixture();
    const TrackFreeze freeze = freezeFor();
    Project bindingCandidate = base;
    bindingCandidate.assets.push_back(freezeAsset(freeze));
    findTrack(bindingCandidate, "track.audio")->preFaderFreeze = freeze;
    const auto freezeChanges = diff(base, bindingCandidate);
    const Change* bindingChange = findChange(freezeChanges, ChangeEntity::track,
                                             "track.audio", "pre_fader_freeze");
    REQUIRE(bindingChange != nullptr);
    REQUIRE(bindingChange->after.has_value());
    CHECK(bindingChange->after->is_object());

    const ChangeSelector freezeSelector = makeSelector(ChangeEntity::track, "track.audio", "pre_fader_freeze");
    const auto bindingOnly = selectiveMerge(base, base, bindingCandidate,
        {{freezeSelector, SelectionDecision::takeCandidate}});
    REQUIRE(bindingOnly.ok());
    REQUIRE(findTrack(bindingOnly.project, "track.audio")->preFaderFreeze.has_value());
    CHECK(std::any_of(bindingOnly.project.assets.begin(), bindingOnly.project.assets.end(),
                      [](const Asset& asset) { return asset.id == "asset.freeze"; }));

    const ChangeSelector materialSelector = makeSelector(ChangeEntity::asset, "asset.freeze", "$entity");
    const auto partial = selectiveMerge(base, base, bindingCandidate,
        {{freezeSelector, SelectionDecision::takeCandidate},
         {materialSelector, SelectionDecision::keepCurrent}});
    CHECK_FALSE(partial.ok());
    CHECK(hasConflictReason(partial, "partial_freeze_asset_selection"));
    CHECK_FALSE(findTrack(partial.project, "track.audio")->preFaderFreeze.has_value());

    Project wholeTrackCandidate = base;
    wholeTrackCandidate.tracks.erase(
        std::remove_if(wholeTrackCandidate.tracks.begin(), wholeTrackCandidate.tracks.end(),
                       [](const Track& track) { return track.id == "track.freeze"; }),
        wholeTrackCandidate.tracks.end());
    Track frozenTrack;
    frozenTrack.id = "track.freeze";
    frozenTrack.name = "Frozen";
    frozenTrack.kind = TrackKind::audio;
    frozenTrack.order = 2;
    frozenTrack.outputId = "track.master";
    frozenTrack.preFaderFreeze = freeze;
    wholeTrackCandidate.tracks.push_back(frozenTrack);
    wholeTrackCandidate.assets.push_back(freezeAsset(freeze));

    const ChangeSelector trackSelector = makeSelector(ChangeEntity::track, "track.freeze", "$entity");
    const auto wholeTrackRestore = selectiveMerge(base, base, wholeTrackCandidate,
        {{trackSelector, SelectionDecision::takeCandidate}});
    REQUIRE(wholeTrackRestore.ok());
    REQUIRE(findTrack(wholeTrackRestore.project, "track.freeze") != nullptr);
    CHECK(findTrack(wholeTrackRestore.project, "track.freeze")->preFaderFreeze.has_value());
    CHECK(std::any_of(wholeTrackRestore.project.assets.begin(), wholeTrackRestore.project.assets.end(),
                      [](const Asset& asset) { return asset.id == "asset.freeze"; }));
}

TEST_CASE("multi-source preview carries explicit take IDs and independent edits") {
    const Project base = historyFixture();
    const Project punched = punchCandidate(base);
    Project faderEdit = base;
    findTrack(faderEdit, "track.audio")->faderDb = -6.0;

    const ChangeSelector maskSelector = makeSelector(ChangeEntity::clip, "clip.old", "playback_mask");
    const ChangeSelector faderSelector = makeSelector(ChangeEntity::track, "track.audio", "fader_db");
    const auto preview = mergeContributions(base, {
        MergeContribution{base, punched, {{maskSelector, SelectionDecision::takeCandidate}}},
        MergeContribution{base, faderEdit, {{faderSelector, SelectionDecision::takeCandidate}}},
    });
    REQUIRE(preview.ok());
    CHECK(findClip(preview.project, "clip.take") != nullptr);
    CHECK(findTrack(preview.project, "track.audio")->faderDb == doctest::Approx(-6.0));
    CHECK(findChange(preview.candidateChanges, ChangeEntity::clip, "clip.old", "playback_mask") != nullptr);
    CHECK(findChange(preview.candidateChanges, ChangeEntity::clip, "clip.take", "$entity") != nullptr);
    CHECK(findChange(preview.candidateChanges, ChangeEntity::asset, "asset.take", "$entity") != nullptr);
}

} // namespace
