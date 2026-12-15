#include <divisi/model.hpp>
#include <divisi/timeline_clock.hpp>

#include <doctest/doctest.h>
#include <nlohmann/json.hpp>

#include <cstdint>
#include <limits>
#include <string>
#include <vector>

namespace {

divisi::Project legacyAudioProject() {
    using namespace divisi;
    Project project;
    project.id = "project.codec";
    project.name = "Codec fixture";

    Track audio;
    audio.id = "track.audio";
    audio.name = "Audio";
    audio.kind = TrackKind::audio;
    audio.order = 0;

    Track master;
    master.id = "track.master";
    master.name = "Master";
    master.kind = TrackKind::master;
    master.order = 1;
    project.tracks = {audio, master};

    Asset asset;
    asset.id = "asset.original";
    asset.contentHash = "fixture-original";
    asset.mediaType = "audio/wav";
    asset.uri = "assets/original.wav";
    asset.sampleRate = 48'000;
    asset.channels = 2;
    asset.frames = 1000;
    project.assets.push_back(asset);

    Clip clip;
    clip.id = "clip.original";
    clip.trackId = audio.id;
    clip.assetId = asset.id;
    clip.start = MusicalTime{0};
    clip.length = MusicalTime{4};
    clip.sourceStartFrame = 0;
    clip.sourceEndFrame = asset.frames;
    project.clips.push_back(clip);
    return project;
}

bool maskedAt(const std::vector<divisi::PlaybackWindow>& windows, std::uint64_t frame) {
    for (const auto& window : windows) {
        if (window.startFrame <= frame && frame < window.endFrame) return true;
    }
    return false;
}

} // namespace

