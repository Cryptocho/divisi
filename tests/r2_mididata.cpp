#include <divisi/commands.hpp>
#include <divisi/history.hpp>
#include <divisi/journal.hpp>
#include <divisi/take.hpp>

#include <doctest/doctest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <string>
#include <system_error>
#include <unistd.h>

namespace {
using Json = nlohmann::json;
using namespace divisi;
using namespace divisi::history;

Project fixture() {
    Project project;
    project.id = "project.r2-mididata";
    project.name = "MIDI control fixture";

    Track instrument;
    instrument.id = "track.instrument";
    instrument.name = "Instrument";
    instrument.kind = TrackKind::instrument;
    instrument.order = 0;
    instrument.outputId = "track.master";

    Track master;
    master.id = "track.master";
    master.name = "Master";
    master.kind = TrackKind::master;
    master.order = 1;
    project.tracks = {instrument, master};

    Pattern pattern;
    pattern.id = "pattern.base";
    pattern.name = "Base";
    Note note;
    note.id = "note.base";
    note.start = MusicalTime{0};
    note.length = MusicalTime{1};
    note.pitch = 60;
    note.channel = 2;
    pattern.notes.push_back(note);
    project.patterns.push_back(pattern);
    return project;
}

Json control(std::string id, Json at, std::string kind, int channel,
             int controller, Json value) {
    return {{"id", std::move(id)}, {"at", std::move(at)}, {"kind", std::move(kind)},
            {"channel", channel}, {"controller", controller}, {"value", std::move(value)}};
}
Json rational(std::int64_t numerator, std::int64_t denominator = 1) {
    return {{"numerator", numerator}, {"denominator", denominator}};
}

const Change* patternControlChange(const std::vector<Change>& changes,
                                  std::string_view patternId) {
    const auto found = std::find_if(changes.begin(), changes.end(), [&](const Change& change) {
        return change.selector.entity == ChangeEntity::pattern &&
               change.selector.id == patternId && change.selector.field == "midi_controls";
    });
    return found == changes.end() ? nullptr : &*found;
}

MidiTakeEvent takeEvent(MidiTakeEventKind kind, std::uint8_t channel,
                        std::uint8_t pitch, std::uint8_t velocity,
                        std::uint8_t controller, std::uint16_t value,
                        std::uint64_t token, std::uint64_t sequence,
                        std::uint64_t monotonicFrame, std::uint64_t timelineFrame) {
    MidiTakeEvent result;
    result.kind = kind;
    result.channel = channel;
    result.pitch = pitch;
    result.velocity = velocity;
    result.controller = controller;
    result.value = value;
    result.token = token;
    result.sequence = sequence;
    result.monotonicFrame = monotonicFrame;
    result.timelineFrame = timelineFrame;
    result.loopPass = 0;
    result.sourceSlot = 0;
    return result;
}

struct TemporaryRepository {
    std::filesystem::path base;
    std::filesystem::path root;
    TemporaryRepository() {
        static std::atomic_uint64_t sequence{};
        base = std::filesystem::temp_directory_path() /
            ("divisi-r2-mididata-" + std::to_string(static_cast<long long>(::getpid())) + "-" +
             std::to_string(sequence.fetch_add(1)));
        root = base / "project.divisi";
        std::filesystem::create_directories(base);
    }
    ~TemporaryRepository() {
        std::error_code ignored;
        std::filesystem::remove_all(base, ignored);
    }
};
} // namespace

