#include <divisi/commands.hpp>
#include <divisi/engine.hpp>
#include <divisi/history.hpp>
#include <divisi/session.hpp>
#include <divisi/timeline_clock.hpp>

#include <doctest/doctest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {
using Json = nlohmann::json;
using namespace divisi;

Json qnTime(std::int64_t numerator, std::int64_t denominator = 1) {
    return {{"numerator", numerator}, {"denominator", denominator}};
}

Project fixture(std::uint32_t sampleRate = 44'100) {
    Project project;
    project.id = "p3.time.ops";
    project.name = "P3 timing fixture";
    project.sampleRate = sampleRate;

    Track track;
    track.id = "track.p3";
    track.name = "P3";
    track.kind = TrackKind::instrument;
    track.order = 0;
    track.outputId = "track.master";
    Track master;
    master.id = "track.master";
    master.name = "Master";
    master.kind = TrackKind::master;
    master.order = 1;
    project.tracks = {track, master};

    Pattern pattern;
    pattern.id = "pattern.p3";
    pattern.name = "P3";
    Note note;
    note.id = "note.p3";
    note.start = MusicalTime{0};
    note.length = MusicalTime{1};
    note.pitch = 60;
    pattern.notes.push_back(note);
    project.patterns.push_back(pattern);
    Clip clip;
    clip.id = "clip.p3";
    clip.trackId = track.id;
    clip.start = MusicalTime{0};
    clip.length = MusicalTime{4};
    clip.patternId = pattern.id;
    project.clips.push_back(clip);
    return project;
}

struct ScratchRoot {
    std::filesystem::path path = std::filesystem::temp_directory_path() /
        ("divisi-p3-time-" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()) + ".divisi");
    ~ScratchRoot() { std::error_code ignored; std::filesystem::remove_all(path, ignored); }
};

Json rpc(Session& session, std::string_view method, Json params,
         const ClientContext& client, std::string id) {
    return session.dispatch({{"jsonrpc", "2.0"}, {"id", std::move(id)},
                             {"method", method}, {"params", std::move(params)}}, client);
}

std::string commitOps(Session& session, const ClientContext& client,
                      const std::string& branch, const std::string& base,
                      Json ops, const std::string& key) {
    const auto edited = rpc(session, "edit", {
        {"branch", branch}, {"base_revision", base}, {"idempotency_key", key + ".edit"},
        {"label", key}, {"ops", std::move(ops)},
    }, client, key + ".edit.request");
    if (!edited.contains("result")) return {};
    const auto tx = edited.at("result").at("transaction_id").get<std::string>();
    const auto committed = rpc(session, "commit", {
        {"branch", branch}, {"transaction_id", tx}, {"expected_head", base},
        {"idempotency_key", key + ".commit"},
    }, client, key + ".commit.request");
    if (!committed.contains("result")) return {};
    return committed.at("result").at("revision").get<std::string>();
}

bool hasEntity(const Json& changes, std::string_view entity) {
    for (const auto& change : changes)
        if (change.at("selector").value("entity", std::string{}) == entity) return true;
    return false;
}

} // namespace