TEST_CASE("P3 feature codec keeps supplied legacy snapshots at baseline schema 1") {
    using namespace divisi;
    const auto legacy = R"JSON({
      "id":"legacy.project","name":"Legacy","schema_version":1,"sample_rate":48000,
      "tempo_map":[{"at":{"numerator":0,"denominator":1},"bpm":120.0}],
      "time_signature_map":[{"at":{"numerator":0,"denominator":1},"numerator":4,"denominator":4}],
      "tracks":[],"clips":[],"devices":[],"patterns":[],"assets":[],"outputs":[],
      "automation":[],"modulations":[],"revision_id":"rev.legacy","parent_revision_id":""
    })JSON";
    const Project decoded = decodeProject(legacy);
    CHECK(decoded.schemaVersion == currentSchemaVersion);
    CHECK(snapshotSchemaVersion(decoded) == 1);
    const auto encoded = toJson(decoded);
    CHECK(encoded.at("schema_version") == 1);
    CHECK(encoded.at("clips").empty());
    CHECK(encoded.at("tracks").empty());
    CHECK_FALSE(encoded.contains("playback_mask"));
    CHECK_FALSE(encoded.contains("pre_fader_freeze"));
    CHECK(encodeProject(fromJson(encoded)) == encodeProject(decoded));

    auto withLegacyExtensions = legacyAudioProject();
    withLegacyExtensions.extensions.rawValues["future_project"] = R"({"keep":true})";
    withLegacyExtensions.clips.front().extensions.rawValues["future_clip"] = R"([1,2,3])";
    const auto legacyJson = toJson(withLegacyExtensions);
    CHECK(legacyJson.at("schema_version") == 1);
    CHECK_FALSE(legacyJson.at("clips").front().contains("playback_mask"));
    CHECK_FALSE(legacyJson.at("tracks").front().contains("pre_fader_freeze"));
    const auto roundTrip = fromJson(legacyJson);
    CHECK(roundTrip.extensions.rawValues.at("future_project") == R"({"keep":true})");
    CHECK(roundTrip.clips.front().extensions.rawValues.at("future_clip") == R"([1,2,3])");
}
TEST_CASE("P3 feature codec freezes exact musical anchors and projects local windows across rates and moves") {
    using namespace divisi;
    auto project = legacyAudioProject();
    project.sampleRate = 48'000;
    project.tempoMap = {{MusicalTime{0}, 120.0, {}}, {MusicalTime{4}, 90.0, {}}};
    auto& clip = project.clips.front();
    clip.start = MusicalTime{1, 40'000};
    const auto oldClip = clip;

    auto musical = makeClipPlaybackMask(project, oldClip, "take.musical", {{1, 2}});
    CHECK_FALSE(musical.anchorFrame.has_value());
    CHECK_FALSE(musical.anchorSeconds.empty());
    const TimelineClock originalClock(project);
    const auto originalSeconds = originalClock.seconds_at(oldClip.start);
    REQUIRE(TimelineClock::frame_at_seconds(originalSeconds, 48'000) == 1);
    CHECK(TimelineClock::scale_frame(1, 48'000, 96'000) == 2);
    CHECK(TimelineClock::frame_at_seconds(originalSeconds, 96'000) == 1);
    CHECK(musical.anchorSeconds == makeClipPlaybackMask(project, oldClip, "take.same", {{1, 2}}).anchorSeconds);
    CHECK(projectClipPlaybackMask(musical, 96'000) == std::vector<PlaybackWindow>{{1, 3}});

    auto moved = oldClip;
    moved.start = MusicalTime{12};
    moved.absoluteFrameAnchor = 900'000;
    moved.absoluteDurationFrames = 200'000;
    moved.playbackMask = {musical};
    CHECK(projectClipPlaybackMasks(moved, 96'000) == std::vector<PlaybackWindow>{{1, 3}});
    CHECK(moved.id == oldClip.id);
    CHECK(moved.assetId == oldClip.assetId);
    CHECK(moved.sourceStartFrame == oldClip.sourceStartFrame);
    CHECK(moved.sourceEndFrame == oldClip.sourceEndFrame);

    Clip absolute = oldClip;
    absolute.timebase = ClipTimebase::absolute;
    absolute.absoluteFrameAnchor = 1;
    absolute.absoluteDurationFrames = 500;
    const auto absoluteMask = makeClipPlaybackMask(project, absolute, "take.absolute", {{7, 10}, {12, 13}});
    CHECK(absoluteMask.anchorFrame == 1);
    CHECK(absoluteMask.anchorSeconds.empty());
    const auto at44100 = projectClipPlaybackMask(absoluteMask, 44'100);
    REQUIRE(at44100 == std::vector<PlaybackWindow>{{5, 8}, {10, 11}});
    CHECK_FALSE(maskedAt(at44100, 9)); // the gap is unmasked, so the preserved old source remains audible.

    ClipPlaybackMask repeated = absoluteMask;
    repeated.takeId = "take.repeat";
    repeated.windows = {{9, 12}};
    moved.playbackMask = {absoluteMask, repeated};
    CHECK(projectClipPlaybackMasks(moved, 44'100) == std::vector<PlaybackWindow>{{5, 11}});

    moved.playbackMask = {musical, absoluteMask};
    CHECK(projectClipPlaybackMasks(moved, 96'000) ==
          std::vector<PlaybackWindow>{{1, 3}, {12, 18}, {22, 24}});

    auto project44100 = project;
    project44100.sampleRate = 44'100;
    Clip absolute44100 = project44100.clips.front();
    absolute44100.timebase = ClipTimebase::absolute;
    absolute44100.absoluteFrameAnchor = 1;
    absolute44100.absoluteDurationFrames = 100;
    const auto reverseRate = makeClipPlaybackMask(project44100, absolute44100, "take.reverse", {{6, 9}});
    CHECK(projectClipPlaybackMask(reverseRate, 48'000) == std::vector<PlaybackWindow>{{6, 9}});
    const auto collapsed = projectClipPlaybackMask(absoluteMask, 1);
    CHECK(collapsed.empty()); // each absolute endpoint is rounded independently; true narrow windows may collapse.
    const auto narrow = makeClipPlaybackMask(project, absolute, "take.collapse", {{6, 7}});
    CHECK(projectClipPlaybackMask(narrow, 44'100).empty());
}

TEST_CASE("P3 feature codec round-trips v2 masks and typed freeze bindings exactly") {
    using namespace divisi;
    auto project = legacyAudioProject();
    auto& clip = project.clips.front();
    clip.start = MusicalTime{1, 40'000};
    const auto mask = makeClipPlaybackMask(project, clip, "take.001", {{10, 20}, {25, 30}});
    CHECK(mask.anchorSeconds != "0");
    CHECK(mask.anchorSeconds.find(',') == std::string::npos);
    clip.playbackMask.push_back(mask);

    const std::string pcmHash(64, 'a');
    const std::string depsHash(64, 'b');
    TrackFreeze freeze;
    freeze.schemaVersion = legacyTrackFreezeSchemaVersion;
    freeze.assetId = "asset.freeze";
    freeze.contentHash = pcmHash;
    freeze.sourceRevision = "rev.source";
    freeze.dependencyHash = depsHash;
    freeze.sampleRate = project.sampleRate;
    freeze.seed = 17;
    freeze.programEndFrame = 100;
    freeze.tailFrames = 50;
    freeze.tailTruncated = true;
    project.tracks.front().preFaderFreeze = freeze;
    Asset frozenAsset;
    frozenAsset.id = freeze.assetId;
    frozenAsset.contentHash = pcmHash;
    frozenAsset.mediaType = "audio/wav";
    frozenAsset.uri = "assets/freeze.wav";
    frozenAsset.sampleRate = freeze.sampleRate;
    frozenAsset.channels = 2;
    frozenAsset.frames = freeze.programEndFrame + freeze.tailFrames;
    project.assets.push_back(frozenAsset);

    CHECK(snapshotSchemaVersion(project) == 2);
    const auto json = toJson(project);
    CHECK(json.at("schema_version") == 2);
    CHECK(json.at("clips").front().at("playback_mask").size() == 1);
    CHECK(json.at("tracks").front().at("pre_fader_freeze").at("schema_version") == 1);
    const auto encoded = encodeProject(project);
    const auto decoded = decodeProject(encoded);
    CHECK(decoded.schemaVersion == currentSchemaVersion);
    CHECK(decoded.clips.front().playbackMask.front() == mask);
    REQUIRE(decoded.tracks.front().preFaderFreeze.has_value());
    CHECK(*decoded.tracks.front().preFaderFreeze == freeze);
    CHECK(encodeProject(decoded) == encoded);

    // Repeated groups union; absent windows are not implicitly punched.
    auto second = mask;
    second.takeId = "take.002";
    second.windows = {{18, 22}};
    auto clipGroups = decoded.clips.front();
    clipGroups.playbackMask.push_back(second);
    CHECK(projectClipPlaybackMasks(clipGroups, 48'000) == std::vector<PlaybackWindow>{{9, 21}, {24, 29}});
    CHECK_FALSE(maskedAt(projectClipPlaybackMasks(clipGroups, 48'000), 23));
}

TEST_CASE("P3 feature codec rejects schema downgrades, unknown children, wraps and unbounded windows") {
    using namespace divisi;
    auto project = legacyAudioProject();
    project.clips.front().playbackMask.push_back(
        makeClipPlaybackMask(project, project.clips.front(), "take.malformed", {{1, 3}}));
    const auto valid = toJson(project);
    CHECK(valid.at("schema_version") == 2);

    auto downgrade = valid;
    downgrade["schema_version"] = 1;
    CHECK_THROWS_AS((static_cast<void>(fromJson(downgrade))), ModelError);
    auto unsupported = valid;
    unsupported["schema_version"] = 3;
    CHECK_THROWS_AS((static_cast<void>(fromJson(unsupported))), ModelError);
    auto nonInteger = valid;
    nonInteger["schema_version"] = 2.0;
    CHECK_THROWS_AS((static_cast<void>(fromJson(nonInteger))), ModelError);
    auto upgradeWithoutFeature = toJson(legacyAudioProject());
    upgradeWithoutFeature["schema_version"] = 2;
    CHECK_THROWS_AS((static_cast<void>(fromJson(upgradeWithoutFeature))), ModelError);

    auto badChildVersion = valid;
    badChildVersion["clips"][0]["playback_mask"][0]["schema_version"] = 2;
    CHECK_THROWS_AS((static_cast<void>(fromJson(badChildVersion))), ModelError);
    auto badChildData = valid;
    badChildData["clips"][0]["playback_mask"][0]["private_path"] = "/tmp/hidden.wav";
    CHECK_THROWS_AS((static_cast<void>(fromJson(badChildData))), ModelError);
    auto negativeFrame = valid;
    negativeFrame["clips"][0]["playback_mask"][0]["windows"][0]["start_frame"] = -1;
    CHECK_THROWS_AS((static_cast<void>(fromJson(negativeFrame))), ModelError);
    auto overlappingWindows = valid;
    auto overlapWindow = overlappingWindows["clips"][0]["playback_mask"][0]["windows"][0];
    overlapWindow["start_frame"] = 2;
    overlapWindow["end_frame"] = 4;
    overlappingWindows["clips"][0]["playback_mask"][0]["windows"].push_back(overlapWindow);
    CHECK_THROWS_AS((static_cast<void>(fromJson(overlappingWindows))), ModelError);
    auto unboundedFrame = valid;
    unboundedFrame["clips"][0]["playback_mask"][0]["windows"][0]["end_frame"] = maxPlaybackMaskFrame + 1;
    CHECK_THROWS_AS((static_cast<void>(fromJson(unboundedFrame))), ModelError);
    auto missingAnchor = valid;
    missingAnchor["clips"][0]["playback_mask"][0].erase("anchor_seconds");
    CHECK_THROWS_AS((static_cast<void>(fromJson(missingAnchor))), ModelError);
    auto malformedSeconds = valid;
    malformedSeconds["clips"][0]["playback_mask"][0]["anchor_seconds"] = "0,5";
    CHECK_THROWS_AS((static_cast<void>(fromJson(malformedSeconds))), ModelError);
    auto bothAnchors = valid;
    bothAnchors["clips"][0]["playback_mask"][0]["anchor_frame"] = 0;
    CHECK_THROWS_AS((static_cast<void>(fromJson(bothAnchors))), ModelError);
    auto tooManyWindows = valid;
    const auto window = tooManyWindows["clips"][0]["playback_mask"][0]["windows"][0];
    for (std::size_t i = 0; i < maxPlaybackMaskWindowsPerClip; ++i) {
        tooManyWindows["clips"][0]["playback_mask"][0]["windows"].push_back(window);
    }
    CHECK_THROWS_AS((static_cast<void>(fromJson(tooManyWindows))), ModelError);
    auto tooManyGroups = valid;
    const auto group = tooManyGroups["clips"][0]["playback_mask"][0];
    for (std::size_t i = 0; i < maxPlaybackMaskGroupsPerClip; ++i) {
        tooManyGroups["clips"][0]["playback_mask"].push_back(group);
    }
    CHECK_THROWS_AS((static_cast<void>(fromJson(tooManyGroups))), ModelError);
}

TEST_CASE("P3 feature codec rejects malformed freeze versions, missing fields and oversized lengths") {
    using namespace divisi;
    auto project = legacyAudioProject();
    const std::string pcmHash(64, 'a');
    TrackFreeze freeze;
    freeze.assetId = "asset.freeze";
    freeze.contentHash = pcmHash;
    freeze.sourceRevision = "rev.source";
    freeze.dependencyHash = std::string(64, 'b');
    freeze.sampleRate = 48'000;
    freeze.programEndFrame = 100;
    freeze.tailFrames = 50;
    project.tracks.front().preFaderFreeze = freeze;
    Asset frozen;
    frozen.id = freeze.assetId;
    frozen.contentHash = pcmHash;
    frozen.mediaType = "audio/wav";
    frozen.uri = "assets/freeze.wav";
    frozen.sampleRate = 48'000;
    frozen.channels = 2;
    frozen.frames = 150;
    project.assets.push_back(frozen);
    const auto valid = toJson(project);

    auto currentBindingVersion = valid;
    currentBindingVersion["tracks"][0]["pre_fader_freeze"]["schema_version"] =
        currentTrackFreezeSchemaVersion;
    CHECK(currentBindingVersion["schema_version"] == valid["schema_version"]);
    const Project decodedCurrentBinding = fromJson(currentBindingVersion);
    REQUIRE(decodedCurrentBinding.tracks.front().preFaderFreeze.has_value());
    CHECK(decodedCurrentBinding.tracks.front().preFaderFreeze->schemaVersion ==
          currentTrackFreezeSchemaVersion);
    CHECK(toJson(decodedCurrentBinding).at("tracks").front()
              .at("pre_fader_freeze").at("schema_version") ==
          currentTrackFreezeSchemaVersion);
    auto unsupportedVersion = valid;
    unsupportedVersion["tracks"][0]["pre_fader_freeze"]["schema_version"] =
        currentTrackFreezeSchemaVersion + 1U;
    CHECK_THROWS_AS((static_cast<void>(fromJson(unsupportedVersion))), ModelError);
    auto missing = valid;
    missing["tracks"][0]["pre_fader_freeze"].erase("dependency_hash");
    CHECK_THROWS_AS((static_cast<void>(fromJson(missing))), ModelError);
    auto overflow = valid;
    overflow["tracks"][0]["pre_fader_freeze"]["program_end_frame"] = std::numeric_limits<std::uint64_t>::max();
    CHECK_THROWS_AS((static_cast<void>(fromJson(overflow))), ModelError);
    auto downgrade = valid;
    downgrade["schema_version"] = 1;
    CHECK_THROWS_AS((static_cast<void>(fromJson(downgrade))), ModelError);
}