TEST_CASE("MIDI controls remain absent in legacy Pattern JSON and round-trip in vector order") {
    Project project = fixture();
    const auto legacyEncoded = encodeProject(project);
    const auto legacyJson = toJson(project);
    REQUIRE(legacyJson.at("patterns").size() == 1);
    CHECK_FALSE(legacyJson.at("patterns")[0].contains("midi_controls"));
    const auto legacyReopened = decodeProject(legacyEncoded);
    CHECK(encodeProject(legacyReopened) == legacyEncoded);
    CHECK(legacyReopened.patterns[0].id == "pattern.base");
    CHECK(legacyReopened.patterns[0].notes[0].id == "note.base");
    auto legacyIntegralFloatTime = legacyJson;
    legacyIntegralFloatTime["patterns"][0]["loop_duration"] = {{"numerator", 4.0}, {"denominator", 1}};
    CHECK((fromJson(legacyIntegralFloatTime).patterns[0].loopDuration == MusicalTime{4}));

    auto* pattern = findPattern(project, "pattern.base");
    REQUIRE(pattern != nullptr);
    pattern->midiControls = {
        {"control.first", MusicalTime{1, 2}, MidiControlKind::controlChange, 2, 7, 100},
        {"control.second", MusicalTime{1, 2}, MidiControlKind::controlChange, 2, 10, 64},
        {"control.bend", MusicalTime{2}, MidiControlKind::pitchBend, 2, 0, 16383},
    };
    pattern->midiControls[0].extensions.rawValues["future_control"] = R"({"curve":[1,2]})";
    const auto json = toJson(project);
    const auto controls = json.at("patterns")[0].at("midi_controls");
    REQUIRE(controls.size() == 3);
    CHECK(controls[0].at("id") == "control.first");
    CHECK(controls[1].at("id") == "control.second");
    CHECK(controls[2].at("kind") == "pitch_bend");
    const auto reopened = fromJson(json);
    REQUIRE(reopened.patterns[0].midiControls.size() == 3);
    CHECK(reopened.patterns[0].midiControls[0].id == "control.first");
    CHECK(reopened.patterns[0].midiControls[1].id == "control.second");
    CHECK(reopened.patterns[0].midiControls[0].extensions.rawValues.at("future_control") == R"({"curve":[1,2]})");
    CHECK(reopened.patterns[0].midiControls[2].value == 16383);
    CHECK(toJson(reopened) == json);
    CHECK(validate(reopened).ok());
}