TEST_CASE("P3 time ops: meter and tempo points edit independently without losing source mapping") {
    Project project = fixture();
    project.tempoMap = {{MusicalTime{0}, 120.0, {}}, {MusicalTime{4}, 90.0, {}}};
    project.tempoMap[0].extensions.rawValues["tempo.vendor"] = "true";
    project.tempoMap[1].extensions.rawValues["tempo.vendor"] = "false";
    project.timeSignatureMap = {
        {MusicalTime{0}, 4, 4, {}},
        {MusicalTime{4}, 3, 4, {}},
    };
    project.timeSignatureMap[0].extensions.rawValues["meter.vendor"] = "true";
    project.timeSignatureMap[1].extensions.rawValues["meter.vendor"] = "false";

    const auto edited = applyOperations(project, Json::array({
        {{"op", "tempo.set"}, {"bpm", 118.0}},
        {{"op", "tempo.point.update"}, {"at", qnTime(4)}, {"bpm", 88.0}},
        {{"op", "tempo.point.add"}, {"at", qnTime(7)}, {"value", 140.0}},
        {{"op", "time_signature.set"}, {"numerator", 5}, {"denominator", 8}},
        {{"op", "time_signature.point.update"}, {"at", qnTime(4)}, {"numerator", 7}, {"denominator", 8}},
        {{"op", "time_signature.point.add"}, {"at", qnTime(7)}, {"numerator", 3}, {"denominator", 4}},
    }));
    REQUIRE(edited.ok());
    REQUIRE(edited.candidate->tempoMap.size() == 3);
    REQUIRE(edited.candidate->timeSignatureMap.size() == 3);
    CHECK(edited.candidate->tempoMap[0].bpm == doctest::Approx(118.0));
    CHECK(edited.candidate->tempoMap[1].bpm == doctest::Approx(88.0));
    CHECK(edited.candidate->tempoMap[2].bpm == doctest::Approx(140.0));
    CHECK(edited.candidate->tempoMap[0].extensions.rawValues.at("tempo.vendor") == "true");
    CHECK(edited.candidate->tempoMap[1].extensions.rawValues.at("tempo.vendor") == "false");
    CHECK(edited.candidate->timeSignatureMap[0].numerator == 5);
    CHECK(edited.candidate->timeSignatureMap[0].denominator == 8);
    CHECK(edited.candidate->timeSignatureMap[1].numerator == 7);
    CHECK(edited.candidate->timeSignatureMap[1].denominator == 8);
    CHECK(edited.candidate->timeSignatureMap[0].extensions.rawValues.at("meter.vendor") == "true");
    CHECK(edited.candidate->timeSignatureMap[1].extensions.rawValues.at("meter.vendor") == "false");

    const auto removed = applyOperations(*edited.candidate, Json::array({
        {{"op", "tempo.point.remove"}, {"at", qnTime(7)}},
        {{"op", "time_signature.point.remove"}, {"at", qnTime(7)}},
    }));
    REQUIRE(removed.ok());
    CHECK(removed.candidate->tempoMap.size() == 2);
    CHECK(removed.candidate->timeSignatureMap.size() == 2);
    CHECK_FALSE(applyOperations(project, Json::array({
        {{"op", "tempo.point.remove"}, {"at", qnTime(0)}}
    })).ok());
    CHECK_FALSE(applyOperations(project, Json::array({
        {{"op", "time_signature.point.remove"}, {"at", qnTime(0)}}
    })).ok());
}

TEST_CASE("P3 time ops: edit bounds reject malformed maps while old readable values survive unrelated edits") {
    Project old = fixture();
    old.tempoMap.front().bpm = 9.0;
    old.timeSignatureMap.front().numerator = 300;
    old.timeSignatureMap.front().denominator = 3;
    REQUIRE(validate(old).ok());

    const auto preserved = applyOperations(old, Json::array({
        {{"op", "tempo.point.add"}, {"at", qnTime(2)}, {"bpm", 90.0}},
        {{"op", "time_signature.point.add"}, {"at", qnTime(2)}, {"numerator", 5}, {"denominator", 4}},
    }));
    REQUIRE(preserved.ok());
    CHECK(preserved.candidate->tempoMap.front().bpm == doctest::Approx(9.0));
    CHECK(preserved.candidate->timeSignatureMap.front().numerator == 300);
    CHECK(preserved.candidate->timeSignatureMap.front().denominator == 3);
    CHECK(validate(*preserved.candidate).ok());

    const auto badTempo = applyOperations(old, Json::array({
        {{"op", "tempo.point.update"}, {"at", qnTime(0)}, {"bpm", 1001.0}},
    }));
    CHECK_FALSE(badTempo.ok());
    REQUIRE(!badTempo.issues.empty());
    CHECK(badTempo.issues.front().code == "out_of_range");
    const auto badMeter = applyOperations(old, Json::array({
        {{"op", "time_signature.set"}, {"numerator", 4}, {"denominator", 3}},
    }));
    CHECK_FALSE(badMeter.ok());
    REQUIRE(!badMeter.issues.empty());
    CHECK(badMeter.issues.front().code == "out_of_range");
    const auto unexpected = applyOperations(old, Json::array({
        {{"op", "time_signature.set"}, {"numerator", 4}, {"denominator", 4}, {"overwrite_map", true}},
    }));
    CHECK_FALSE(unexpected.ok());
    REQUIRE(!unexpected.issues.empty());
    CHECK(unexpected.issues.front().code == "unexpected_field");
}

