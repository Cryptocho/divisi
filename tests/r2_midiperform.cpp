#include <divisi/commands.hpp>
#include <divisi/live.hpp>
#include <divisi/take.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>
namespace {
using namespace divisi;
constexpr std::uint32_t kBlock = 128;

[[nodiscard]] Project makeProject() {
    Project project;
    project.id = "r2.midiperform.project";
    project.name = "MIDI performance control test";
    project.sampleRate = 48'000;
    project.tempoMap = {{MusicalTime{0, 1}, 120.0, {}}};

    Track voice;
    voice.id = "r2.midiperform.voice";
    voice.name = "Voice";
    voice.kind = TrackKind::instrument;
    voice.outputId = "r2.midiperform.master";
    voice.deviceIds = {"r2.midiperform.synth"};
    Track master;
    master.id = "r2.midiperform.master";
    master.name = "Master";
    master.kind = TrackKind::master;
    master.order = 1;
    project.tracks = {voice, master};

    Device synth;
    synth.id = "r2.midiperform.synth";
    synth.kind = "synth";
    synth.seed = 123;
    synth.parameters = {{"level", 1.0}, {"unison", 1.0}, {"detune_cents", 0.0},
        {"stereo_width", 0.0}, {"attack_ms", 0.0}, {"decay_ms", 0.0},
        {"sustain", 1.0}, {"release_ms", 0.0}, {"sub_level", 0.0},
        {"oscillator2_level", 0.0}, {"waveform", 4.0}};
    project.devices.push_back(std::move(synth));
    return project;
}
[[nodiscard]] Project makeWetProject() {
    Project project = makeProject();
    Track* voice = findTrack(project, "r2.midiperform.voice");
    Device* synth = findDevice(project, "r2.midiperform.synth");
    if (voice != nullptr) voice->deviceIds.push_back("r2.midiperform.delay");
    if (synth != nullptr) synth->parameters["release_ms"] = 40.0;
    Device delay;
    delay.id = "r2.midiperform.delay";
    delay.kind = "delay";
    delay.parameters = {{"time_ms", 1.0}, {"feedback", 0.1}, {"wet", 0.8},
                        {"sync", 0.0}, {"division_beats", 1.0}};
    project.devices.push_back(std::move(delay));
    return project;
}

void addUnrelatedTrack(Project& project, std::string_view suffix) {
    const Device* original = findDevice(project, "r2.midiperform.synth");
    if (original == nullptr) return;
    Device extraDevice = *original;
    extraDevice.id = "r2.midiperform.extra.synth";
    Track extraTrack;
    extraTrack.id = "r2.midiperform.extra.track";
    extraTrack.name = "Unrelated";
    extraTrack.kind = TrackKind::instrument;
    extraTrack.order = 2;
    extraTrack.outputId = "r2.midiperform.master";
    extraTrack.deviceIds = {extraDevice.id};
    extraTrack.name += std::string(suffix);
    project.tracks.push_back(std::move(extraTrack));
    project.devices.push_back(std::move(extraDevice));
}

[[nodiscard]] LiveCommittedSnapshot snapshot(Project project, std::string revision) {
    LiveCommittedSnapshot result;
    result.project = std::make_shared<const Project>(std::move(project));
    result.branch = "main";
    result.revision = std::move(revision);
    result.compileOptions.engine.sampleRate = 48'000.0;
    result.compileOptions.engine.maxFrames = 512;
    return result;
}

[[nodiscard]] bool processBlock(LiveRuntime& live, std::array<float, kBlock>& left,
                                std::array<float, kBlock>& right) {
    return live.process(left.data(), right.data(), kBlock, 48'000);
}

[[nodiscard]] bool waitForActive(LiveRuntime& live, std::string_view revision) {
    std::array<float, kBlock> left{};
    std::array<float, kBlock> right{};
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    do {
        if (!processBlock(live, left, right)) return false;
        const auto status = live.graph_status();
        if (status.activeRevision == revision && status.activeRequest == status.request) return true;
        std::this_thread::yield();
    } while (std::chrono::steady_clock::now() < deadline);
    return false;
}
[[nodiscard]] bool waitForActiveAtAudioCadence(LiveRuntime& live,
                                               std::string_view revision) {
    using Clock = std::chrono::steady_clock;
    std::array<float, kBlock> left{};
    std::array<float, kBlock> right{};
    const auto deadline = Clock::now() + std::chrono::seconds(5);
    const auto interval = std::chrono::duration_cast<Clock::duration>(
        std::chrono::duration<double>(static_cast<double>(kBlock) / 48'000.0));
    auto nextCallback = Clock::now();
    do {
        if (!processBlock(live, left, right)) return false;
        const auto status = live.graph_status();
        if (status.activeRevision == revision && status.activeRequest == status.request)
            return true;
        nextCallback += interval;
        std::this_thread::sleep_until(nextCallback);
    } while (Clock::now() < deadline);
    return false;
}
[[nodiscard]] bool waitForCompile(LiveRuntime& live) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    do {
        if (!live.graph_status().compiling) return true;
        std::this_thread::yield();
    } while (std::chrono::steady_clock::now() < deadline);
    return false;
}

[[nodiscard]] MidiInputEvent input(std::uint64_t cycleStart, std::uint32_t offset,
                                   std::uint64_t sequence, MidiInputKind kind,
                                   std::uint8_t channel = 0, std::uint8_t data1 = 0,
                                   std::uint8_t data2 = 0,
                                   std::uint32_t sourceSlot = 0) {
    MidiInputEvent event;
    event.cycleStartFrame = cycleStart;
    event.sourceFrame = cycleStart + offset;
    event.frameOffset = offset;
    event.sourceSequence = sequence;
    event.sourceSampleRate = 48'000;
    event.sourceClockId = 1;
    event.sourceSlot = sourceSlot;
    event.kind = kind;
    event.channel = channel;
    event.data1 = data1;
    event.data2 = data2;
    return event;
}

[[nodiscard]] MidiTakeEvent takeEvent(const LiveTakeCaptureEvent& captured) {
    MidiTakeEvent event;
    switch (captured.midiKind) {
    case MidiInputKind::noteOn: event.kind = MidiTakeEventKind::noteOn; break;
    case MidiInputKind::noteOff: event.kind = MidiTakeEventKind::noteOff; break;
    case MidiInputKind::sustain: event.kind = MidiTakeEventKind::sustain; break;
    case MidiInputKind::allNotesOff: event.kind = MidiTakeEventKind::allNotesOff; break;
    case MidiInputKind::controlChange: event.kind = MidiTakeEventKind::controlChange; break;
    case MidiInputKind::pitchBend: event.kind = MidiTakeEventKind::pitchBend; break;
    case MidiInputKind::watermark:
    case MidiInputKind::captureLoss:
    case MidiInputKind::sourceTerminated: break;
    }
    event.channel = captured.channel;
    event.pitch = captured.pitch;
    event.velocity = captured.velocity;
    event.token = captured.token;
    event.sequence = captured.sequence;
    event.monotonicFrame = captured.monotonicFrame;
    event.timelineFrame = captured.timelineFrame;
    event.loopPass = captured.loopPass;
    event.controller = captured.controller;
    event.value = captured.value;
    return event;
}

[[nodiscard]] double energy(const std::array<float, kBlock>& left,
                            const std::array<float, kBlock>& right) {
    double result = 0.0;
    for (std::size_t i = 0; i < left.size(); ++i)
        result += static_cast<double>(left[i]) * left[i] +
                  static_cast<double>(right[i]) * right[i];
    return result;
}
[[nodiscard]] double zeroCrossingFrequency(const std::vector<float>& samples) {
    if (samples.size() < 2) return 0.0;
    std::size_t crossings = 0;
    for (std::size_t index = 1; index < samples.size(); ++index)
        if ((samples[index - 1] <= 0.0F && samples[index] > 0.0F) ||
            (samples[index - 1] >= 0.0F && samples[index] < 0.0F))
            ++crossings;
    return static_cast<double>(crossings) * 48'000.0 /
           (2.0 * static_cast<double>(samples.size() - 1));
}
} // namespace

TEST_CASE("live MIDI controls sound, survive note dispatch, and produce an audible Take pattern") {
    Project original = makeProject();
    LiveRuntime live;
    LiveRuntime reference;
    REQUIRE(live.publish_committed_snapshot(snapshot(original, "r2-live")));
    REQUIRE(reference.publish_committed_snapshot(snapshot(original, "r2-reference")));
    REQUIRE(waitForActive(live, "r2-live"));
    REQUIRE(waitForActive(reference, "r2-reference"));
    REQUIRE(live.set_active_input_track("r2.midiperform.voice"));
    REQUIRE(reference.set_active_input_track("r2.midiperform.voice"));
    REQUIRE(live.play());
    REQUIRE(reference.play());

    std::array<float, kBlock> liveLeft{};
    std::array<float, kBlock> liveRight{};
    std::array<float, kBlock> referenceLeft{};
    std::array<float, kBlock> referenceRight{};
    REQUIRE(processBlock(live, liveLeft, liveRight));
    REQUIRE(processBlock(reference, referenceLeft, referenceRight));
    constexpr std::uint64_t takeId = 91;
    REQUIRE(live.begin_take(takeId));
    REQUIRE(processBlock(live, liveLeft, liveRight));
    REQUIRE(processBlock(reference, referenceLeft, referenceRight));

    const std::uint64_t eventFrame = live.transport().monotonicFrame;
    REQUIRE(live.submit_midi_input(input(eventFrame, 0, 1,
        MidiInputKind::controlChange, 2, 7, 48)));
    // Asymmetric data verifies MIDI 1.0 LSB-first, MSB-second assembly.
    REQUIRE(live.submit_midi_input(input(eventFrame, 0, 2,
        MidiInputKind::pitchBend, 2, 5, 100)));
    REQUIRE(live.submit_midi_input(input(eventFrame, 0, 3,
        MidiInputKind::controlChange, 3, 7, 0)));
    REQUIRE(live.submit_midi_input(input(eventFrame, 16, 4,
        MidiInputKind::noteOn, 2, 60, 96)));
    REQUIRE(live.submit_midi_input(input(eventFrame, 96, 5,
        MidiInputKind::noteOff, 2, 60, 0)));
    REQUIRE(live.submit_midi_input(input(eventFrame, kBlock, 6,
        MidiInputKind::watermark)));

    REQUIRE(reference.submit_midi_input(input(eventFrame, 16, 1,
        MidiInputKind::noteOn, 2, 60, 96)));
    REQUIRE(reference.submit_midi_input(input(eventFrame, 96, 2,
        MidiInputKind::noteOff, 2, 60, 0)));
    REQUIRE(reference.submit_midi_input(input(eventFrame, kBlock, 3,
        MidiInputKind::watermark)));
    REQUIRE(processBlock(live, liveLeft, liveRight));
    REQUIRE(processBlock(reference, referenceLeft, referenceRight));
    const double liveEnergy = energy(liveLeft, liveRight);
    const double referenceEnergy = energy(referenceLeft, referenceRight);
    CHECK(liveEnergy > 1.0e-8);
    CHECK(referenceEnergy > 1.0e-8);
    CHECK(liveEnergy < referenceEnergy * 0.8);

    REQUIRE(live.end_take(takeId));
    const std::uint64_t stopFrame = live.transport().monotonicFrame;
    REQUIRE(live.submit_midi_input(input(stopFrame, kBlock, 7,
        MidiInputKind::watermark)));
    REQUIRE(processBlock(live, liveLeft, liveRight));
    REQUIRE(processBlock(reference, referenceLeft, referenceRight));
    std::vector<LiveTakeCaptureEvent> capture;
    LiveTakeCaptureEvent captured;
    while (live.poll_take_capture(captured)) capture.push_back(captured);
    REQUIRE(capture.size() >= 5);
    REQUIRE(capture.front().captureKind == LiveTakeCaptureKind::startBoundary);
    REQUIRE(capture.back().captureKind == LiveTakeCaptureKind::stopBoundary);
    const std::uint64_t repeatedFrame = live.transport().monotonicFrame;
    const std::uint64_t referenceRepeatedFrame =
        reference.transport().monotonicFrame;
    REQUIRE(live.submit_midi_input(input(repeatedFrame, 0, 8,
        MidiInputKind::noteOn, 2, 64, 96)));
    REQUIRE(live.submit_midi_input(input(repeatedFrame, 96, 9,
        MidiInputKind::noteOff, 2, 64, 0)));
    REQUIRE(live.submit_midi_input(input(repeatedFrame, kBlock, 10,
        MidiInputKind::watermark)));
    REQUIRE(reference.submit_midi_input(input(referenceRepeatedFrame, 0, 4,
        MidiInputKind::noteOn, 2, 64, 96)));
    REQUIRE(reference.submit_midi_input(input(referenceRepeatedFrame, 96, 5,
        MidiInputKind::noteOff, 2, 64, 0)));
    REQUIRE(reference.submit_midi_input(input(referenceRepeatedFrame, kBlock, 6,
        MidiInputKind::watermark)));
    REQUIRE(processBlock(live, liveLeft, liveRight));
    REQUIRE(processBlock(reference, referenceLeft, referenceRight));
    CHECK(energy(liveLeft, liveRight) > 1.0e-8);
    CHECK(energy(referenceLeft, referenceRight) > 1.0e-8);
    CHECK(energy(liveLeft, liveRight) < energy(referenceLeft, referenceRight) * 0.8);

    MidiTakeStart start;
    start.takeId = "r2.take.performance";
    start.branch = "main";
    start.headRevision = "r2-live";
    start.trackId = "r2.midiperform.voice";
    start.project = original;
    start.monotonicStartFrame = capture.front().monotonicFrame;
    start.timelineStartFrame = capture.front().timelineFrame;
    start.loopPassStart = capture.front().loopPass;
    start.sampleRate = 48'000.0;
    MidiTakeRecorder recorder(std::move(start));
    for (const auto& item : capture) {
        if (item.captureKind != LiveTakeCaptureKind::midi) continue;
        CHECK(item.monotonicFrame < capture.back().monotonicFrame);
        REQUIRE(recorder.record(takeEvent(item)));
    }
    const TakePlan plan = recorder.finish({capture.back().monotonicFrame,
        capture.back().timelineFrame, capture.back().loopPass});
    REQUIRE(plan.state == TakePlanState::ready);
    REQUIRE(plan.notes.size() == 1);
    REQUIRE(plan.midiControls.size() == 3);
    CHECK(plan.midiControls[0].channel == 2);
    CHECK(plan.midiControls[0].kind == MidiControlKind::controlChange);
    CHECK(plan.midiControls[0].controller == 7);
    CHECK(plan.midiControls[0].value == 48);
    CHECK(plan.midiControls[1].channel == 2);
    CHECK(plan.midiControls[1].kind == MidiControlKind::pitchBend);
    CHECK(plan.midiControls[1].controller == 0);
    CHECK(plan.midiControls[1].value == 12805);
    CHECK(plan.midiControls[2].channel == 3);
    CHECK(plan.midiControls[2].controller == 7);
    CHECK(plan.midiControls[2].value == 0);

    const OperationResult applied = applyOperations(original, plan.operations);
    REQUIRE(applied.ok());
    Project recorded = *applied.candidate;
    const Pattern* recordedPattern = findPattern(recorded, plan.patternId);
    REQUIRE(recordedPattern != nullptr);
    REQUIRE(recordedPattern->midiControls.size() == 3);
    CHECK(recordedPattern->midiControls[0].channel == 2);
    CHECK(recordedPattern->midiControls[0].controller == 7);
    CHECK(recordedPattern->midiControls[1].kind == MidiControlKind::pitchBend);
    CHECK(recordedPattern->midiControls[2].channel == 3);
    Project unmodulated = recorded;
    auto pattern = std::find_if(unmodulated.patterns.begin(), unmodulated.patterns.end(),
        [&](const Pattern& item) { return item.id == plan.patternId; });
    REQUIRE(pattern != unmodulated.patterns.end());
    pattern->midiControls.clear();

    LiveRuntime audition;
    LiveRuntime unmodulatedAudition;
    REQUIRE(audition.publish_committed_snapshot(snapshot(recorded, "r2-take-audition")));
    REQUIRE(unmodulatedAudition.publish_committed_snapshot(
        snapshot(unmodulated, "r2-take-reference")));
    REQUIRE(waitForActive(audition, "r2-take-audition"));
    REQUIRE(waitForActive(unmodulatedAudition, "r2-take-reference"));
    REQUIRE(audition.play());
    REQUIRE(unmodulatedAudition.play());
    double auditionEnergy = 0.0;
    double unmodulatedEnergy = 0.0;
    double difference = 0.0;
    for (int block = 0; block < 5; ++block) {
        REQUIRE(processBlock(audition, liveLeft, liveRight));
        REQUIRE(processBlock(unmodulatedAudition, referenceLeft, referenceRight));
        auditionEnergy += energy(liveLeft, liveRight);
        unmodulatedEnergy += energy(referenceLeft, referenceRight);
        for (std::size_t i = 0; i < liveLeft.size(); ++i)
            difference += std::abs(static_cast<double>(liveLeft[i] - referenceLeft[i])) +
                          std::abs(static_cast<double>(liveRight[i] - referenceRight[i]));
    }
    CHECK(auditionEnergy > 1.0e-8);
    CHECK(unmodulatedEnergy > 1.0e-8);
    CHECK(difference > 1.0e-4);
    CHECK(auditionEnergy < unmodulatedEnergy * 0.8);
}
TEST_CASE("control-only Take folds loop passes, preserves tie order, and excludes its stop boundary") {
    Project project = makeProject();
    MidiTakeStart start;
    start.takeId = "r2.take.controls-only";
    start.branch = "main";
    start.headRevision = "r2-controls";
    start.trackId = "r2.midiperform.voice";
    start.project = project;
    start.monotonicStartFrame = 10'000;
    start.timelineStartFrame = 0;
    start.sampleRate = 48'000.0;
    start.loop = LoopRegion{0, 24'000};
    MidiTakeRecorder recorder(std::move(start));

    MidiTakeEvent first;
    first.kind = MidiTakeEventKind::controlChange;
    first.channel = 4;
    first.controller = 10;
    first.value = 32;
    first.sequence = 1;
    first.monotonicFrame = 10'100;
    first.timelineFrame = 100;
    CHECK(recorder.record(first));

    MidiTakeEvent second = first;
    second.controller = 1;
    second.value = 90;
    second.sequence = 2;
    second.monotonicFrame = 34'100;
    second.loopPass = 1;
    CHECK(recorder.record(second));

    MidiTakeEvent atStop = second;
    atStop.value = 127;
    atStop.sequence = 3;
    atStop.monotonicFrame = 34'200;
    atStop.timelineFrame = 200;
    CHECK(recorder.record(atStop));

    const TakePlan plan = recorder.finish({34'200, 200, 1});
    REQUIRE(plan.state == TakePlanState::ready);
    CHECK(plan.notes.empty());
    REQUIRE(plan.midiControls.size() == 2);
    CHECK(plan.midiControls[0].kind == MidiControlKind::controlChange);
    CHECK(plan.midiControls[0].controller == 10);
    CHECK(plan.midiControls[0].value == 32);
    CHECK(plan.midiControls[1].controller == 1);
    CHECK(plan.midiControls[1].value == 90);
    CHECK(plan.midiControls[0].at == plan.midiControls[1].at);
    CHECK(plan.midiControls[0].loopPass == 0);
    CHECK(plan.midiControls[1].loopPass == 1);
    REQUIRE(plan.operations.front().at("op") == "pattern.create");
    const auto& patternJson = plan.operations.front().at("pattern");
    REQUIRE(patternJson.at("midi_controls").size() == 2);
    const OperationResult applied = applyOperations(project, plan.operations);
    REQUIRE(applied.ok());
    const Pattern* pattern = findPattern(*applied.candidate, plan.patternId);
    REQUIRE(pattern != nullptr);
    REQUIRE(pattern->midiControls.size() == 2);
    CHECK(pattern->midiControls[0].channel == 4);
    CHECK(pattern->midiControls[1].controller == 1);
}
TEST_CASE("centered pitch bend without notes does not block wet graph adoption") {
    Project project = makeWetProject();
    LiveRuntime live;
    REQUIRE(live.publish_committed_snapshot(snapshot(project, "r2-bend-wet")));
    REQUIRE(waitForActive(live, "r2-bend-wet"));
    REQUIRE(live.set_active_input_track("r2.midiperform.voice"));
    REQUIRE(live.play());
    std::array<float, kBlock> left{};
    std::array<float, kBlock> right{};
    REQUIRE(processBlock(live, left, right));

    const std::uint64_t frame = live.transport().monotonicFrame;
    REQUIRE(live.submit_midi_input(input(frame, 0, 1,
        MidiInputKind::pitchBend, 2, 0, 64)));
    REQUIRE(live.submit_midi_input(input(frame, kBlock, 2,
        MidiInputKind::watermark)));
    REQUIRE(processBlock(live, left, right));
    CHECK(live.stats().midiActiveNotes == 0);

    Project update = project;
    addUnrelatedTrack(update, "-bend");
    REQUIRE(live.publish_committed_snapshot(snapshot(std::move(update), "r2-bend-wet-next")));
    const bool adopted = waitForActiveAtAudioCadence(live, "r2-bend-wet-next");
        const auto status = live.graph_status();
        const auto stats = live.stats();
        const auto transport = live.transport();
        INFO("wet bend adoption failed: project=" << project.id
            << " track=" << project.tracks.front().id
            << " active=" << status.activeRevision
            << " requested=" << status.requestedRevision
            << " request=" << status.request << " activeRequest=" << status.activeRequest
            << " compiling=" << status.compiling << " error=" << status.error
            << " adoptions=" << stats.graphAdoptions
            << " renderFailures=" << stats.renderFailures
            << " renderedCallbacks=" << stats.renderedCallbacks
            << " state=" << static_cast<int>(transport.state)
            << " frame=" << transport.monotonicFrame);
    CHECK(adopted);
    CHECK(live.transport().state == LiveTransportSnapshot::State::playing);
}

TEST_CASE("wet tail with live note and CC drains after natural release before adoption") {
    Project project = makeWetProject();
    LiveRuntime live;
    REQUIRE(live.publish_committed_snapshot(snapshot(project, "r2-note-wet")));
    REQUIRE(waitForActive(live, "r2-note-wet"));
    REQUIRE(live.set_active_input_track("r2.midiperform.voice"));
    REQUIRE(live.play());
    std::array<float, kBlock> left{};
    std::array<float, kBlock> right{};
    REQUIRE(processBlock(live, left, right));

    const std::uint64_t eventFrame = live.transport().monotonicFrame;
    REQUIRE(live.submit_midi_input(input(eventFrame, 0, 1,
        MidiInputKind::controlChange, 2, 7, 96)));
    REQUIRE(live.submit_midi_input(input(eventFrame, 0, 2,
        MidiInputKind::noteOn, 2, 60, 96)));
    REQUIRE(live.submit_midi_input(input(eventFrame, kBlock, 3,
        MidiInputKind::watermark)));
    REQUIRE(processBlock(live, left, right));
    REQUIRE(live.stats().midiActiveNotes == 1);

    Project update = project;
    addUnrelatedTrack(update, "-release");
    REQUIRE(live.publish_committed_snapshot(snapshot(std::move(update), "r2-note-wet-next")));
    CHECK(waitForCompile(live));
    for (int block = 0; block < 4; ++block)
        REQUIRE(processBlock(live, left, right));
    CHECK(live.graph_status().activeRevision == "r2-note-wet");
    CHECK(live.stats().midiActiveNotes == 1);

    const std::uint64_t releaseFrame = live.transport().monotonicFrame;
    REQUIRE(live.submit_midi_input(input(releaseFrame, 0, 4,
        MidiInputKind::noteOff, 2, 60, 0)));
    REQUIRE(live.submit_midi_input(input(releaseFrame, kBlock, 5,
        MidiInputKind::watermark)));
    REQUIRE(processBlock(live, left, right));
    CHECK(live.stats().midiActiveNotes == 0);
    const bool adopted = waitForActiveAtAudioCadence(live, "r2-note-wet-next");
        const auto status = live.graph_status();
        const auto stats = live.stats();
        const auto transport = live.transport();
        INFO("wet note adoption failed: project=" << project.id
            << " track=" << project.tracks.front().id
            << " active=" << status.activeRevision
            << " requested=" << status.requestedRevision
            << " request=" << status.request << " activeRequest=" << status.activeRequest
            << " compiling=" << status.compiling << " error=" << status.error
            << " adoptions=" << stats.graphAdoptions
            << " renderFailures=" << stats.renderFailures
            << " renderedCallbacks=" << stats.renderedCallbacks
            << " midiApplied=" << stats.midiInputAppliedEvents
            << " midiDropped=" << stats.midiInputDroppedEvents
            << " activeNotes=" << stats.midiActiveNotes
            << " state=" << static_cast<int>(transport.state)
            << " frame=" << transport.monotonicFrame);
    CHECK(adopted);
    CHECK(live.transport().state == LiveTransportSnapshot::State::playing);
}
TEST_CASE("disconnect restores neutral CC74/CC1 and reapplies another source owner") {
    Project project = makeProject();
    Device* synth = findDevice(project, "r2.midiperform.synth");
    REQUIRE(synth != nullptr);
    synth->parameters["waveform"] = 0.0;
    synth->parameters["macro1"] = 0.75;
    synth->parameters["mod_timbre_pitch_semitones"] = 12.0;
    synth->parameters["mod_macro1_pitch_semitones"] = 12.0;

    LiveRuntime live;
    LiveRuntime reference;
    REQUIRE(live.publish_committed_snapshot(snapshot(project, "r2-cc74-live")));
    REQUIRE(reference.publish_committed_snapshot(snapshot(project, "r2-cc74-reference")));
    REQUIRE(waitForActive(live, "r2-cc74-live"));
    REQUIRE(waitForActive(reference, "r2-cc74-reference"));
    REQUIRE(live.set_active_input_track("r2.midiperform.voice"));
    REQUIRE(reference.set_active_input_track("r2.midiperform.voice"));
    REQUIRE(live.play());
    REQUIRE(reference.play());
    std::array<float, kBlock> liveLeft{};
    std::array<float, kBlock> liveRight{};
    std::array<float, kBlock> referenceLeft{};
    std::array<float, kBlock> referenceRight{};
    REQUIRE(processBlock(live, liveLeft, liveRight));
    REQUIRE(processBlock(reference, referenceLeft, referenceRight));

    const std::uint64_t eventFrame = live.transport().monotonicFrame;
    REQUIRE(live.submit_midi_input(input(eventFrame, 0, 1,
        MidiInputKind::controlChange, 2, 74, 127, 0)));
    REQUIRE(live.submit_midi_input(input(eventFrame, 0, 2,
        MidiInputKind::controlChange, 2, 1, 96, 0)));
    REQUIRE(live.submit_midi_input(input(eventFrame, 0, 1,
        MidiInputKind::controlChange, 2, 7, 80, 1)));
    REQUIRE(live.submit_midi_input(input(eventFrame, 16, 3,
        MidiInputKind::noteOn, 2, 72, 96, 0)));
    REQUIRE(live.submit_midi_input(input(eventFrame, kBlock, 4,
        MidiInputKind::watermark, 0, 0, 0, 0)));
    REQUIRE(live.submit_midi_input(input(eventFrame, kBlock, 2,
        MidiInputKind::watermark, 0, 0, 0, 1)));

    const std::uint64_t referenceEventFrame = reference.transport().monotonicFrame;
    REQUIRE(reference.submit_midi_input(input(referenceEventFrame, 0, 1,
        MidiInputKind::controlChange, 2, 7, 80, 0)));
    REQUIRE(reference.submit_midi_input(input(referenceEventFrame, 16, 2,
        MidiInputKind::noteOn, 2, 72, 96, 0)));
    REQUIRE(reference.submit_midi_input(input(referenceEventFrame, kBlock, 3,
        MidiInputKind::watermark, 0, 0, 0, 0)));

    std::vector<float> liveSamples;
    std::vector<float> referenceSamples;
    liveSamples.reserve(16U * kBlock);
    referenceSamples.reserve(16U * kBlock);
    for (int block = 0; block < 16; ++block) {
        REQUIRE(processBlock(live, liveLeft, liveRight));
        REQUIRE(processBlock(reference, referenceLeft, referenceRight));
        liveSamples.insert(liveSamples.end(), liveLeft.begin(), liveLeft.end());
        referenceSamples.insert(referenceSamples.end(),
                                referenceLeft.begin(), referenceLeft.end());
    }
    const double timbreFrequency = zeroCrossingFrequency(liveSamples);
    const double initialReferenceFrequency = zeroCrossingFrequency(referenceSamples);
    CHECK(timbreFrequency > initialReferenceFrequency * 1.7);

    const std::uint64_t firstLiveOffFrame = live.transport().monotonicFrame;
    const std::uint64_t firstReferenceOffFrame = reference.transport().monotonicFrame;
    REQUIRE(live.submit_midi_input(input(firstLiveOffFrame, 0, 5,
        MidiInputKind::noteOff, 2, 72, 0, 0)));
    REQUIRE(live.submit_midi_input(input(firstLiveOffFrame, kBlock, 6,
        MidiInputKind::watermark, 0, 0, 0, 0)));
    REQUIRE(reference.submit_midi_input(input(firstReferenceOffFrame, 0, 4,
        MidiInputKind::noteOff, 2, 72, 0, 0)));
    REQUIRE(reference.submit_midi_input(input(firstReferenceOffFrame, kBlock, 5,
        MidiInputKind::watermark, 0, 0, 0, 0)));
    REQUIRE(processBlock(live, liveLeft, liveRight));
    REQUIRE(processBlock(reference, referenceLeft, referenceRight));
    const std::uint64_t resetFrame = live.transport().monotonicFrame;
    REQUIRE(live.submit_midi_input(input(resetFrame, 0, 7,
        MidiInputKind::controlChange, 2, 1, 0, 0)));
    REQUIRE(live.submit_midi_input(input(resetFrame, kBlock, 8,
        MidiInputKind::watermark, 0, 0, 0, 0)));
    REQUIRE(processBlock(live, liveLeft, liveRight));
    REQUIRE(processBlock(reference, referenceLeft, referenceRight));

    REQUIRE(live.disconnect_midi_source(0));
    REQUIRE(processBlock(live, liveLeft, liveRight));
    REQUIRE(processBlock(reference, referenceLeft, referenceRight));

    const std::uint64_t liveFrame = live.transport().monotonicFrame;
    const std::uint64_t referenceFrame = reference.transport().monotonicFrame;
    REQUIRE(live.submit_midi_input(input(liveFrame, 0, 3,
        MidiInputKind::noteOn, 2, 72, 96, 1)));
    REQUIRE(live.submit_midi_input(input(liveFrame, kBlock, 4,
        MidiInputKind::watermark, 0, 0, 0, 1)));
    REQUIRE(reference.submit_midi_input(input(referenceFrame, 0, 6,
        MidiInputKind::noteOn, 2, 72, 96, 0)));
    REQUIRE(reference.submit_midi_input(input(referenceFrame, kBlock, 7,
        MidiInputKind::watermark, 0, 0, 0, 0)));

    liveSamples.clear();
    referenceSamples.clear();
    double liveEnergy = 0.0;
    double referenceEnergy = 0.0;
    for (int block = 0; block < 16; ++block) {
        REQUIRE(processBlock(live, liveLeft, liveRight));
        REQUIRE(processBlock(reference, referenceLeft, referenceRight));
        liveSamples.insert(liveSamples.end(), liveLeft.begin(), liveLeft.end());
        referenceSamples.insert(referenceSamples.end(),
                                referenceLeft.begin(), referenceLeft.end());
        liveEnergy += energy(liveLeft, liveRight);
        referenceEnergy += energy(referenceLeft, referenceRight);
    }
    const double liveFrequency = zeroCrossingFrequency(liveSamples);
    const double referenceFrequency = zeroCrossingFrequency(referenceSamples);
    CHECK(liveFrequency > 200.0);
    CHECK(referenceFrequency > 200.0);
    CHECK(std::abs(liveFrequency - referenceFrequency) < 35.0);
    CHECK(liveEnergy > 0.0);
    CHECK(referenceEnergy > 0.0);
    CHECK(liveEnergy < referenceEnergy * 1.3);
    CHECK(liveEnergy > referenceEnergy * 0.7);

    const std::uint64_t liveOffFrame = live.transport().monotonicFrame;
    const std::uint64_t referenceOffFrame = reference.transport().monotonicFrame;
    REQUIRE(live.submit_midi_input(input(liveOffFrame, 0, 5,
        MidiInputKind::noteOff, 2, 72, 0, 1)));
    REQUIRE(live.submit_midi_input(input(liveOffFrame, kBlock, 6,
        MidiInputKind::watermark, 0, 0, 0, 1)));
    REQUIRE(reference.submit_midi_input(input(referenceOffFrame, 0, 8,
        MidiInputKind::noteOff, 2, 72, 0, 0)));
    REQUIRE(reference.submit_midi_input(input(referenceOffFrame, kBlock, 9,
        MidiInputKind::watermark, 0, 0, 0, 0)));
    REQUIRE(processBlock(live, liveLeft, liveRight));
    REQUIRE(processBlock(reference, referenceLeft, referenceRight));
}
TEST_CASE("live pitch bend changes only its MIDI channel and reaches the Engine") {
    Project project = makeProject();
    Device* synth = findDevice(project, "r2.midiperform.synth");
    REQUIRE(synth != nullptr);
    synth->parameters["waveform"] = 0.0;
    synth->parameters["release_ms"] = 0.0;
    LiveRuntime live;
    LiveRuntime reference;
    REQUIRE(live.publish_committed_snapshot(snapshot(project, "r2-bend-live")));
    REQUIRE(reference.publish_committed_snapshot(snapshot(project, "r2-bend-reference")));
    REQUIRE(waitForActive(live, "r2-bend-live"));
    REQUIRE(waitForActive(reference, "r2-bend-reference"));
    REQUIRE(live.set_active_input_track("r2.midiperform.voice"));
    REQUIRE(reference.set_active_input_track("r2.midiperform.voice"));
    REQUIRE(live.play());
    REQUIRE(reference.play());
    std::array<float, kBlock> liveLeft{};
    std::array<float, kBlock> liveRight{};
    std::array<float, kBlock> referenceLeft{};
    std::array<float, kBlock> referenceRight{};
    REQUIRE(processBlock(live, liveLeft, liveRight));
    REQUIRE(processBlock(reference, referenceLeft, referenceRight));

    const std::uint64_t liveStart = live.transport().monotonicFrame;
    const std::uint64_t referenceStart = reference.transport().monotonicFrame;
    REQUIRE(live.submit_midi_input(input(liveStart, 0, 1,
        MidiInputKind::pitchBend, 2, 1, 127)));
    REQUIRE(live.submit_midi_input(input(liveStart, 0, 2,
        MidiInputKind::noteOn, 2, 60, 96)));
    REQUIRE(live.submit_midi_input(input(liveStart, kBlock, 3,
        MidiInputKind::watermark)));
    REQUIRE(reference.submit_midi_input(input(referenceStart, 0, 1,
        MidiInputKind::noteOn, 2, 60, 96)));
    REQUIRE(reference.submit_midi_input(input(referenceStart, kBlock, 2,
        MidiInputKind::watermark)));

    std::vector<float> bentSamples;
    std::vector<float> referenceSamples;
    bentSamples.reserve(32U * kBlock);
    referenceSamples.reserve(32U * kBlock);
    for (int block = 0; block < 32; ++block) {
        REQUIRE(processBlock(live, liveLeft, liveRight));
        REQUIRE(processBlock(reference, referenceLeft, referenceRight));
        bentSamples.insert(bentSamples.end(), liveLeft.begin(), liveLeft.end());
        referenceSamples.insert(referenceSamples.end(),
                                referenceLeft.begin(), referenceLeft.end());
    }
    const double bentFrequency = zeroCrossingFrequency(bentSamples);
    const double referenceFrequency = zeroCrossingFrequency(referenceSamples);
    CHECK(bentFrequency > referenceFrequency + 20.0);

    const std::uint64_t liveOffFrame = live.transport().monotonicFrame;
    const std::uint64_t referenceOffFrame = reference.transport().monotonicFrame;
    REQUIRE(live.submit_midi_input(input(liveOffFrame, 0, 4,
        MidiInputKind::noteOff, 2, 60, 0)));
    REQUIRE(live.submit_midi_input(input(liveOffFrame, kBlock, 5,
        MidiInputKind::watermark)));
    REQUIRE(reference.submit_midi_input(input(referenceOffFrame, 0, 3,
        MidiInputKind::noteOff, 2, 60, 0)));
    REQUIRE(reference.submit_midi_input(input(referenceOffFrame, kBlock, 4,
        MidiInputKind::watermark)));
    REQUIRE(processBlock(live, liveLeft, liveRight));
    REQUIRE(processBlock(reference, referenceLeft, referenceRight));
    REQUIRE(processBlock(live, liveLeft, liveRight));
    REQUIRE(processBlock(reference, referenceLeft, referenceRight));

    const std::uint64_t liveChannel3Frame = live.transport().monotonicFrame;
    const std::uint64_t referenceChannel3Frame = reference.transport().monotonicFrame;
    REQUIRE(live.submit_midi_input(input(liveChannel3Frame, 0, 6,
        MidiInputKind::noteOn, 3, 60, 96)));
    REQUIRE(live.submit_midi_input(input(liveChannel3Frame, kBlock, 7,
        MidiInputKind::watermark)));
    REQUIRE(reference.submit_midi_input(input(referenceChannel3Frame, 0, 5,
        MidiInputKind::noteOn, 3, 60, 96)));
    REQUIRE(reference.submit_midi_input(input(referenceChannel3Frame, kBlock, 6,
        MidiInputKind::watermark)));

    std::vector<float> unbentChannelSamples;
    referenceSamples.clear();
    unbentChannelSamples.reserve(32U * kBlock);
    referenceSamples.reserve(32U * kBlock);
    for (int block = 0; block < 32; ++block) {
        REQUIRE(processBlock(live, liveLeft, liveRight));
        REQUIRE(processBlock(reference, referenceLeft, referenceRight));
        unbentChannelSamples.insert(unbentChannelSamples.end(),
                                    liveLeft.begin(), liveLeft.end());
        referenceSamples.insert(referenceSamples.end(),
                                referenceLeft.begin(), referenceLeft.end());
    }
    const double unbentFrequency = zeroCrossingFrequency(unbentChannelSamples);
    const double expectedFrequency = zeroCrossingFrequency(referenceSamples);
    CHECK(unbentFrequency > 200.0);
    CHECK(std::abs(unbentFrequency - expectedFrequency) < 12.0);

    const std::uint64_t liveChannel3OffFrame = live.transport().monotonicFrame;
    const std::uint64_t referenceChannel3OffFrame =
        reference.transport().monotonicFrame;
    REQUIRE(live.submit_midi_input(input(liveChannel3OffFrame, 0, 8,
        MidiInputKind::noteOff, 3, 60, 0)));
    REQUIRE(live.submit_midi_input(input(liveChannel3OffFrame, kBlock, 9,
        MidiInputKind::watermark)));
    REQUIRE(reference.submit_midi_input(input(referenceChannel3OffFrame, 0, 7,
        MidiInputKind::noteOff, 3, 60, 0)));
    REQUIRE(reference.submit_midi_input(input(referenceChannel3OffFrame, kBlock, 8,
        MidiInputKind::watermark)));
    REQUIRE(processBlock(live, liveLeft, liveRight));
    REQUIRE(processBlock(reference, referenceLeft, referenceRight));
}