TEST_CASE("MIDI control validation rejects invalid time, IDs, ordering, channels and codec ranges") {
    const Project valid = fixture();
    const auto baseJson = toJson(valid);
    auto invalid = valid;
    findPattern(invalid, "pattern.base")->midiControls = {
        {"control.a", MusicalTime{0}, MidiControlKind::controlChange, 0, 1, 1},
        {"control.b", MusicalTime{1}, MidiControlKind::controlChange, 0, 1, 1},
    };
    CHECK(validate(invalid).ok());

    invalid.patterns[0].midiControls[0].at = MusicalTime{-1};
    CHECK_FALSE(validate(invalid).ok());
    invalid = valid;
    invalid.patterns[0].midiControls = {
        {"control.a", MusicalTime{1}, MidiControlKind::controlChange, 0, 1, 1},
        {"control.b", MusicalTime{0}, MidiControlKind::controlChange, 0, 1, 1},
    };
    CHECK_FALSE(validate(invalid).ok());
    invalid = valid;
    invalid.patterns[0].midiControls = {
        {"note.base", MusicalTime{0}, MidiControlKind::controlChange, 0, 1, 1},
    };
    CHECK_FALSE(validate(invalid).ok());
    invalid = valid;
    invalid.patterns[0].midiControls = {
        {"control.a", MusicalTime{0}, MidiControlKind::controlChange, 16, 1, 1},
    };
    CHECK_FALSE(validate(invalid).ok());
    invalid = valid;
    invalid.patterns[0].midiControls = {
        {"control.a", MusicalTime{0}, MidiControlKind::controlChange, 0, 128, 1},
    };
    CHECK_FALSE(validate(invalid).ok());
    invalid = valid;
    invalid.patterns[0].midiControls = {
        {"control.a", MusicalTime{0}, MidiControlKind::pitchBend, 0, 1, 8192},
    };
    CHECK_FALSE(validate(invalid).ok());

    const auto rejectsJson = [&](const Json& json) {
        CHECK_THROWS_AS((void)fromJson(json), ModelError);
    };
    Json bad = baseJson;
    bad["patterns"][0]["midi_controls"] = Json::array({control("control.a", rational(0), "cc", 16, 1, 1)});
    rejectsJson(bad);
    bad = baseJson;
    bad["patterns"][0]["midi_controls"] = Json::array({control("control.a", rational(-1), "cc", 0, 1, 1)});
    rejectsJson(bad);
    bad = baseJson;
    bad["patterns"][0]["midi_controls"] = Json::array({control("control.a", rational(0), "cc", 0, 1, 128)});
    rejectsJson(bad);
    bad = baseJson;
    bad["patterns"][0]["midi_controls"] = Json::array({control("control.a", rational(0), "pitch_bend", 0, 0, 16384)});
    rejectsJson(bad);
    bad = baseJson;
    bad["patterns"][0]["midi_controls"] = Json::array({control("note.base", rational(0), "cc", 0, 1, 1)});
    rejectsJson(bad);
    bad = baseJson;
    bad["patterns"][0]["midi_controls"] = Json::array({control("control.a", rational(0, 1), "cc", 0, 1, 1)});
    bad["patterns"][0]["midi_controls"][0]["value"] = 1.5;
    rejectsJson(bad);
    bad = baseJson;
    bad["patterns"][0]["midi_controls"] = Json::array({control("control.a", rational(0), "cc", 0, 1, 1)});
    bad["patterns"][0]["midi_controls"][0]["at"]["numerator"] = 0.5;
    rejectsJson(bad);
    bad = baseJson;
    bad["patterns"][0]["midi_controls"] = Json::array({
        control("control.duplicate", rational(0), "cc", 0, 1, 1),
        control("control.duplicate", rational(1), "cc", 0, 1, 2),
    });
    rejectsJson(bad);
}