TEST_CASE("P3 time ops: edited meter denominators are powers of two while legacy maps remain readable") {
    Project legacy = fixture();
    legacy.timeSignatureMap.front().numerator = 300;
    legacy.timeSignatureMap.front().denominator = 3;
    CHECK(validate(legacy).ok());

    const auto invalidSet = applyOperations(fixture(), Json::array({
        {{"op", "time_signature.set"}, {"numerator", 4}, {"denominator", 3}},
    }));
    REQUIRE_FALSE(invalidSet.ok());
    CHECK(invalidSet.issues.front().code == "out_of_range");
    const auto invalidAdd = applyOperations(fixture(), Json::array({
        {{"op", "time_signature.point.add"}, {"at", qnTime(2)}, {"numerator", 4}, {"denominator", 6}},
    }));
    REQUIRE_FALSE(invalidAdd.ok());
    CHECK(invalidAdd.issues.front().code == "out_of_range");
    const auto invalidUpdate = applyOperations(fixture(), Json::array({
        {{"op", "time_signature.point.update"}, {"at", qnTime(0)}, {"numerator", 4}, {"denominator", 12}},
    }));
    REQUIRE_FALSE(invalidUpdate.ok());
    CHECK(invalidUpdate.issues.front().code == "out_of_range");

    const auto valid = applyOperations(fixture(), Json::array({
        {{"op", "time_signature.set"}, {"numerator", 3}, {"denominator", 2}},
        {{"op", "time_signature.point.add"}, {"at", qnTime(2)}, {"numerator", 5}, {"denominator", 8}},
        {{"op", "time_signature.point.update"}, {"at", qnTime(0)}, {"numerator", 7}, {"denominator", 16}},
    }));
    REQUIRE(valid.ok());
    CHECK(valid.candidate->timeSignatureMap.front().denominator == 16);
    CHECK(valid.candidate->timeSignatureMap.back().denominator == 8);
}

TEST_CASE("P3 time ops: reject timing-map boundaries that collapse to the same project frame") {
    const auto collapsedTempo = applyOperations(fixture(48'000), Json::array({
        {{"op", "tempo.point.add"}, {"at", qnTime(1, 1'000'000)}, {"bpm", 90.0}},
    }));
    CHECK_FALSE(collapsedTempo.ok());
    REQUIRE(!collapsedTempo.issues.empty());
    CHECK(collapsedTempo.issues.front().code == "unrepresentable_timeline_boundary");

    const auto collapsedMeter = applyOperations(fixture(48'000), Json::array({
        {{"op", "time_signature.point.add"}, {"at", qnTime(1, 1'000'000)},
         {"numerator", 3}, {"denominator", 4}},
    }));
    CHECK_FALSE(collapsedMeter.ok());
    REQUIRE(!collapsedMeter.issues.empty());
    CHECK(collapsedMeter.issues.front().code == "unrepresentable_timeline_boundary");
}

TEST_CASE("P3 time ops: independent map points merge without map replacement conflicts") {
    const Project base = fixture();
    const auto ours = applyOperations(base, Json::array({
        {{"op", "tempo.point.add"}, {"at", qnTime(4)}, {"bpm", 96.0}},
        {{"op", "time_signature.point.add"}, {"at", qnTime(3)}, {"numerator", 3}, {"denominator", 4}},
    }));
    const auto theirs = applyOperations(base, Json::array({
        {{"op", "tempo.point.add"}, {"at", qnTime(8)}, {"bpm", 132.0}},
        {{"op", "time_signature.point.add"}, {"at", qnTime(6)}, {"numerator", 7}, {"denominator", 8}},
    }));
    REQUIRE(ours.ok());
    REQUIRE(theirs.ok());

    const auto merged = history::merge(base, *ours.candidate, *theirs.candidate);
    REQUIRE(merged.ok());
    REQUIRE(merged.project.tempoMap.size() == 3);
    REQUIRE(merged.project.timeSignatureMap.size() == 3);
    CHECK(merged.project.tempoMap[1].at == MusicalTime{4});
    CHECK(merged.project.tempoMap[2].bpm == doctest::Approx(132.0));
    CHECK(merged.project.timeSignatureMap[1].at == MusicalTime{3});
    CHECK(merged.project.timeSignatureMap[2].denominator == 8);
}


