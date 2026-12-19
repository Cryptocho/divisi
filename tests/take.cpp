#include <divisi/commands.hpp>
#include <divisi/session.hpp>
#include <divisi/take.hpp>

#include <doctest/doctest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>

namespace {
using Json = nlohmann::json;
using namespace divisi;
[[nodiscard]] Project blankProject() {
    Project project;
    project.id = "project.take-test";
    project.name = "Take test";
    Track lead;
    lead.id = "track.lead";
    lead.name = "Lead";
    lead.kind = TrackKind::instrument;
    Track master;
    master.id = "project.take-test.master";
    master.name = "Master";
    master.kind = TrackKind::master;
    master.order = 1;
    project.tracks = {std::move(lead), std::move(master)};
    return project;
}


[[nodiscard]] std::string instrumentTrack(const Project& project) {
    const auto found = std::find_if(project.tracks.begin(), project.tracks.end(), [](const Track& track) {
        return track.kind == TrackKind::instrument;
    });
    return found == project.tracks.end() ? std::string{} : found->id;
}

[[nodiscard]] MidiTakeStart takeStart(Project project, std::string id,
                                      std::uint64_t monotonicFrame = 5'000,
                                      std::uint64_t timelineFrame = 4'321,
                                      std::uint64_t loopPass = 0,
                                      std::optional<LoopRegion> loop = std::nullopt) {
    MidiTakeStart start;
    start.takeId = std::move(id);
    start.branch = "main";
    start.headRevision = "frozen-head";
    start.trackId = instrumentTrack(project);
    start.project = std::move(project);
    start.monotonicStartFrame = monotonicFrame;
    start.timelineStartFrame = timelineFrame;
    start.loopPassStart = loopPass;
    start.loop = loop;
    start.sampleRate = 48'000.0;
    return start;
}

[[nodiscard]] MidiTakeEvent event(MidiTakeEventKind kind, std::uint8_t channel,
                                  std::uint8_t pitch, std::uint8_t velocity,
                                  std::uint64_t token, std::uint64_t sequence,
                                  std::uint64_t monotonicFrame,
                                  std::uint64_t timelineFrame,
                                  std::uint64_t loopPass = 0) {
    MidiTakeEvent result;
    result.kind = kind;
    result.channel = channel;
    result.pitch = pitch;
    result.velocity = velocity;
    result.token = token;
    result.sequence = sequence;
    result.monotonicFrame = monotonicFrame;
    result.timelineFrame = timelineFrame;
    result.loopPass = loopPass;
    result.sourceSlot = 0;
    return result;
}

[[nodiscard]] const TakeNote* takeNoteByToken(const TakePlan& plan, std::uint64_t token) {
    const auto found = std::find_if(plan.notes.begin(), plan.notes.end(), [token](const TakeNote& note) {
        return note.token == token;
    });
    return found == plan.notes.end() ? nullptr : &*found;
}

[[nodiscard]] double beats(const MusicalTime& time) {
    return static_cast<double>(time.numerator) / static_cast<double>(time.denominator);
}

struct ScratchRepository {
    std::filesystem::path root;
    explicit ScratchRepository(std::string_view name) {
        static std::atomic_uint64_t sequence{};
        root = std::filesystem::current_path() / "build" / "Take" / "repositories" /
               (std::string(name) + "-" + std::to_string(sequence.fetch_add(1)) + ".divisi");
        std::filesystem::remove_all(root);
        std::filesystem::create_directories(root.parent_path());
    }
    ~ScratchRepository() { std::filesystem::remove_all(root); }
};

[[nodiscard]] SessionOptions testOptions() {
    SessionOptions options;
    options.compileCandidate = [](const Project&) -> std::optional<std::string> { return std::nullopt; };
    return options;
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

[[nodiscard]] std::string commitOperations(Session& session, const ClientContext& client,
                                           std::string_view branch, std::string_view base,
                                           const Json& operations, std::string key) {
    const Json staged = rpc(session, "edit", {
        {"branch", branch}, {"base_revision", base}, {"idempotency_key", key + "-edit"},
        {"label", key}, {"ops", operations},
    }, client, key + "-edit-request");
    if (!staged.contains("result")) return {};
    const auto transaction = staged.at("result").at("transaction_id").get<std::string>();
    const Json committed = rpc(session, "commit", {
        {"branch", branch}, {"transaction_id", transaction}, {"expected_head", base},
        {"idempotency_key", key + "-commit"},
    }, client, key + "-commit-request");
    if (!committed.contains("result")) return {};
    return committed.at("result").at("revision").get<std::string>();
}

} // namespace

TEST_CASE("regular MIDI take pairs overlapping voices, chords, channels, sustain and stop boundary") {
    Project project = blankProject();
    constexpr double bpm = 123.456;
    project.tempoMap = {{MusicalTime{0, 1}, bpm, {}}};
    constexpr std::uint64_t mono = 5'000;
    constexpr std::uint64_t timeline = 4'321;
    MidiTakeRecorder recorder(takeStart(project, "take.regular", mono, timeline));

    CHECK(recorder.record(event(MidiTakeEventKind::noteOn, 1, 60, 100, 11, 1, mono + 100, timeline + 100)));
    CHECK(recorder.record(event(MidiTakeEventKind::noteOn, 1, 60, 80, 12, 2, mono + 200, timeline + 200)));
    CHECK(recorder.record(event(MidiTakeEventKind::noteOn, 2, 64, 90, 13, 3, mono + 200, timeline + 200)));
    CHECK(recorder.record(event(MidiTakeEventKind::noteOff, 1, 60, 0, 12, 4, mono + 300, timeline + 300)));
    CHECK(recorder.record(event(MidiTakeEventKind::sustain, 1, 0, 127, 0, 5, mono + 350, timeline + 350)));
    CHECK(recorder.record(event(MidiTakeEventKind::noteOff, 1, 60, 0, 11, 6, mono + 400, timeline + 400)));
    CHECK(recorder.record(event(MidiTakeEventKind::sustain, 1, 0, 0, 0, 7, mono + 700, timeline + 700)));
    CHECK(recorder.record(event(MidiTakeEventKind::noteOff, 2, 64, 0, 13, 8, mono + 800, timeline + 800)));
    CHECK(recorder.record(event(MidiTakeEventKind::noteOn, 3, 69, 64, 14, 9, mono + 900, timeline + 900)));
    // Half-open capture: a new pass onset exactly at stop is excluded.
    CHECK(recorder.record(event(MidiTakeEventKind::noteOn, 3, 70, 70, 15, 10, mono + 1'000, timeline + 1'000)));

    const TakePlan plan = recorder.finish(MidiTakeBoundary{mono + 1'000, timeline + 1'000, 0});
    REQUIRE(plan.state == TakePlanState::ready);
    REQUIRE(plan.notes.size() == 4);
    CHECK(plan.closedAtStop == 1);
    CHECK(plan.unmatchedNoteOffs == 0);
    CHECK(plan.commitEligible());
    CHECK(plan.matchesBase(project.id, "main", "frozen-head"));
    CHECK_FALSE(plan.matchesBase(project.id, "main", "new-head"));
    REQUIRE(plan.operations.size() == plan.notes.size() + 2);
    CHECK(plan.operations.front().at("op") == "pattern.create");
    CHECK(plan.operations.back().at("op") == "clip.create");

    const TakeNote* first = takeNoteByToken(plan, 11);
    const TakeNote* second = takeNoteByToken(plan, 12);
    const TakeNote* chord = takeNoteByToken(plan, 13);
    const TakeNote* held = takeNoteByToken(plan, 14);
    REQUIRE(first != nullptr);
    REQUIRE(second != nullptr);
    REQUIRE(chord != nullptr);
    REQUIRE(held != nullptr);
    CHECK(first->channel == 1);
    CHECK(second->channel == 1);
    CHECK(chord->channel == 2);
    CHECK(held->channel == 3);
    CHECK(first->sourceEndFrame == mono + 700); // pedal held the earlier key release
    CHECK(second->sourceEndFrame == mono + 300); // token identity closes the overlapping second voice
    CHECK(held->sourceEndFrame == mono + 1'000);

    const double frameBeat = bpm / (60.0 * 48'000.0);
    CHECK(beats(second->start) == doctest::Approx(200.0 * frameBeat).epsilon(1.0e-8));
    CHECK(beats(second->length) == doctest::Approx(100.0 * frameBeat).epsilon(1.0e-8));
    CHECK(beats(first->length) == doctest::Approx(600.0 * frameBeat).epsilon(1.0e-8));

    const auto applied = applyOperations(project, plan.operations);
    REQUIRE(applied.ok());
    CHECK(validate(*applied.candidate).ok());
    const Pattern* pattern = findPattern(*applied.candidate, plan.patternId);
    REQUIRE(pattern != nullptr);
    REQUIRE(pattern->notes.size() == 4);
    CHECK(std::count_if(pattern->notes.begin(), pattern->notes.end(), [](const Note& note) {
        return note.channel == 1;
    }) == 2);
    CHECK(std::any_of(pattern->notes.begin(), pattern->notes.end(), [](const Note& note) {
        return note.channel == 2 && note.pitch == 64;
    }));
    CHECK(std::none_of(pattern->notes.begin(), pattern->notes.end(), [](const Note& note) {
        return note.pitch == 70;
    }));
}


TEST_CASE("tokenless repeated-key input pairs FIFO and all-notes-off closes every voice") {
    Project project = blankProject();
    MidiTakeRecorder recorder(takeStart(project, "take.fifo"));
    constexpr std::uint64_t mono = 5'000;
    constexpr std::uint64_t timeline = 4'321;
    CHECK(recorder.record(event(MidiTakeEventKind::noteOn, 5, 42, 90, 0, 1,
                                mono + 10, timeline + 10)));
    CHECK(recorder.record(event(MidiTakeEventKind::noteOn, 5, 42, 80, 0, 2,
                                mono + 20, timeline + 20)));
    CHECK(recorder.record(event(MidiTakeEventKind::noteOff, 5, 42, 0, 0, 3,
                                mono + 30, timeline + 30)));
    CHECK(recorder.record(event(MidiTakeEventKind::noteOff, 5, 42, 0, 0, 4,
                                mono + 40, timeline + 40)));
    CHECK(recorder.record(event(MidiTakeEventKind::noteOn, 5, 50, 70, 0, 5,
                                mono + 50, timeline + 50)));
    CHECK(recorder.record(event(MidiTakeEventKind::allNotesOff, 5, 0, 0, 0, 6,
                                mono + 60, timeline + 60)));
    const TakePlan plan = recorder.finish(MidiTakeBoundary{mono + 100, timeline + 100, 0});
    REQUIRE(plan.state == TakePlanState::ready);
    REQUIRE(plan.notes.size() == 3);
    CHECK(plan.closedAtStop == 0);
    CHECK(plan.unmatchedNoteOffs == 0);
    CHECK(plan.notes[0].sourceStartFrame == mono + 10);
    CHECK(plan.notes[0].sourceEndFrame == mono + 30);
    CHECK(plan.notes[1].sourceStartFrame == mono + 20);
    CHECK(plan.notes[1].sourceEndFrame == mono + 40);
    CHECK(plan.notes[2].sourceStartFrame == mono + 50);
    CHECK(plan.notes[2].sourceEndFrame == mono + 60);
}

TEST_CASE("CC120 closes held and pedal-held notes, resets sustain, and remains timed") {
    Project project = blankProject();
    constexpr std::uint64_t mono = 8'000;
    constexpr std::uint64_t timeline = 7'321;
    MidiTakeRecorder recorder(takeStart(project, "take.cc120", mono, timeline));

    CHECK(recorder.record(event(MidiTakeEventKind::sustain, 0, 0, 127, 0, 1,
                                mono + 10, timeline + 10)));
    CHECK(recorder.record(event(MidiTakeEventKind::noteOn, 0, 60, 100, 21, 2,
                                mono + 20, timeline + 20)));
    CHECK(recorder.record(event(MidiTakeEventKind::noteOff, 0, 60, 0, 21, 3,
                                mono + 30, timeline + 30)));
    CHECK(recorder.record(event(MidiTakeEventKind::noteOn, 0, 62, 100, 22, 4,
                                mono + 40, timeline + 40)));
    auto soundOff = event(MidiTakeEventKind::controlChange, 0, 0, 0, 0, 5,
                          mono + 50, timeline + 50);
    soundOff.controller = 120;
    soundOff.value = 7;
    CHECK(recorder.record(soundOff));

    // New events following CC120 must not inherit the old pedal state.
    CHECK(recorder.record(event(MidiTakeEventKind::noteOn, 0, 64, 90, 23, 6,
                                mono + 60, timeline + 60)));
    CHECK(recorder.record(event(MidiTakeEventKind::noteOff, 0, 64, 0, 23, 7,
                                mono + 70, timeline + 70)));

    // CC123 retains its existing all-notes-off fold and is not a hard-stop CC.
    CHECK(recorder.record(event(MidiTakeEventKind::noteOn, 1, 67, 90, 24, 8,
                                mono + 80, timeline + 80)));
    CHECK(recorder.record(event(MidiTakeEventKind::allNotesOff, 1, 123, 0, 0, 9,
                                mono + 90, timeline + 90)));

    const TakePlan plan = recorder.finish(MidiTakeBoundary{mono + 100, timeline + 100, 0});
    REQUIRE(plan.state == TakePlanState::ready);
    REQUIRE(plan.notes.size() == 4);
    CHECK(plan.closedAtStop == 0);
    const TakeNote* pedalHeld = takeNoteByToken(plan, 21);
    const TakeNote* heldKey = takeNoteByToken(plan, 22);
    const TakeNote* followup = takeNoteByToken(plan, 23);
    const TakeNote* releasedByAllNotesOff = takeNoteByToken(plan, 24);
    REQUIRE(pedalHeld != nullptr);
    REQUIRE(heldKey != nullptr);
    REQUIRE(followup != nullptr);
    REQUIRE(releasedByAllNotesOff != nullptr);
    CHECK(pedalHeld->sourceEndFrame == mono + 50);
    CHECK(heldKey->sourceEndFrame == mono + 50);
    CHECK(followup->sourceEndFrame == mono + 70);
    CHECK(releasedByAllNotesOff->sourceEndFrame == mono + 90);
    REQUIRE(plan.midiControls.size() == 1);
    CHECK(plan.midiControls[0].kind == MidiControlKind::controlChange);
    CHECK(plan.midiControls[0].channel == 0);
    CHECK(plan.midiControls[0].controller == 120);
    CHECK(plan.midiControls[0].value == 7);
}

TEST_CASE("CC120 rejects a key-up one-shot from another same-channel MIDI source") {
    Project project = blankProject();
    constexpr std::uint64_t mono = 9'000;
    constexpr std::uint64_t timeline = 8'321;
    MidiTakeRecorder recorder(takeStart(project, "take.cc120.ambiguous", mono, timeline));

    auto otherSourceNote = event(MidiTakeEventKind::noteOn, 0, 64, 100, 32, 2,
                                 mono + 10, timeline + 10);
    otherSourceNote.sourceSlot = 4;
    auto otherSourceOff = event(MidiTakeEventKind::noteOff, 0, 64, 0, 32, 3,
                                mono + 20, timeline + 20);
    otherSourceOff.sourceSlot = 4;
    auto soundOff = event(MidiTakeEventKind::controlChange, 0, 0, 0, 0, 4,
                          mono + 30, timeline + 30);
    soundOff.controller = 120;
    soundOff.sourceSlot = 3;
    CHECK(recorder.record(otherSourceNote));
    CHECK(recorder.record(otherSourceOff));
    CHECK(recorder.record(soundOff));

    const TakePlan plan = recorder.finish(MidiTakeBoundary{mono + 100, timeline + 100, 0});
    CHECK(plan.state == TakePlanState::invalid);
    CHECK(plan.error.find("CC120") != std::string::npos);
    CHECK(plan.error.find("channel 1") != std::string::npos);

    MidiTakeRecorder pedalRecorder(takeStart(project, "take.cc120.pedal", mono, timeline));
    auto otherSourcePedal = event(MidiTakeEventKind::sustain, 0, 0, 127, 0, 1,
                                  mono + 10, timeline + 10);
    otherSourcePedal.sourceSlot = 4;
    CHECK(pedalRecorder.record(otherSourcePedal));
    CHECK(pedalRecorder.record(soundOff));
    const TakePlan pedalPlan =
        pedalRecorder.finish(MidiTakeBoundary{mono + 100, timeline + 100, 0});
    CHECK(pedalPlan.state == TakePlanState::invalid);
    CHECK(pedalPlan.error.find("CC120") != std::string::npos);
    CHECK(pedalPlan.error.find("sustain") != std::string::npos);

    const LoopRegion loop{24'000, 48'000, LoopMode::restartFromPreRoll};
    MidiTakeRecorder loopRecorder(
        takeStart(project, "take.cc120.loop", mono, 47'000, 5, loop));
    auto loopSoundOff = event(MidiTakeEventKind::controlChange, 0, 0, 0, 0, 1,
                              mono + 100, 25'000, 6);
    loopSoundOff.controller = 120;
    loopSoundOff.sourceSlot = 3;
    auto laterLoopNote = event(MidiTakeEventKind::noteOn, 0, 69, 90, 41, 2,
                               mono + 200, 45'000, 6);
    laterLoopNote.sourceSlot = 4;
    auto laterLoopOff = event(MidiTakeEventKind::noteOff, 0, 69, 0, 41, 3,
                              mono + 300, 46'000, 6);
    laterLoopOff.sourceSlot = 4;
    CHECK(loopRecorder.record(loopSoundOff));
    CHECK(loopRecorder.record(laterLoopNote));
    CHECK(loopRecorder.record(laterLoopOff));
    const TakePlan loopPlan =
        loopRecorder.finish(MidiTakeBoundary{mono + 1'000, 25'000, 7});
    CHECK(loopPlan.state == TakePlanState::invalid);
    CHECK(loopPlan.error.find("CC120") != std::string::npos);
    CHECK(loopPlan.error.find("source scope") != std::string::npos);
}

TEST_CASE("CC121 resets all source pedals while CC123 releases only its input source") {
    Project project = blankProject();
    constexpr std::uint64_t mono = 10'000;
    constexpr std::uint64_t timeline = 9'321;

    MidiTakeRecorder resetRecorder(takeStart(project, "take.cc121.sources", mono, timeline));
    auto sourceBPedal = event(MidiTakeEventKind::sustain, 0, 0, 127, 0, 1,
                              mono + 10, timeline + 10);
    sourceBPedal.sourceSlot = 4;
    CHECK(resetRecorder.record(sourceBPedal));
    auto pedalHeldNote = event(MidiTakeEventKind::noteOn, 0, 60, 100, 51, 2,
                               mono + 20, timeline + 20);
    pedalHeldNote.sourceSlot = 4;
    CHECK(resetRecorder.record(pedalHeldNote));
    auto pedalHeldOff = event(MidiTakeEventKind::noteOff, 0, 60, 0, 51, 3,
                              mono + 30, timeline + 30);
    pedalHeldOff.sourceSlot = 4;
    CHECK(resetRecorder.record(pedalHeldOff));
    auto reset = event(MidiTakeEventKind::controlChange, 0, 0, 0, 121, 0,
                       mono + 40, timeline + 40);
    reset.controller = 121;
    reset.sourceSlot = 3;
    CHECK(resetRecorder.record(reset));
    auto afterReset = event(MidiTakeEventKind::noteOn, 0, 62, 90, 52, 5,
                            mono + 50, timeline + 50);
    afterReset.sourceSlot = 4;
    CHECK(resetRecorder.record(afterReset));
    auto afterResetOff = event(MidiTakeEventKind::noteOff, 0, 62, 0, 52, 6,
                               mono + 60, timeline + 60);
    afterResetOff.sourceSlot = 4;
    CHECK(resetRecorder.record(afterResetOff));
    const TakePlan resetPlan =
        resetRecorder.finish(MidiTakeBoundary{mono + 100, timeline + 100, 0});
    REQUIRE(resetPlan.state == TakePlanState::ready);
    const TakeNote* resetHeldNote = takeNoteByToken(resetPlan, 51);
    const TakeNote* resetFollowupNote = takeNoteByToken(resetPlan, 52);
    REQUIRE(resetHeldNote != nullptr);
    REQUIRE(resetFollowupNote != nullptr);
    CHECK(resetHeldNote->sourceEndFrame == mono + 40);
    CHECK(resetFollowupNote->sourceEndFrame == mono + 60);
    REQUIRE(resetPlan.midiControls.size() == 1);
    CHECK(resetPlan.midiControls[0].controller == 121);

    MidiTakeRecorder allNotesOffRecorder(
        takeStart(project, "take.cc123.sources", mono, timeline));
    auto sourceANote = event(MidiTakeEventKind::noteOn, 0, 64, 100, 61, 1,
                             mono + 10, timeline + 10);
    sourceANote.sourceSlot = 3;
    auto sourceBNote = event(MidiTakeEventKind::noteOn, 0, 67, 100, 62, 2,
                             mono + 20, timeline + 20);
    sourceBNote.sourceSlot = 4;
    CHECK(allNotesOffRecorder.record(sourceANote));
    CHECK(allNotesOffRecorder.record(sourceBNote));
    auto sourceAOff = event(MidiTakeEventKind::allNotesOff, 0, 123, 0, 0, 3,
                            mono + 30, timeline + 30);
    sourceAOff.sourceSlot = 3;
    CHECK(allNotesOffRecorder.record(sourceAOff));
    auto sourceBNoteOff = event(MidiTakeEventKind::noteOff, 0, 67, 0, 62, 4,
                                mono + 50, timeline + 50);
    sourceBNoteOff.sourceSlot = 4;
    CHECK(allNotesOffRecorder.record(sourceBNoteOff));
    const TakePlan allNotesOffPlan =
        allNotesOffRecorder.finish(MidiTakeBoundary{mono + 100, timeline + 100, 0});
    REQUIRE(allNotesOffPlan.state == TakePlanState::ready);
    const TakeNote* sourceANoteResult = takeNoteByToken(allNotesOffPlan, 61);
    const TakeNote* sourceBNoteResult = takeNoteByToken(allNotesOffPlan, 62);
    REQUIRE(sourceANoteResult != nullptr);
    REQUIRE(sourceBNoteResult != nullptr);
    CHECK(sourceANoteResult->sourceEndFrame == mono + 30);
    CHECK(sourceBNoteResult->sourceEndFrame == mono + 50);
    CHECK(allNotesOffPlan.midiControls.empty());

    MidiTakeRecorder unspecifiedRecorder(
        takeStart(project, "take.cc123.unspecified", mono, timeline));
    CHECK(unspecifiedRecorder.record(sourceANote));
    CHECK(unspecifiedRecorder.record(sourceBNote));
    auto unspecifiedOff = event(MidiTakeEventKind::allNotesOff, 0, 123, 0, 0, 3,
                                mono + 30, timeline + 30);
    unspecifiedOff.sourceSlot = kUnspecifiedMidiSourceSlot;
    CHECK(unspecifiedRecorder.record(unspecifiedOff));
    const TakePlan unspecifiedPlan =
        unspecifiedRecorder.finish(MidiTakeBoundary{mono + 100, timeline + 100, 0});
    REQUIRE(unspecifiedPlan.state == TakePlanState::ready);
    const TakeNote* unspecifiedA = takeNoteByToken(unspecifiedPlan, 61);
    const TakeNote* unspecifiedB = takeNoteByToken(unspecifiedPlan, 62);
    REQUIRE(unspecifiedA != nullptr);
    REQUIRE(unspecifiedB != nullptr);
    CHECK(unspecifiedA->sourceEndFrame == mono + 30);
    CHECK(unspecifiedB->sourceEndFrame == mono + 30);
}

TEST_CASE("loop take folds overdub passes and splits held notes at the loop boundary") {
    Project project = blankProject();
    project.tempoMap = {{MusicalTime{0, 1}, 120.0, {}}};
    constexpr std::uint64_t mono = 20'000;
    const LoopRegion loop{24'000, 48'000, LoopMode::restartFromPreRoll};
    MidiTakeRecorder recorder(takeStart(project, "take.loop", mono, 47'000, 5, loop));

    CHECK(recorder.record(event(MidiTakeEventKind::noteOn, 4, 60, 100, 201, 1, mono + 100, 47'100, 5)));
    CHECK(recorder.record(event(MidiTakeEventKind::noteOff, 4, 60, 0, 201, 2, mono + 2'100, 25'100, 6)));
    CHECK(recorder.record(event(MidiTakeEventKind::noteOn, 4, 60, 80, 202, 3, mono + 7'000, 30'000, 6)));
    CHECK(recorder.record(event(MidiTakeEventKind::noteOff, 4, 60, 0, 202, 4, mono + 8'000, 31'000, 6)));
    // A same-boundary next-pass note must not leak into the stopped take.
    CHECK(recorder.record(event(MidiTakeEventKind::noteOn, 4, 72, 90, 203, 5, mono + 9'000, 32'000, 6)));

    const TakePlan plan = recorder.finish(MidiTakeBoundary{mono + 9'000, 32'000, 6});
    REQUIRE(plan.state == TakePlanState::ready);
    REQUIRE(plan.looped);
    REQUIRE(plan.notes.size() == 3);
    CHECK(plan.closedAtStop == 0);
    const TakeNote* firstFragment = takeNoteByToken(plan, 201);
    REQUIRE(firstFragment != nullptr);
    CHECK(beats(firstFragment->start) == doctest::Approx(0.9625));
    CHECK(beats(firstFragment->length) == doctest::Approx(0.0375));
    CHECK(firstFragment->loopPass == 5);
    const auto secondFragment = std::find_if(plan.notes.begin(), plan.notes.end(), [](const TakeNote& note) {
        return note.token == 201 && note.loopPass == 6;
    });
    REQUIRE(secondFragment != plan.notes.end());
    CHECK(beats(secondFragment->start) == doctest::Approx(0.0));
    CHECK(beats(secondFragment->length) == doctest::Approx(1'100.0 / 24'000.0));
    const TakeNote* overdub = takeNoteByToken(plan, 202);
    REQUIRE(overdub != nullptr);
    CHECK(beats(overdub->start) == doctest::Approx(0.25));
    CHECK(beats(overdub->length) == doctest::Approx(1'000.0 / 24'000.0));

    const auto applied = applyOperations(project, plan.operations);
    REQUIRE(applied.ok());
    const Pattern* pattern = findPattern(*applied.candidate, plan.patternId);
    REQUIRE(pattern != nullptr);
    REQUIRE(pattern->notes.size() == 3);
    CHECK(beats(pattern->loopDuration) == doctest::Approx(1.0));
    const Clip* clip = findClip(*applied.candidate, plan.clipId);
    REQUIRE(clip != nullptr);
    CHECK((clip->start == MusicalTime{1, 1}));
    CHECK((clip->length == MusicalTime{1, 1}));
    CHECK(clip->loop);
    CHECK(std::none_of(pattern->notes.begin(), pattern->notes.end(), [](const Note& note) {
        return note.pitch == 72;
    }));
}

TEST_CASE("overflow and a changed head retain an explicit partial take without rebasing") {
    Project project = blankProject();
    MidiTakeRecorder recorder(takeStart(project, "take.partial"));
    CHECK(recorder.record(event(MidiTakeEventKind::noteOn, 0, 60, 100, 301, 1, 5'100, 4'421)));
    CHECK(recorder.record(event(MidiTakeEventKind::noteOff, 0, 60, 0, 301, 2, 5'600, 4'921)));
    recorder.markOverflow(3);
    const TakePlan plan = recorder.finish(MidiTakeBoundary{6'000, 5'321, 0});
    REQUIRE(plan.state == TakePlanState::incomplete);
    CHECK(plan.overflowed);
    CHECK(plan.droppedEvents == 3);
    CHECK_FALSE(plan.commitEligible());
    CHECK(plan.commitEligible(true));
    CHECK(plan.matchesBase(project.id, "main", "frozen-head"));
    CHECK_FALSE(plan.matchesBase(project.id, "main", "advanced-head"));
    CHECK_FALSE(plan.operations.empty());
    CHECK(plan.expectedHead == "frozen-head");
}

TEST_CASE("one Session take batch preserves channel and timing and one undo removes the whole take") {
    ScratchRepository scratch("session-take");
    Project project = blankProject();
    project.tempoMap = {{MusicalTime{0, 1}, 137.3, {}}};
    auto session = Session::createNew(scratch.root, project, testOptions());
    const ClientContext client = ClientContext::trustedStudio();
    const SessionState frozen = session->state(client);
    MidiTakeStart start;
    start.takeId = "take.session";
    start.branch = frozen.activeBranch;
    start.headRevision = frozen.headRevision;
    start.project = session->snapshot(client, frozen.activeBranch, frozen.headRevision);
    start.trackId = instrumentTrack(start.project);
    start.monotonicStartFrame = 100;
    start.timelineStartFrame = 777;
    start.sampleRate = 48'000.0;
    MidiTakeRecorder recorder(std::move(start));
    CHECK(recorder.record(event(MidiTakeEventKind::noteOn, 7, 67, 111, 401, 1, 200, 877)));
    CHECK(recorder.record(event(MidiTakeEventKind::noteOff, 7, 67, 0, 401, 2, 900, 1'577)));
    const TakePlan plan = recorder.finish(MidiTakeBoundary{1'000, 1'677, 0});
    REQUIRE(plan.state == TakePlanState::ready);
    REQUIRE(plan.notes.size() == 1);

    const auto revision = commitOperations(*session, client, plan.branch, plan.expectedHead,
                                           plan.operations, "commit-midi-take");
    REQUIRE_FALSE(revision.empty());
    const Project committed = session->snapshot(client, plan.branch);
    const Pattern* pattern = findPattern(committed, plan.patternId);
    REQUIRE(pattern != nullptr);
    REQUIRE(pattern->notes.size() == 1);
    CHECK(pattern->notes.front().channel == 7);
    CHECK(pattern->notes.front().pitch == 67);
    CHECK(pattern->notes.front().velocity == doctest::Approx(111.0 / 127.0));
    CHECK(beats(pattern->notes.front().start) == doctest::Approx(beats(plan.notes.front().start)));
    CHECK(findClip(committed, plan.clipId) != nullptr);

    REQUIRE(session->undo(client, plan.branch).ok);
    const Project undone = session->snapshot(client, plan.branch);
    CHECK(findPattern(undone, plan.patternId) == nullptr);
    CHECK(findClip(undone, plan.clipId) == nullptr);
    CHECK(std::none_of(undone.patterns.begin(), undone.patterns.end(), [&](const Pattern& value) {
        return std::any_of(value.notes.begin(), value.notes.end(), [&](const Note& note) {
            return note.id.starts_with(plan.patternId + ".note.");
        });
    }));

    // A later head is a conflict, not an invitation to apply this retained take
    // against a newly selected base.
    const auto advanced = session->state(client).headRevision;
    CHECK_FALSE(plan.matchesBase(project.id, plan.branch, advanced));
    CHECK(plan.expectedHead != advanced);
    const SessionState staleState = session->state(client);
    MidiTakeStart staleStart;
    staleStart.takeId = "take.retained_conflict";
    staleStart.branch = staleState.activeBranch;
    staleStart.headRevision = staleState.headRevision;
    staleStart.project = session->snapshot(client, staleState.activeBranch, staleState.headRevision);
    staleStart.trackId = instrumentTrack(staleStart.project);
    staleStart.monotonicStartFrame = 10;
    staleStart.timelineStartFrame = 0;
    staleStart.sampleRate = 48'000.0;
    MidiTakeRecorder staleRecorder(std::move(staleStart));
    CHECK(staleRecorder.record(event(MidiTakeEventKind::noteOn, 0, 60, 100, 501, 1, 110, 100)));
    CHECK(staleRecorder.record(event(MidiTakeEventKind::noteOff, 0, 60, 0, 501, 2, 210, 200)));
    const TakePlan retained = staleRecorder.finish(MidiTakeBoundary{310, 300, 0});
    REQUIRE(retained.state == TakePlanState::ready);
    const auto unrelatedRevision = commitOperations(*session, client, retained.branch,
        retained.expectedHead, Json::array({{{"op", "track.rename"},
            {"track_id", retained.trackId}, {"name", "Renamed after take start"}}}),
        "advance-before-take");
    REQUIRE_FALSE(unrelatedRevision.empty());
    const auto staleEdit = rpc(*session, "edit", {
        {"branch", retained.branch}, {"base_revision", retained.expectedHead},
        {"idempotency_key", "stale-take-edit"}, {"label", "Stale take"},
        {"ops", retained.operations},
    }, client, "stale-take-request");
    CHECK(errorCode(staleEdit) == "STALE_REVISION");
    CHECK_FALSE(retained.operations.empty());
    CHECK(retained.expectedHead != session->state(client).headRevision);
    CHECK_FALSE(retained.matchesBase(project.id, retained.branch,
                                    session->state(client).headRevision));
    CHECK(findPattern(session->snapshot(client, retained.branch), retained.patternId) == nullptr);
}