TEST_CASE("pattern commands create, replace, copy and validate complete MIDI control fields") {
    const Project original = fixture();
    const Json controls = Json::array({
        control("control.cc7", rational(1, 2), "cc", 3, 7, 101),
        control("control.bend", rational(2), "pitch_bend", 3, 0, 12288),
    });
    const auto created = applyOperations(original, Json::array({
        {{"op", "pattern.create"}, {"pattern", {{"id", "pattern.with_controls"},
            {"name", "Controls"}, {"midi_controls", controls},
            {"notes", Json::array({{{"id", "note.controlled"}, {"start", rational(0)},
                {"length", rational(1)}, {"pitch", 60}, {"velocity", 0.8}}})}}}},
        {{"op", "clip.create"}, {"clip", {{"id", "clip.controlled"}, {"track_id", "track.instrument"},
            {"start", rational(0)}, {"length", rational(4)}, {"pattern_id", "pattern.with_controls"}}}},
    }));
    REQUIRE(created.ok());
    const auto* createdPattern = findPattern(*created.candidate, "pattern.with_controls");
    REQUIRE(createdPattern != nullptr);
    REQUIRE(createdPattern->midiControls.size() == 2);
    CHECK(createdPattern->midiControls[0].value == 101);
    CHECK(createdPattern->midiControls[1].kind == MidiControlKind::pitchBend);

    const auto updated = applyOperations(*created.candidate, Json::array({
        {{"op", "pattern.update"}, {"pattern_id", "pattern.with_controls"}, {"scope", "shared"},
         {"fields", {{"midi_controls", controls}, {"name", "Still controls"}}}},
    }));
    REQUIRE(updated.ok());
    CHECK(findPattern(*updated.candidate, "pattern.with_controls")->midiControls.size() == 2);
    CHECK(findPattern(*updated.candidate, "pattern.with_controls")->name == "Still controls");

    const auto copied = applyOperations(*updated.candidate, Json::array({
        {{"op", "pattern.copy"}, {"pattern_id", "pattern.with_controls"},
         {"id", "pattern.copy"}, {"scope", "independent"}},
    }));
    REQUIRE(copied.ok());
    const auto* copy = findPattern(*copied.candidate, "pattern.copy");
    REQUIRE(copy != nullptr);
    REQUIRE(copy->midiControls.size() == 2);
    CHECK(copy->midiControls[0].id == "pattern.copy.control.cc7");
    CHECK(copy->midiControls[1].id == "pattern.copy.control.bend");
    CHECK(copy->midiControls[0].at == createdPattern->midiControls[0].at);
    REQUIRE(copy->notes.size() == 1);
    CHECK(copy->notes[0].id == "pattern.copy.note.controlled");

    const auto scopedCopy = applyOperations(*updated.candidate, Json::array({
        {{"op", "note.update"}, {"pattern_id", "pattern.with_controls"},
         {"note_id", "note.controlled"}, {"scope", "this_copy"},
         {"clip_id", "clip.controlled"}, {"new_pattern_id", "pattern.scoped"},
         {"fields", {{"velocity", 0.6}}}},
    }));
    REQUIRE(scopedCopy.ok());
    const auto* scopedClip = findClip(*scopedCopy.candidate, "clip.controlled");
    REQUIRE(scopedClip != nullptr);
    CHECK(scopedClip->patternId == "pattern.scoped");
    const auto* scopedPattern = findPattern(*scopedCopy.candidate, "pattern.scoped");
    REQUIRE(scopedPattern != nullptr);
    REQUIRE(scopedPattern->midiControls.size() == 2);
    CHECK(scopedPattern->midiControls[0].id == "pattern.scoped.control.cc7");
    CHECK(scopedPattern->midiControls[1].id == "pattern.scoped.control.bend");
    REQUIRE(scopedPattern->notes.size() == 1);
    CHECK(scopedPattern->notes[0].id == "pattern.scoped.note.controlled");
    CHECK(scopedPattern->notes[0].velocity == doctest::Approx(0.6));
    CHECK(findPattern(*scopedCopy.candidate, "pattern.with_controls")->midiControls[0].id == "control.cc7");

    const auto cleared = applyOperations(*updated.candidate, Json::array({
        {{"op", "pattern.update"}, {"pattern_id", "pattern.with_controls"}, {"scope", "shared"},
         {"fields", {{"midi_controls", Json::array()}}}},
    }));
    REQUIRE(cleared.ok());
    CHECK(findPattern(*cleared.candidate, "pattern.with_controls")->midiControls.empty());
    const auto clearedJson = toJson(*cleared.candidate);
    const auto clearedPattern = std::find_if(clearedJson.at("patterns").begin(), clearedJson.at("patterns").end(),
        [](const Json& item) { return item.at("id") == "pattern.with_controls"; });
    REQUIRE(clearedPattern != clearedJson.at("patterns").end());
    CHECK_FALSE(clearedPattern->contains("midi_controls"));

    const auto invalid = applyOperations(original, Json::array({
        {{"op", "pattern.create"}, {"pattern", {{"id", "pattern.invalid"},
            {"midi_controls", Json::array({control("control.float", rational(0), "cc", 0, 1, 1.5)})}}}},
    }));
    CHECK_FALSE(invalid.ok());
    CHECK_FALSE(invalid.candidate.has_value());
    const auto duplicateIds = applyOperations(original, Json::array({
        {{"op", "pattern.create"}, {"pattern", {{"id", "pattern.duplicate"},
            {"midi_controls", Json::array({
                control("control.duplicate", rational(0), "cc", 0, 1, 1),
                control("control.duplicate", rational(1), "cc", 0, 1, 2),
            })}}}},
    }));
    CHECK_FALSE(duplicateIds.ok());
}