TEST_CASE("P3 time ops: shortened meter bars and 44.1 kHz frame mapping use absolute endpoints") {
    Project project = fixture(44'100);
    project.tempoMap = {{MusicalTime{0}, 120.0, {}}, {MusicalTime{4}, 90.0, {}},
                        {MusicalTime{7}, 150.0, {}}};
    const auto meter = applyOperations(project, Json::array({
        {{"op", "time_signature.point.add"}, {"at", qnTime(3)}, {"numerator", 3}, {"denominator", 4}},
    }));
    REQUIRE(meter.ok());
    const TimelineClock clock(*meter.candidate, 0);
    CHECK(clock.frame_at(MusicalTime{3}) == 66'150);
    CHECK(clock.frame_at(MusicalTime{8}) == 194'040);
    const auto changedBar = clock.bar_at_qn(3.0L);
    CHECK(changedBar.bar == 2);
    CHECK(changedBar.barStart == doctest::Approx(3.0L));
    CHECK(changedBar.barEnd == doctest::Approx(6.0L));

    Project absolute = fixture(44'100);
    absolute.tempoMap = {{MusicalTime{0}, 120.0, {}}, {MusicalTime{4}, 90.0, {}}};
    const TimelineClock absoluteClock(absolute, 0);
    auto& source = absolute.clips.front();
    source.timebase = ClipTimebase::absolute;
    source.start = MusicalTime{99}; // deliberately stale QN fields
    source.length = MusicalTime{1, 4};
    source.absoluteFrameAnchor = absoluteClock.frame_at(MusicalTime{2});
    source.absoluteDurationFrames = absoluteClock.frame_at(MusicalTime{4}) - source.absoluteFrameAnchor;

    const auto duplicated = applyOperations(absolute, Json::array({
        {{"op", "clip.duplicate"}, {"clip_id", "clip.p3"}, {"id", "clip.next"}, {"scope", "shared"}},
    }));
    REQUIRE(duplicated.ok());
    const auto* next = findClip(*duplicated.candidate, "clip.next");
    REQUIRE(next != nullptr);
    CHECK(next->absoluteFrameAnchor == absoluteClock.frame_at(MusicalTime{4}));
    CHECK(next->start == MusicalTime{4});

    const auto moved = applyOperations(*duplicated.candidate, Json::array({
        {{"op", "clip.move"}, {"clip_id", "clip.next"}, {"start", qnTime(6)}},
    }));
    REQUIRE(moved.ok());
    const auto* movedClip = findClip(*moved.candidate, "clip.next");
    REQUIRE(movedClip != nullptr);
    CHECK(movedClip->absoluteFrameAnchor == absoluteClock.frame_at(MusicalTime{6}));
    CHECK(movedClip->start == MusicalTime{6});
    const MusicalTime expectedDuration{3, 2};
    CHECK(movedClip->length == expectedDuration);
    CHECK(movedClip->absoluteDurationFrames == source.absoluteDurationFrames);
}

TEST_CASE("P3 time ops: absolute resize updates frames and preserves fixed-duration moves") {
    Project project = fixture(44'100);
    project.tempoMap = {{MusicalTime{0}, 120.0, {}}, {MusicalTime{4}, 90.0, {}}};
    const TimelineClock clock(project);
    Clip& source = project.clips.front();
    source.timebase = ClipTimebase::absolute;
    source.absoluteFrameAnchor = clock.frame_at(MusicalTime{3}) + 17;
    source.absoluteDurationFrames = 80'000;
    source.start = MusicalTime{99};
    source.length = MusicalTime{1, 4};

    const auto touched = applyOperations(project, Json::array({
        {{"op", "clip.update"}, {"clip_id", source.id}, {"fields", {{"gain", 0.5}}}},
    }));
    REQUIRE(touched.ok());
    const auto* synced = findClip(*touched.candidate, source.id);
    REQUIRE(synced != nullptr);
    CHECK(synced->absoluteFrameAnchor == source.absoluteFrameAnchor);
    CHECK(synced->absoluteDurationFrames == source.absoluteDurationFrames);
    CHECK(synced->start == source.start);
    CHECK(synced->length == source.length);

    const auto resized = applyOperations(*touched.candidate, Json::array({
        {{"op", "clip.resize"}, {"clip_id", source.id}, {"length", qnTime(2)}},
    }));
    REQUIRE(resized.ok());
    const auto* resizedClip = findClip(*resized.candidate, source.id);
    REQUIRE(resizedClip != nullptr);
    const auto exactStart = *clock.time_at_frame(source.absoluteFrameAnchor);
    const auto expectedEnd = clock.frame_at(exactStart + MusicalTime{2});
    CHECK(resizedClip->absoluteFrameAnchor == source.absoluteFrameAnchor);
    CHECK(resizedClip->absoluteDurationFrames == expectedEnd - source.absoluteFrameAnchor);
    const auto changes = history::diff(*touched.candidate, *resized.candidate);
    CHECK(std::any_of(changes.begin(), changes.end(), [](const history::Change& change) {
        return change.selector.entity == history::ChangeEntity::clip &&
               change.selector.field == "absolute_duration_frames";
    }));
    CHECK(std::none_of(changes.begin(), changes.end(), [](const history::Change& change) {
        return change.selector.entity == history::ChangeEntity::clip &&
               (change.selector.field == "start" || change.selector.field == "length");
    }));

    const auto moved = applyOperations(*resized.candidate, Json::array({
        {{"op", "clip.move"}, {"clip_id", source.id}, {"start", qnTime(6)}},
    }));
    REQUIRE(moved.ok());
    CHECK(findClip(*moved.candidate, source.id)->absoluteFrameAnchor == clock.frame_at(MusicalTime{6}));
    CHECK(findClip(*moved.candidate, source.id)->absoluteDurationFrames ==
          resizedClip->absoluteDurationFrames);
}

TEST_CASE("P3 time ops: imported absolute display times derive from frames and tempo") {
    Project project = fixture(44'100);
    project.tempoMap = {{MusicalTime{0}, 120.0, {}}, {MusicalTime{4}, 90.0, {}}};
    auto& source = project.clips.front();
    source.timebase = ClipTimebase::absolute;
    source.absoluteFrameAnchor = TimelineClock(project).frame_at(MusicalTime{3}) + 13;
    source.absoluteDurationFrames = 19'337;
    source.start = MusicalTime{80};
    source.length = MusicalTime{1, 8};

    const auto imported = fromJson(toJson(project));
    const auto* clip = findClip(imported, source.id);
    REQUIRE(clip != nullptr);
    const TimelineClock clock(imported);
    const auto start = clock.time_at_frame(source.absoluteFrameAnchor);
    const auto end = clock.time_at_frame(source.absoluteFrameAnchor +
                                         source.absoluteDurationFrames);
    REQUIRE(start.has_value());
    REQUIRE(end.has_value());
    CHECK(clip->start == *start);
    CHECK(clip->length == *end - *start);
}

TEST_CASE("P3 time ops: clip update and creation share frame-first, exact musical conversion") {
    Project project = fixture(44'100);
    project.tempoMap = {{MusicalTime{0}, 120.0, {}}, {MusicalTime{4}, 90.0, {}}};
    const TimelineClock clock(project);
    Clip& source = project.clips.front();
    source.timebase = ClipTimebase::absolute;
    source.absoluteFrameAnchor = clock.frame_at(MusicalTime{3}) + 13;
    source.absoluteDurationFrames = 19'337;
    source.start = MusicalTime{80};
    source.length = MusicalTime{1, 8};

    const auto frameAnchor = clock.frame_at(MusicalTime{5}) + 7;
    const std::uint64_t frameDuration = 55'555;
    const auto frameUpdate = applyOperations(project, Json::array({
        {{"op", "clip.update"}, {"clip_id", source.id},
         {"fields", {{"absolute_frame_anchor", frameAnchor},
                     {"absolute_duration_frames", frameDuration},
                     {"start", qnTime(99)}, {"length", qnTime(1, 4)}}}},
    }));
    REQUIRE(frameUpdate.ok());
    const auto* frameDriven = findClip(*frameUpdate.candidate, source.id);
    REQUIRE(frameDriven != nullptr);
    CHECK(frameDriven->absoluteFrameAnchor == frameAnchor);
    CHECK(frameDriven->absoluteDurationFrames == frameDuration);
    CHECK(frameDriven->start == *clock.time_at_frame(frameAnchor));

    const MusicalTime musicalStart{385'877, 110'250}; // 0.4 frame above QN 3.5 at 44.1 kHz.
    const MusicalTime musicalLength{1};
    const auto musicalAnchor = clock.frame_at(musicalStart);
    const auto musicalEnd = clock.frame_at(musicalStart + musicalLength);
    REQUIRE(musicalEnd > clock.frame_at(*clock.time_at_frame(musicalAnchor) + musicalLength));
    const auto musicalUpdate = applyOperations(*frameUpdate.candidate, Json::array({
        {{"op", "clip.update"}, {"clip_id", source.id},
         {"fields", {{"start", qnTime(musicalStart.numerator, musicalStart.denominator)},
                     {"length", qnTime(1)}}}},
    }));
    REQUIRE(musicalUpdate.ok());
    const auto* updated = findClip(*musicalUpdate.candidate, source.id);
    REQUIRE(updated != nullptr);
    CHECK(updated->absoluteFrameAnchor == musicalAnchor);
    CHECK(updated->absoluteDurationFrames == musicalEnd - musicalAnchor);
    CHECK(updated->length == *clock.time_at_frame(musicalEnd) -
                             *clock.time_at_frame(musicalAnchor));

    const auto created = applyOperations(project, Json::array({
        {{"op", "clip.create"}, {"clip", {
            {"id", "clip.absolute.frames"}, {"track_id", "track.p3"},
            {"pattern_id", "pattern.p3"}, {"timebase", "absolute"},
            {"start", qnTime(99)}, {"length", qnTime(1, 4)},
            {"absolute_frame_anchor", frameAnchor},
            {"absolute_duration_frames", frameDuration}}}},
        {{"op", "clip.create"}, {"clip", {
            {"id", "clip.absolute.musical"}, {"track_id", "track.p3"},
            {"pattern_id", "pattern.p3"}, {"timebase", "absolute"},
            {"start", qnTime(musicalStart.numerator, musicalStart.denominator)},
            {"length", qnTime(1)}}}},
    }));
    REQUIRE(created.ok());
    const auto* frameCreated = findClip(*created.candidate, "clip.absolute.frames");
    const auto* musicalCreated = findClip(*created.candidate, "clip.absolute.musical");
    REQUIRE(frameCreated != nullptr);
    REQUIRE(musicalCreated != nullptr);
    CHECK(frameCreated->absoluteFrameAnchor == frameAnchor);
    CHECK(frameCreated->absoluteDurationFrames == frameDuration);
    CHECK(musicalCreated->absoluteFrameAnchor == musicalAnchor);
    CHECK(musicalCreated->absoluteDurationFrames == musicalEnd - musicalAnchor);
}

TEST_CASE("P3 time ops: timebase conversion and invalid absolute intervals remain atomic") {
    Project project = fixture(44'100);
    project.tempoMap = {{MusicalTime{0}, 120.0, {}}, {MusicalTime{4}, 90.0, {}}};
    const auto absolute = applyOperations(project, Json::array({
        {{"op", "clip.update"}, {"clip_id", "clip.p3"},
         {"fields", {{"timebase", "absolute"}}}},
    }));
    REQUIRE(absolute.ok());
    const auto* clip = findClip(*absolute.candidate, "clip.p3");
    REQUIRE(clip != nullptr);
    const TimelineClock clock(*absolute.candidate);
    CHECK(clip->absoluteFrameAnchor == clock.frame_at(MusicalTime{0}));
    CHECK(clip->absoluteDurationFrames == clock.frame_at(MusicalTime{4}));

    const MusicalTime requestedMusicalStart{385'877, 110'250};
    const auto musical = applyOperations(*absolute.candidate, Json::array({
        {{"op", "clip.update"}, {"clip_id", "clip.p3"},
         {"fields", {{"timebase", "musical"},
                     {"start", qnTime(requestedMusicalStart.numerator,
                                      requestedMusicalStart.denominator)},
                     {"length", qnTime(1)}, {"absolute_frame_anchor", 0},
                     {"absolute_duration_frames", 0}}}},
    }));
    REQUIRE(musical.ok());
    const auto* converted = findClip(*musical.candidate, "clip.p3");
    REQUIRE(converted != nullptr);
    CHECK(converted->start == requestedMusicalStart);
    CHECK(converted->length == MusicalTime{1});
    CHECK(converted->absoluteFrameAnchor == 0);
    CHECK(converted->absoluteDurationFrames == 0);

    const auto invalid = applyOperations(*absolute.candidate, Json::array({
        {{"op", "clip.resize"}, {"clip_id", "clip.p3"}, {"length", qnTime(2)}},
        {{"op", "clip.update"}, {"clip_id", "clip.p3"},
         {"fields", {{"absolute_frame_anchor", std::numeric_limits<std::uint64_t>::max() - 2},
                     {"absolute_duration_frames", 3}}}},
    }));
    CHECK_FALSE(invalid.ok());
    CHECK_FALSE(invalid.candidate.has_value());
    REQUIRE(!invalid.issues.empty());
    CHECK(invalid.issues.front().code == "absolute_frame_overflow");
    const auto zero = applyOperations(*absolute.candidate, Json::array({
        {{"op", "clip.update"}, {"clip_id", "clip.p3"},
         {"fields", {{"absolute_duration_frames", 0}}}},
    }));
    CHECK_FALSE(zero.ok());
    REQUIRE(!zero.issues.empty());
    CHECK(zero.issues.front().code == "invalid_absolute_duration");
    const auto subframe = applyOperations(*absolute.candidate, Json::array({
        {{"op", "clip.resize"}, {"clip_id", "clip.p3"},
         {"length", qnTime(1, 1'000'000)}},
    }));
    CHECK_FALSE(subframe.ok());
    REQUIRE(!subframe.issues.empty());
    CHECK(subframe.issues.front().code == "invalid_duration");
}

TEST_CASE("P3 time ops: absolute audio resize changes the rendered half-open endpoint") {
    Project project = fixture(44'100);
    project.tempoMap = {{MusicalTime{0}, 120.0, {}}, {MusicalTime{4}, 90.0, {}}};
    findTrack(project, "track.p3")->kind = TrackKind::audio;
    Asset asset;
    asset.id = "asset.absolute.resize";
    asset.contentHash = "unit-test";
    asset.mediaType = "audio/wav";
    asset.uri = "memory:absolute-resize";
    asset.sampleRate = 44'100;
    asset.channels = 2;
    asset.frames = 32'000;
    project.assets.push_back(asset);
    Clip& clip = project.clips.front();
    clip.timebase = ClipTimebase::absolute;
    clip.patternId.clear();
    clip.assetId = asset.id;
    clip.sourceEndFrame = asset.frames;
    clip.absoluteFrameAnchor = TimelineClock(project).frame_at(MusicalTime{7, 2});
    clip.absoluteDurationFrames = 10'000;

    const auto resized = applyOperations(project, Json::array({
        {{"op", "clip.resize"}, {"clip_id", clip.id}, {"length", qnTime(1)}},
    }));
    REQUIRE(resized.ok());
    const auto* updated = findClip(*resized.candidate, clip.id);
    REQUIRE(updated != nullptr);
    const TimelineClock clock(*resized.candidate);
    const auto startFrame = updated->absoluteFrameAnchor;
    const auto endFrame = startFrame + updated->absoluteDurationFrames;
    CHECK(endFrame == clock.frame_at(MusicalTime{9, 2}));

    std::array<Stereo, 32'000> samples{};
    samples.fill({0.25F, 0.25F});
    const AudioAssetView view{asset.id, samples.data(), samples.size(), asset.sampleRate};
    EngineCompileOptions options;
    options.assets = std::span<const AudioAssetView>(&view, 1);
    EngineConfig config;
    config.sampleRate = 44'100.0;
    config.maxFrames = 512;
    auto engine = Engine::compile(*resized.candidate, config, options);
    REQUIRE(engine != nullptr);
    std::vector<Stereo> output(static_cast<std::size_t>(endFrame + 1));
    std::array<float, 512> left{}, right{};
    std::uint64_t written = 0;
    while (written < output.size()) {
        const auto count = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(left.size(), output.size() - written));
        REQUIRE(engine->render(left.data(), right.data(), count));
        for (std::uint32_t i = 0; i < count; ++i)
            output[static_cast<std::size_t>(written + i)] = {left[i], right[i]};
        written += count;
    }
    CHECK(output[static_cast<std::size_t>(startFrame - 1)].l == 0.0F);
    CHECK(output[static_cast<std::size_t>(startFrame)].l == doctest::Approx(0.25F));
    CHECK(output[static_cast<std::size_t>(endFrame - 1)].l == doctest::Approx(0.25F));
    CHECK(output[static_cast<std::size_t>(endFrame)].l == 0.0F);
}

TEST_CASE("P3 time ops: absolute clip display follows tempo edits and survives undo, redo, and reopen") {
    ScratchRoot scratch;
    Project project = fixture(44'100);
    const TimelineClock initialClock(project);
    auto& absolute = project.clips.front();
    absolute.timebase = ClipTimebase::absolute;
    absolute.absoluteFrameAnchor = initialClock.frame_at(MusicalTime{2});
    absolute.absoluteDurationFrames =
        initialClock.frame_at(MusicalTime{4}) - absolute.absoluteFrameAnchor;
    absolute.start = MusicalTime{2};
    absolute.length = MusicalTime{2};

    SessionOptions options;
    options.compileCandidate = [](const Project&) -> std::optional<std::string> { return std::nullopt; };
    auto session = Session::createNew(scratch.path, std::move(project), options);
    const auto studio = ClientContext::trustedStudio();
    const auto base = session->state(studio).headRevision;
    const auto revision = commitOps(*session, studio, "main", base, Json::array({
        {{"op", "tempo.set"}, {"bpm", 60.0}},
    }), "p3.absolute.tempo");
    REQUIRE_FALSE(revision.empty());

    auto current = session->snapshot(studio);
    REQUIRE(current.clips.size() == 1);
    CHECK(current.clips.front().absoluteFrameAnchor == 44'100);
    CHECK(current.clips.front().absoluteDurationFrames == 44'100);
    CHECK(current.clips.front().start == MusicalTime{1});
    CHECK(current.clips.front().length == MusicalTime{1});

    REQUIRE(session->undo(studio, "main").ok);
    current = session->snapshot(studio);
    CHECK(current.clips.front().absoluteFrameAnchor == 44'100);
    CHECK(current.clips.front().absoluteDurationFrames == 44'100);
    CHECK(current.clips.front().start == MusicalTime{2});
    CHECK(current.clips.front().length == MusicalTime{2});

    REQUIRE(session->redo(studio, "main").ok);
    current = session->snapshot(studio);
    CHECK(current.clips.front().start == MusicalTime{1});
    CHECK(current.clips.front().length == MusicalTime{1});
    session.reset();

    auto reopened = Session::open(scratch.path, options);
    const auto persisted = reopened->snapshot(studio);
    REQUIRE(persisted.clips.size() == 1);
    CHECK(persisted.tempoMap.front().bpm == doctest::Approx(60.0));
    CHECK(persisted.clips.front().absoluteFrameAnchor == 44'100);
    CHECK(persisted.clips.front().absoluteDurationFrames == 44'100);
    CHECK(persisted.clips.front().start == MusicalTime{1});
    CHECK(persisted.clips.front().length == MusicalTime{1});
}

TEST_CASE("P3 time ops: branch diff and Session history preserve real timing undo and redo") {
    ScratchRoot scratch;
    auto project = fixture();
    SessionOptions options;
    options.compileCandidate = [](const Project&) -> std::optional<std::string> { return std::nullopt; };
    auto session = Session::createNew(scratch.path, std::move(project), std::move(options));
    const auto studio = ClientContext::trustedStudio();
    const auto base = session->state(studio).headRevision;

    const auto branch = rpc(*session, "branch", {
        {"name", "meter-candidate"}, {"from_revision", base}, {"private", true},
        {"idempotency_key", "p3.branch"},
    }, studio, "p3.branch.request");
    REQUIRE(branch.contains("result"));
    const auto branchRevision = commitOps(*session, studio, "meter-candidate", base, Json::array({
        {{"op", "time_signature.point.add"}, {"at", qnTime(3)}, {"numerator", 3}, {"denominator", 4}},
    }), "p3.branch.meter");
    REQUIRE_FALSE(branchRevision.empty());
    const auto branchDiff = session->diff(studio, "meter-candidate", base, branchRevision);
    CHECK(hasEntity(branchDiff.at("changes"), "time_signature_point"));

    const auto mainRevision = commitOps(*session, studio, "main", base, Json::array({
        {{"op", "tempo.point.add"}, {"at", qnTime(4)}, {"bpm", 90.0}},
        {{"op", "time_signature.point.add"}, {"at", qnTime(4)}, {"numerator", 7}, {"denominator", 8}},
    }), "p3.main.timing");
    REQUIRE_FALSE(mainRevision.empty());
    auto current = session->snapshot(studio);
    REQUIRE(current.tempoMap.size() == 2);
    REQUIRE(current.timeSignatureMap.size() == 2);
    REQUIRE(session->canUndo(studio, "main"));
    REQUIRE(session->undo(studio, "main").ok);
    current = session->snapshot(studio);
    CHECK(current.tempoMap.size() == 1);
    CHECK(current.timeSignatureMap.size() == 1);
    REQUIRE(session->canRedo(studio, "main"));
    REQUIRE(session->redo(studio, "main").ok);
    current = session->snapshot(studio);
    CHECK(current.tempoMap.size() == 2);
    CHECK(current.tempoMap.back().bpm == doctest::Approx(90.0));
    CHECK(current.timeSignatureMap.size() == 2);
    CHECK(current.timeSignatureMap.back().numerator == 7);
    CHECK(current.timeSignatureMap.back().denominator == 8);
}

TEST_CASE("P3 time ops: restricted live scopes cannot commit timing-map changes") {
    Project before = fixture();
    auto scope = std::make_shared<LiveEditScope>();
    scope->branch = "main";
    scope->trackId = "track.p3";
    scope->operations = {LiveEditOperation::trackNotes};
    scope->mainWriteOptIn = true;
    scope->confirmedMainWrite = true;
    auto after = applyOperations(before, Json::array({
        {{"op", "time_signature.set"}, {"numerator", 3}, {"denominator", 4}},
    }));
    REQUIRE(after.ok());
    const auto check = validateLiveEditCandidate(*scope, "main", before, *after.candidate);
    CHECK_FALSE(check.allowed);

    ScratchRoot scratch;
    SessionOptions options;
    options.compileCandidate = [](const Project&) -> std::optional<std::string> { return std::nullopt; };
    auto session = Session::createNew(scratch.path, std::move(before), std::move(options));
    ClientContext restricted;
    restricted.clientId = "p3-scoped-client";
    restricted.permissions = {Permission::readProject, Permission::writeMain};
    restricted.readableBranches = {"main"};
    restricted.writableBranches = {"main"};
    restricted.liveEditScope = std::move(scope);
    const auto head = session->state(ClientContext::trustedStudio()).headRevision;
    const auto attempt = rpc(*session, "edit", {
        {"branch", "main"}, {"base_revision", head}, {"idempotency_key", "p3.scoped.timing"},
        {"label", "Denied timing edit"},
        {"ops", Json::array({{{"op", "time_signature.set"}, {"numerator", 3}, {"denominator", 4}}})},
    }, restricted, "p3.scoped.request");
    REQUIRE(attempt.contains("error"));
    CHECK(attempt.at("error").at("data").at("code") == "PERMISSION_DENIED");
    CHECK(attempt.at("error").at("message") == "operation is unsupported by this live-edit scope");
    CHECK(session->snapshot(ClientContext::trustedStudio()).timeSignatureMap.size() == 1);
}