TEST_CASE("MIDI take operations materialize matching typed Pattern controls and durably reopen") {
    Project project = fixture();
    MidiTakeStart start;
    start.takeId = "take.ccbend";
    start.branch = "main";
    start.headRevision = "head.frozen";
    start.trackId = "track.instrument";
    start.project = project;
    start.monotonicStartFrame = 1000;
    start.timelineStartFrame = 0;
    start.sampleRate = 48000.0;
    MidiTakeRecorder recorder(std::move(start));

    CHECK(recorder.record(takeEvent(MidiTakeEventKind::noteOn, 2, 60, 100, 0, 0,
                                    71, 1, 1000, 0)));
    CHECK(recorder.record(takeEvent(MidiTakeEventKind::controlChange, 2, 0, 0, 7, 100,
                                    0, 2, 13000, 12000)));
    CHECK(recorder.record(takeEvent(MidiTakeEventKind::controlChange, 2, 0, 0, 10, 64,
                                    0, 3, 13000, 12000)));
    CHECK(recorder.record(takeEvent(MidiTakeEventKind::noteOff, 2, 60, 0, 0, 0,
                                    71, 4, 25000, 24000)));
    CHECK(recorder.record(takeEvent(MidiTakeEventKind::pitchBend, 2, 0, 0, 0, 16383,
                                    0, 5, 49000, 48000)));
    const auto plan = recorder.finish(MidiTakeBoundary{97000, 96000, 0});
    REQUIRE(plan.state == TakePlanState::ready);
    REQUIRE(plan.midiControls.size() == 3);
    REQUIRE(plan.operations.size() == 3); // create Pattern, one note, create Clip
    const Json storedControls = plan.operations.front().at("pattern").at("midi_controls");
    REQUIRE(storedControls.size() == plan.midiControls.size());
    CHECK(storedControls[0].at("controller") == 7);
    CHECK(storedControls[1].at("controller") == 10);
    CHECK(storedControls[0].at("at") == storedControls[1].at("at"));
    CHECK(storedControls[2].at("kind") == "pitch_bend");
    CHECK(storedControls[2].at("value") == 16383);

    const auto applied = applyOperations(project, plan.operations);
    REQUIRE(applied.ok());
    const auto* takenPattern = findPattern(*applied.candidate, plan.patternId);
    REQUIRE(takenPattern != nullptr);
    REQUIRE(takenPattern->midiControls.size() == 3);
    CHECK(takenPattern->midiControls[0].id == plan.midiControls[0].id);
    CHECK(takenPattern->midiControls[1].controller == 10);
    CHECK(takenPattern->midiControls[2].value == 16383);
    CHECK(toJson(decodeProject(encodeProject(*applied.candidate))) == toJson(*applied.candidate));

    TemporaryRepository temporary;
    auto repository = Repository::create(temporary.root, project, "MIDI Test", "Initial");
    const auto before = repository.head();
    const auto committed = repository.commit("main", before.headRevision, *applied.candidate,
        CommitInfo{"MIDI Test", "Record controls", {}});
    repository.close();
    auto reopened = Repository::open(temporary.root);
    const auto durable = reopened.loadRevision(committed.id);
    const auto* durablePattern = findPattern(durable, plan.patternId);
    REQUIRE(durablePattern != nullptr);
    CHECK(durablePattern->midiControls == takenPattern->midiControls);
    CHECK(reopened.head().headRevision == committed.id);
    reopened.close();
}

TEST_CASE("recorded CC120 is committed as a replayable timed control point") {
    Project project = fixture();
    MidiTakeStart start;
    start.takeId = "take.cc120";
    start.branch = "main";
    start.headRevision = "head.frozen";
    start.trackId = "track.instrument";
    start.project = project;
    start.monotonicStartFrame = 1'000;
    start.timelineStartFrame = 0;
    start.sampleRate = 48'000.0;
    MidiTakeRecorder recorder(std::move(start));

    CHECK(recorder.record(takeEvent(MidiTakeEventKind::noteOn, 2, 60, 100, 0, 0,
                                    501, 1, 2'000, 1'000)));
    CHECK(recorder.record(takeEvent(MidiTakeEventKind::controlChange, 2, 0, 0, 120, 64,
                                    0, 2, 13'000, 12'000)));
    CHECK(recorder.record(takeEvent(MidiTakeEventKind::noteOn, 2, 62, 90, 0, 0,
                                    502, 3, 15'000, 14'000)));
    CHECK(recorder.record(takeEvent(MidiTakeEventKind::noteOff, 2, 62, 0, 0, 0,
                                    502, 4, 25'000, 24'000)));
    const auto plan = recorder.finish(MidiTakeBoundary{97'000, 96'000, 0});
    REQUIRE(plan.state == TakePlanState::ready);
    REQUIRE(plan.notes.size() == 2);
    CHECK(plan.notes[0].sourceEndFrame == 13'000);
    CHECK(plan.notes[1].sourceEndFrame == 25'000);
    REQUIRE(plan.midiControls.size() == 1);
    CHECK(plan.midiControls[0].kind == MidiControlKind::controlChange);
    CHECK(plan.midiControls[0].channel == 2);
    CHECK(plan.midiControls[0].controller == 120);
    CHECK(plan.midiControls[0].value == 64);

    const auto applied = applyOperations(project, plan.operations);
    REQUIRE(applied.ok());
    const auto* pattern = findPattern(*applied.candidate, plan.patternId);
    REQUIRE(pattern != nullptr);
    REQUIRE(pattern->midiControls.size() == 1);
    CHECK(pattern->midiControls[0].controller == 120);
    CHECK(pattern->midiControls[0].value == 64);

    TemporaryRepository temporary;
    auto repository = Repository::create(temporary.root, project, "MIDI Test", "Initial");
    const auto before = repository.head();
    const auto committed = repository.commit("main", before.headRevision, *applied.candidate,
        CommitInfo{"MIDI Test", "Record CC120", {}});
    repository.close();
    auto reopened = Repository::open(temporary.root);
    const auto durable = reopened.loadRevision(committed.id);
    const auto* replayPattern = findPattern(durable, plan.patternId);
    REQUIRE(replayPattern != nullptr);
    REQUIRE(replayPattern->midiControls.size() == 1);
    CHECK(replayPattern->midiControls[0].kind == MidiControlKind::controlChange);
    CHECK(replayPattern->midiControls[0].controller == 120);
    CHECK(replayPattern->midiControls[0].value == 64);
    reopened.close();
}

TEST_CASE("CC121 resets sustain per channel, releases only pedal-held notes, and remains recorded") {
    Project project = fixture();
    constexpr std::uint64_t mono = 5'000;
    MidiTakeStart start;
    start.takeId = "take.cc121";
    start.branch = "main";
    start.headRevision = "head.frozen";
    start.trackId = "track.instrument";
    start.project = project;
    start.monotonicStartFrame = mono;
    start.timelineStartFrame = 0;
    start.sampleRate = 48'000.0;
    MidiTakeRecorder recorder(std::move(start));

    CHECK(recorder.record(takeEvent(MidiTakeEventKind::sustain, 0, 0, 127, 64, 127,
                                    0, 1, mono + 100, 100)));
    CHECK(recorder.record(takeEvent(MidiTakeEventKind::noteOn, 0, 60, 100, 0, 0,
                                    41, 2, mono + 200, 200)));
    CHECK(recorder.record(takeEvent(MidiTakeEventKind::noteOff, 0, 60, 0, 0, 0,
                                    41, 3, mono + 300, 300)));
    CHECK(recorder.record(takeEvent(MidiTakeEventKind::noteOn, 0, 62, 100, 0, 0,
                                    42, 4, mono + 400, 400)));
    CHECK(recorder.record(takeEvent(MidiTakeEventKind::sustain, 1, 0, 127, 64, 127,
                                    0, 5, mono + 500, 500)));
    CHECK(recorder.record(takeEvent(MidiTakeEventKind::noteOn, 1, 65, 100, 0, 0,
                                    43, 6, mono + 600, 600)));
    CHECK(recorder.record(takeEvent(MidiTakeEventKind::noteOff, 1, 65, 0, 0, 0,
                                    43, 7, mono + 700, 700)));
    CHECK(recorder.record(takeEvent(MidiTakeEventKind::controlChange, 0, 0, 0, 7, 100,
                                    0, 8, mono + 750, 750)));
    CHECK(recorder.record(takeEvent(MidiTakeEventKind::pitchBend, 0, 0, 0, 0, 12'000,
                                    0, 9, mono + 775, 775)));
    CHECK(recorder.record(takeEvent(MidiTakeEventKind::controlChange, 0, 0, 0, 121, 0,
                                    0, 10, mono + 800, 800)));
    CHECK(recorder.record(takeEvent(MidiTakeEventKind::noteOff, 0, 62, 0, 0, 0,
                                    42, 11, mono + 900, 900)));
    CHECK(recorder.record(takeEvent(MidiTakeEventKind::sustain, 1, 0, 0, 64, 0,
                                    0, 12, mono + 1'000, 1'000)));

    const auto plan = recorder.finish(MidiTakeBoundary{mono + 5'000, 5'000, 0});
    REQUIRE(plan.state == TakePlanState::ready);
    REQUIRE(plan.notes.size() == 3);
    CHECK(plan.closedAtStop == 0);
    CHECK(plan.unmatchedNoteOffs == 0);
    const auto noteForToken = [&](std::uint64_t token) -> const TakeNote* {
        const auto found = std::find_if(plan.notes.begin(), plan.notes.end(),
            [token](const TakeNote& note) { return note.token == token; });
        return found == plan.notes.end() ? nullptr : &*found;
    };
    const auto* pedalHeld = noteForToken(41);
    const auto* heldKey = noteForToken(42);
    const auto* otherChannel = noteForToken(43);
    REQUIRE(pedalHeld != nullptr);
    REQUIRE(heldKey != nullptr);
    REQUIRE(otherChannel != nullptr);
    CHECK(pedalHeld->sourceEndFrame == mono + 800);
    CHECK(heldKey->sourceEndFrame == mono + 900);
    CHECK(otherChannel->sourceEndFrame == mono + 1'000);

    REQUIRE(plan.midiControls.size() == 3);
    CHECK(plan.midiControls[0].kind == MidiControlKind::controlChange);
    CHECK(plan.midiControls[0].controller == 7);
    CHECK(plan.midiControls[1].kind == MidiControlKind::pitchBend);
    CHECK(plan.midiControls[1].value == 12'000);
    CHECK(plan.midiControls[2].kind == MidiControlKind::controlChange);
    CHECK(plan.midiControls[2].channel == 0);
    CHECK(plan.midiControls[2].controller == 121);
    CHECK(plan.midiControls[2].value == 0);

    const auto applied = applyOperations(project, plan.operations);
    REQUIRE(applied.ok());
    const auto* pattern = findPattern(*applied.candidate, plan.patternId);
    REQUIRE(pattern != nullptr);
    const auto reset = std::find_if(pattern->midiControls.begin(), pattern->midiControls.end(),
        [](const MidiControlPoint& point) {
            return point.kind == MidiControlKind::controlChange &&
                   point.channel == 0 && point.controller == 121;
        });
    CHECK(reset != pattern->midiControls.end());
}

TEST_CASE("Pattern history patches controls coherently while merging disjoint fields") {
    const Project base = fixture();
    Project candidate = base;
    auto* candidatePattern = findPattern(candidate, "pattern.base");
    REQUIRE(candidatePattern != nullptr);
    candidatePattern->midiControls = {
        {"control.a", MusicalTime{1, 2}, MidiControlKind::controlChange, 1, 7, 96},
        {"control.b", MusicalTime{1, 2}, MidiControlKind::pitchBend, 1, 0, 9000},
    };
    const auto changes = diff(base, candidate);
    const Change* controlDiff = patternControlChange(changes, "pattern.base");
    REQUIRE(controlDiff != nullptr);
    CHECK(controlDiff->before == std::nullopt);
    REQUIRE(controlDiff->after.has_value());
    CHECK(controlDiff->after->size() == 2);

    const auto reapplied = forward(base, base, candidate);
    REQUIRE(reapplied.ok());
    CHECK(findPattern(reapplied.project, "pattern.base")->midiControls == candidatePattern->midiControls);
    const auto reversed = reverse(candidate, base, candidate);
    REQUIRE(reversed.ok());
    CHECK(findPattern(reversed.project, "pattern.base")->midiControls.empty());

    Project ours = base;
    findPattern(ours, "pattern.base")->name = "Renamed by user";
    findPattern(ours, "pattern.base")->notes.front().velocity = 0.5;
    const auto disjointMerge = merge(base, ours, candidate);
    REQUIRE(disjointMerge.ok());
    CHECK(findPattern(disjointMerge.project, "pattern.base")->name == "Renamed by user");
    CHECK(findPattern(disjointMerge.project, "pattern.base")->notes.front().velocity == doctest::Approx(0.5));
    CHECK(findPattern(disjointMerge.project, "pattern.base")->midiControls == candidatePattern->midiControls);

    Project conflicting = base;
    findPattern(conflicting, "pattern.base")->midiControls = {
        {"control.ours", MusicalTime{1}, MidiControlKind::controlChange, 1, 7, 10},
    };
    const auto conflict = merge(base, conflicting, candidate);
    CHECK_FALSE(conflict.ok());
    CHECK(std::any_of(conflict.conflicts.begin(), conflict.conflicts.end(), [](const MergeConflict& item) {
        return item.selector.entity == ChangeEntity::pattern && item.selector.id == "pattern.base" &&
               item.selector.field == "midi_controls";
    }));
}

TEST_CASE("MIDI control history compares serialized values exactly and reverses type-only extension edits") {
    Project base = fixture();
    MidiControlPoint point{"control.extension", MusicalTime{0},
                           MidiControlKind::controlChange, 0, 1, 1};
    point.extensions.rawValues["future_numeric"] = "9007199254740993";
    findPattern(base, "pattern.base")->midiControls = {point};

    Project candidate = base;
    findPattern(candidate, "pattern.base")->midiControls[0]
        .extensions.rawValues["future_numeric"] = "9007199254740992.0";
    const auto changes = diff(base, candidate);
    const Change* controlChange = patternControlChange(changes, "pattern.base");
    REQUIRE(controlChange != nullptr);
    REQUIRE(controlChange->before.has_value());
    REQUIRE(controlChange->after.has_value());
    CHECK(controlChange->before->dump() != controlChange->after->dump());

    const Json baseControlJson = toJson(base).at("patterns")[0].at("midi_controls");
    const auto reversed = reverse(candidate, base, candidate);
    REQUIRE(reversed.ok());
    const Json reversedControlJson = toJson(reversed.project).at("patterns")[0].at("midi_controls");
    CHECK(reversedControlJson.dump() == baseControlJson.dump());

    Project ours = base;
    findPattern(ours, "pattern.base")->midiControls[0]
        .extensions.rawValues["future_numeric"] = "9007199254740992";
    const auto conflict = merge(base, ours, candidate);
    CHECK_FALSE(conflict.ok());
    CHECK(std::any_of(conflict.conflicts.begin(), conflict.conflicts.end(), [](const MergeConflict& item) {
        return item.selector.entity == ChangeEntity::pattern && item.selector.id == "pattern.base" &&
               item.selector.field == "midi_controls";
    }));
}
