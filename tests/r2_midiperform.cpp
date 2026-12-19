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
    event.sourceSlot = static_cast<std::uint8_t>(captured.sourceSlot);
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
struct MidiLossResult {
    bool complete{};
    std::uint64_t droppedEvents{};
    std::uint64_t overflowCount{};
    std::uint64_t overflowEventCount{};
    bool overflowExact{true};
    bool upstreamCaptureLossAccepted{};
    bool rejectedWatermark{};
};

[[nodiscard]] MidiLossResult runMidiLossScenario(bool callbackOrigin,
                                                  bool fillCriticalQueue,
                                                  std::uint64_t takeId) {
    Project project = makeProject();
    Device* synth = findDevice(project, "r2.midiperform.synth");
    if (synth == nullptr) return {};
    synth->parameters["waveform"] = 0.0;
    LiveRuntime live;
    LiveCommittedSnapshot committed = snapshot(
        std::move(project), callbackOrigin ? "r2-callback-loss" : "r2-direct-loss");
    committed.compileOptions.engine.performanceEventCapacity = 4096;
    if (!live.publish_committed_snapshot(std::move(committed)) ||
        !waitForActive(live, callbackOrigin ? "r2-callback-loss" : "r2-direct-loss") ||
        !live.set_active_input_track("r2.midiperform.voice") || !live.play())
        return {};
    std::array<float, kBlock> left{};
    std::array<float, kBlock> right{};
    if (!processBlock(live, left, right) || !live.begin_take(takeId) ||
        !processBlock(live, left, right)) return {};

    MidiLossResult result;
    const std::uint64_t eventFrame = live.transport().monotonicFrame;
    const auto submit = [&](const MidiInputEvent& event) {
        return callbackOrigin
            ? LiveRuntime::midi_input_callback(&live, event)
            : live.submit_midi_input(event);
    };
    std::uint64_t nextSourceSequence = 1;
    std::uint64_t rejectedInputSequence = 0;
    bool rejectedInput = false;
    for (std::size_t index = 0; index < 4096; ++index) {
        const std::uint64_t sequence = nextSourceSequence++;
        const MidiInputEvent event = input(eventFrame, 0, sequence,
            MidiInputKind::controlChange, 2, 1,
            static_cast<std::uint8_t>(index % 128U));
        if (!submit(event)) {
            rejectedInput = true;
            rejectedInputSequence = sequence;
            break;
        }
    }
    if (!rejectedInput) return {};

    if (callbackOrigin && fillCriticalQueue) {
        std::size_t acceptedWatermarks = 0;
        for (; acceptedWatermarks < 1024; ++acceptedWatermarks) {
            const MidiInputEvent watermark = input(eventFrame, kBlock, nextSourceSequence++,
                MidiInputKind::watermark);
            if (!submit(watermark)) {
                result.rejectedWatermark = true;
                break;
            }
        }
        if (!result.rejectedWatermark) return {};
    }

    if (callbackOrigin) {
        MidiInputEvent loss = input(eventFrame, 0, nextSourceSequence++,
            MidiInputKind::captureLoss);
        loss.droppedEventCount = 1;
        loss.droppedEventCountExact = false;
        loss.lossStartFrame = eventFrame;
        loss.lossEndFrame = eventFrame + kBlock;
        loss.lossFirstSequence = rejectedInputSequence;
        loss.lossLastSequence = rejectedInputSequence;
        loss.lossReason = MidiCaptureLossReason::downstreamRejected;
        result.upstreamCaptureLossAccepted = submit(loss);
        if (!fillCriticalQueue && !result.upstreamCaptureLossAccepted) return {};
        if (fillCriticalQueue) {
            const MidiInputEvent lostWatermark = input(eventFrame, kBlock,
                nextSourceSequence++, MidiInputKind::watermark);
            result.rejectedWatermark = !submit(lostWatermark);
            if (!result.rejectedWatermark) return {};
        }
    }

    if (!callbackOrigin || !fillCriticalQueue) {
        const MidiInputEvent watermark = input(eventFrame, kBlock, nextSourceSequence++,
            MidiInputKind::watermark);
        if (!submit(watermark)) return {};
    }
    if (!processBlock(live, left, right) || !live.end_take(takeId) ||
        !processBlock(live, left, right)) return {};

    LiveTakeCaptureEvent captured;
    while (live.poll_take_capture(captured)) {
        if (captured.captureKind != LiveTakeCaptureKind::overflow) continue;
        ++result.overflowCount;
        result.overflowEventCount = captured.droppedEvents;
        result.overflowExact = captured.droppedEventsExact;
    }
    result.droppedEvents = live.stats().midiInputDroppedEvents;
    result.complete = true;
    return result;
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

    const std::uint64_t referenceEventFrame = reference.transport().monotonicFrame;
    REQUIRE(reference.submit_midi_input(input(referenceEventFrame, 16, 1,
        MidiInputKind::noteOn, 2, 60, 96)));
    REQUIRE(reference.submit_midi_input(input(referenceEventFrame, 96, 2,
        MidiInputKind::noteOff, 2, 60, 0)));
    REQUIRE(reference.submit_midi_input(input(referenceEventFrame, kBlock, 3,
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

TEST_CASE("same-frame live MIDI pairs preserve sequence and arrival order without ghost voices") {
    Project project = makeProject();
    LiveRuntime live;
    REQUIRE(live.publish_committed_snapshot(snapshot(project, "r2-same-frame-order")));
    REQUIRE(waitForActive(live, "r2-same-frame-order"));
    REQUIRE(live.set_active_input_track("r2.midiperform.voice"));
    REQUIRE(live.play());

    std::array<float, kBlock> left{}, right{};
    REQUIRE(processBlock(live, left, right));

    // Same-key overlapping note-ons are paired FIFO by the live source, then
    // Engine must dispatch each same-frame token in that source sequence.
    const std::uint64_t sequenceFrame = live.transport().monotonicFrame;
    REQUIRE(live.submit_midi_input(input(sequenceFrame, 0, 1,
        MidiInputKind::noteOn, 2, 60, 96)));
    REQUIRE(live.submit_midi_input(input(sequenceFrame, 0, 2,
        MidiInputKind::noteOn, 2, 60, 96)));
    REQUIRE(live.submit_midi_input(input(sequenceFrame, 0, 3,
        MidiInputKind::noteOff, 2, 60, 0)));
    REQUIRE(live.submit_midi_input(input(sequenceFrame, 0, 4,
        MidiInputKind::noteOff, 2, 60, 0)));
    REQUIRE(live.submit_midi_input(input(sequenceFrame, kBlock, 5,
        MidiInputKind::watermark)));
    REQUIRE(processBlock(live, left, right));
    CHECK(live.stats().midiActiveNotes == 0);
    REQUIRE(processBlock(live, left, right));
    CHECK(energy(left, right) < 1.0e-12);

    // A source can deliver a same-frame batch in queue order different from its
    // explicit sequence; the pending merge must not restore the wrong note order.
    const std::uint64_t reversedFrame = live.transport().monotonicFrame;
    REQUIRE(live.submit_midi_input(input(reversedFrame, 0, 7,
        MidiInputKind::noteOff, 2, 60, 0)));
    REQUIRE(live.submit_midi_input(input(reversedFrame, 0, 6,
        MidiInputKind::noteOn, 2, 60, 96)));
    REQUIRE(live.submit_midi_input(input(reversedFrame, kBlock, 8,
        MidiInputKind::watermark)));
    REQUIRE(processBlock(live, left, right));
    CHECK(live.stats().midiActiveNotes == 0);
    REQUIRE(processBlock(live, left, right));
    CHECK(energy(left, right) < 1.0e-12);

    // With no source sequence, equal-offset arrival order remains the tie-break.
    const std::uint64_t unsequencedFrame = live.transport().monotonicFrame;
    REQUIRE(live.submit_midi_input(input(unsequencedFrame, 0, 0,
        MidiInputKind::noteOn, 2, 60, 96)));
    REQUIRE(live.submit_midi_input(input(unsequencedFrame, 0, 0,
        MidiInputKind::noteOff, 2, 60, 0)));
    REQUIRE(live.submit_midi_input(input(unsequencedFrame, kBlock, 0,
        MidiInputKind::watermark)));
    REQUIRE(processBlock(live, left, right));
    CHECK(live.stats().midiActiveNotes == 0);
    REQUIRE(processBlock(live, left, right));
    CHECK(energy(left, right) < 1.0e-12);

    // Source-local sequence ordering must not replace arrival precedence
    // between independent sources or let the source-slot sort reorder controls.
    const std::uint64_t competingFrame = live.transport().monotonicFrame;
    REQUIRE(live.submit_midi_input(input(competingFrame, 0, 1,
        MidiInputKind::controlChange, 2, 7, 0, 1)));
    REQUIRE(live.submit_midi_input(input(competingFrame, 0, 9,
        MidiInputKind::controlChange, 2, 7, 127, 0)));
    REQUIRE(live.submit_midi_input(input(competingFrame, 0, 2,
        MidiInputKind::noteOn, 2, 60, 96, 1)));
    REQUIRE(live.submit_midi_input(input(competingFrame, kBlock, 3,
        MidiInputKind::watermark, 0, 0, 0, 1)));
    REQUIRE(live.submit_midi_input(input(competingFrame, kBlock, 10,
        MidiInputKind::watermark, 0, 0, 0, 0)));
    REQUIRE(processBlock(live, left, right));
    CHECK(live.stats().midiActiveNotes == 1);
    CHECK(std::all_of(left.begin(), left.end(),
        [](float sample) { return std::isfinite(sample); }));
    CHECK(std::all_of(right.begin(), right.end(),
        [](float sample) { return std::isfinite(sample); }));
    CHECK(energy(left, right) > 1.0e-8);

    const std::uint64_t releaseFrame = live.transport().monotonicFrame;
    REQUIRE(live.submit_midi_input(input(releaseFrame, 0, 4,
        MidiInputKind::noteOff, 2, 60, 0, 1)));
    REQUIRE(live.submit_midi_input(input(releaseFrame, kBlock, 5,
        MidiInputKind::watermark, 0, 0, 0, 1)));
    REQUIRE(live.submit_midi_input(input(releaseFrame, kBlock, 11,
        MidiInputKind::watermark, 0, 0, 0, 0)));
    REQUIRE(processBlock(live, left, right));
    CHECK(live.stats().midiActiveNotes == 0);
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
TEST_CASE("reroute and stop clear cached MIDI controller state") {
    Project project = makeProject();
    addUnrelatedTrack(project, "-route");
    Device* synth = findDevice(project, "r2.midiperform.synth");
    Device* extraSynth = findDevice(project, "r2.midiperform.extra.synth");
    REQUIRE(synth != nullptr);
    REQUIRE(extraSynth != nullptr);
    synth->parameters["waveform"] = 0.0;
    synth->parameters["release_ms"] = 0.0;
    extraSynth->parameters["waveform"] = 0.0;
    extraSynth->parameters["release_ms"] = 0.0;
    LiveRuntime live;
    LiveRuntime reference;
    REQUIRE(live.publish_committed_snapshot(snapshot(project, "r2-route-stop-live")));
    REQUIRE(reference.publish_committed_snapshot(snapshot(project, "r2-route-stop-reference")));
    REQUIRE(waitForActive(live, "r2-route-stop-live"));
    REQUIRE(waitForActive(reference, "r2-route-stop-reference"));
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

    std::uint64_t liveFrame = live.transport().monotonicFrame;
    std::uint64_t referenceFrame = reference.transport().monotonicFrame;
    REQUIRE(live.submit_midi_input(input(liveFrame, 0, 1,
        MidiInputKind::controlChange, 2, 7, 0)));
    REQUIRE(live.submit_midi_input(input(liveFrame, kBlock, 2,
        MidiInputKind::watermark)));
    REQUIRE(reference.submit_midi_input(input(referenceFrame, kBlock, 1,
        MidiInputKind::watermark)));
    REQUIRE(processBlock(live, liveLeft, liveRight));
    REQUIRE(processBlock(reference, referenceLeft, referenceRight));

    REQUIRE(live.set_active_input_track("r2.midiperform.extra.track"));
    REQUIRE(processBlock(live, liveLeft, liveRight));
    REQUIRE(processBlock(reference, referenceLeft, referenceRight));
    REQUIRE(live.set_active_input_track("r2.midiperform.voice"));
    REQUIRE(processBlock(live, liveLeft, liveRight));
    REQUIRE(processBlock(reference, referenceLeft, referenceRight));

    liveFrame = live.transport().monotonicFrame;
    referenceFrame = reference.transport().monotonicFrame;
    REQUIRE(live.submit_midi_input(input(liveFrame, 0, 3,
        MidiInputKind::noteOn, 2, 60, 100)));
    REQUIRE(live.submit_midi_input(input(liveFrame, kBlock, 4,
        MidiInputKind::watermark)));
    REQUIRE(reference.submit_midi_input(input(referenceFrame, 0, 2,
        MidiInputKind::noteOn, 2, 60, 100)));
    REQUIRE(reference.submit_midi_input(input(referenceFrame, kBlock, 3,
        MidiInputKind::watermark)));
    REQUIRE(processBlock(live, liveLeft, liveRight));
    REQUIRE(processBlock(reference, referenceLeft, referenceRight));
    CHECK(energy(liveLeft, liveRight) > energy(referenceLeft, referenceRight) * 0.65);
    CHECK(energy(liveLeft, liveRight) < energy(referenceLeft, referenceRight) * 1.4);

    liveFrame = live.transport().monotonicFrame;
    referenceFrame = reference.transport().monotonicFrame;
    REQUIRE(live.submit_midi_input(input(liveFrame, 0, 5,
        MidiInputKind::noteOff, 2, 60, 0)));
    REQUIRE(live.submit_midi_input(input(liveFrame, kBlock, 6,
        MidiInputKind::watermark)));
    REQUIRE(reference.submit_midi_input(input(referenceFrame, 0, 4,
        MidiInputKind::noteOff, 2, 60, 0)));
    REQUIRE(reference.submit_midi_input(input(referenceFrame, kBlock, 5,
        MidiInputKind::watermark)));
    REQUIRE(processBlock(live, liveLeft, liveRight));
    REQUIRE(processBlock(reference, referenceLeft, referenceRight));

    liveFrame = live.transport().monotonicFrame;
    referenceFrame = reference.transport().monotonicFrame;
    REQUIRE(live.submit_midi_input(input(liveFrame, 0, 7,
        MidiInputKind::controlChange, 2, 7, 0)));
    REQUIRE(live.submit_midi_input(input(liveFrame, kBlock, 8,
        MidiInputKind::watermark)));
    REQUIRE(reference.submit_midi_input(input(referenceFrame, kBlock, 6,
        MidiInputKind::watermark)));
    REQUIRE(processBlock(live, liveLeft, liveRight));
    REQUIRE(processBlock(reference, referenceLeft, referenceRight));
    REQUIRE(live.stop(false));
    REQUIRE(reference.stop(false));
    REQUIRE(processBlock(live, liveLeft, liveRight));
    REQUIRE(processBlock(reference, referenceLeft, referenceRight));
    CHECK(live.transport().state == LiveTransportSnapshot::State::stopped);
    REQUIRE(waitForActive(live, "r2-route-stop-live"));
    REQUIRE(waitForActive(reference, "r2-route-stop-reference"));

    REQUIRE(live.play());
    REQUIRE(reference.play());
    REQUIRE(waitForActive(live, "r2-route-stop-live"));
    REQUIRE(waitForActive(reference, "r2-route-stop-reference"));
    CHECK(live.transport().state == LiveTransportSnapshot::State::playing);
    CHECK(reference.transport().state == LiveTransportSnapshot::State::playing);
    REQUIRE(processBlock(live, liveLeft, liveRight));
    REQUIRE(processBlock(reference, referenceLeft, referenceRight));
    liveFrame = live.transport().monotonicFrame;
    referenceFrame = reference.transport().monotonicFrame;
    REQUIRE(live.submit_midi_input(input(liveFrame, 0, 1,
        MidiInputKind::noteOn, 2, 60, 100, 1)));
    REQUIRE(reference.submit_midi_input(input(referenceFrame, 0, 1,
        MidiInputKind::noteOn, 2, 60, 100, 1)));
    REQUIRE(processBlock(live, liveLeft, liveRight));
    REQUIRE(processBlock(reference, referenceLeft, referenceRight));
    CHECK(live.stats().midiActiveNotes == 1);
    CHECK(energy(liveLeft, liveRight) > energy(referenceLeft, referenceRight) * 0.65);

    liveFrame = live.transport().monotonicFrame;
    referenceFrame = reference.transport().monotonicFrame;
    REQUIRE(live.submit_midi_input(input(liveFrame, 0, 2,
        MidiInputKind::noteOff, 2, 60, 0, 1)));
    REQUIRE(reference.submit_midi_input(input(referenceFrame, 0, 2,
        MidiInputKind::noteOff, 2, 60, 0, 1)));
    REQUIRE(processBlock(live, liveLeft, liveRight));
    REQUIRE(processBlock(reference, referenceLeft, referenceRight));
}

TEST_CASE("monitor replays cached CC state after repeated pause engine resets") {
    Project project = makeProject();
    Device* synth = findDevice(project, "r2.midiperform.synth");
    REQUIRE(synth != nullptr);
    synth->parameters["waveform"] = 0.0;
    synth->parameters["release_ms"] = 0.0;
    LiveRuntime live;
    REQUIRE(live.publish_committed_snapshot(snapshot(project, "r2-monitor-controls")));
    REQUIRE(waitForActive(live, "r2-monitor-controls"));
    REQUIRE(live.set_active_input_track("r2.midiperform.voice"));
    REQUIRE(live.play());
    std::array<float, kBlock> left{};
    std::array<float, kBlock> right{};
    REQUIRE(processBlock(live, left, right));

    const std::uint64_t controlFrame = live.transport().monotonicFrame;
    REQUIRE(live.submit_midi_input(input(controlFrame, 0, 1,
        MidiInputKind::controlChange, 2, 7, 0)));
    REQUIRE(live.submit_midi_input(input(controlFrame, kBlock, 2,
        MidiInputKind::watermark)));
    REQUIRE(processBlock(live, left, right));
    REQUIRE(live.pause());
    REQUIRE(processBlock(live, left, right));
    CHECK(live.transport().state == LiveTransportSnapshot::State::paused);

    const std::uint64_t firstNoteFrame = live.transport().monotonicFrame;
    REQUIRE(live.submit_midi_input(input(firstNoteFrame, 0, 3,
        MidiInputKind::noteOn, 2, 60, 100)));
    REQUIRE(live.submit_midi_input(input(firstNoteFrame, kBlock, 4,
        MidiInputKind::watermark)));
    REQUIRE(processBlock(live, left, right));
    const double firstMonitorEnergy = energy(left, right);
    REQUIRE(live.stats().midiActiveNotes == 1);
    const std::uint64_t firstOffFrame = live.transport().monotonicFrame;
    REQUIRE(live.submit_midi_input(input(firstOffFrame, 0, 5,
        MidiInputKind::noteOff, 2, 60, 0)));
    REQUIRE(live.submit_midi_input(input(firstOffFrame, kBlock, 6,
        MidiInputKind::watermark)));
    REQUIRE(processBlock(live, left, right));
    REQUIRE(live.stats().midiActiveNotes == 0);

    REQUIRE(live.play());
    REQUIRE(processBlock(live, left, right));
    CHECK(live.transport().state == LiveTransportSnapshot::State::playing);
    REQUIRE(live.pause());
    REQUIRE(processBlock(live, left, right));
    CHECK(live.transport().state == LiveTransportSnapshot::State::paused);
    const std::uint64_t secondNoteFrame = live.transport().monotonicFrame;
    REQUIRE(live.submit_midi_input(input(secondNoteFrame, 0, 7,
        MidiInputKind::noteOn, 2, 60, 100)));
    REQUIRE(live.submit_midi_input(input(secondNoteFrame, kBlock, 8,
        MidiInputKind::watermark)));
    REQUIRE(processBlock(live, left, right));
    const double secondMonitorEnergy = energy(left, right);
    CHECK(firstMonitorEnergy < 1.0e-10);
    CHECK(secondMonitorEnergy < 1.0e-10);
    const std::uint64_t secondOffFrame = live.transport().monotonicFrame;
    REQUIRE(live.submit_midi_input(input(secondOffFrame, 0, 9,
        MidiInputKind::noteOff, 2, 60, 0)));
    REQUIRE(live.submit_midi_input(input(secondOffFrame, kBlock, 10,
        MidiInputKind::watermark)));
    REQUIRE(processBlock(live, left, right));
    CHECK(live.stats().midiActiveNotes == 0);
}

TEST_CASE("pause-frame live replay is a prelude to same-frame CC120") {
    Project project = makeProject();
    Device* synth = findDevice(project, "r2.midiperform.synth");
    REQUIRE(synth != nullptr);
    synth->parameters["waveform"] = 0.0;
    synth->parameters["release_ms"] = 0.0;
    LiveRuntime live;
    REQUIRE(live.publish_committed_snapshot(snapshot(project, "r2-pause-cc120")));
    REQUIRE(waitForActive(live, "r2-pause-cc120"));
    REQUIRE(live.set_active_input_track("r2.midiperform.voice"));
    REQUIRE(live.play());
    std::array<float, kBlock> left{}, right{};
    REQUIRE(processBlock(live, left, right));

    const std::uint64_t noteFrame = live.transport().monotonicFrame;
    REQUIRE(live.submit_midi_input(input(noteFrame, 0, 1,
        MidiInputKind::noteOn, 2, 60, 100)));
    REQUIRE(live.submit_midi_input(input(noteFrame, kBlock, 2,
        MidiInputKind::watermark)));
    REQUIRE(processBlock(live, left, right));
    REQUIRE(live.stats().midiActiveNotes == 1);

    REQUIRE(live.pause());
    const std::uint64_t pauseFrame = live.transport().monotonicFrame;
    REQUIRE(live.submit_midi_input(input(pauseFrame, 0, 3,
        MidiInputKind::controlChange, 2, 120, 0)));
    REQUIRE(live.submit_midi_input(input(pauseFrame, kBlock, 4,
        MidiInputKind::watermark)));
    REQUIRE(processBlock(live, left, right));
    CHECK(live.transport().state == LiveTransportSnapshot::State::paused);
    CHECK(live.stats().midiActiveNotes == 0);
    const std::uint64_t releaseFrame = live.transport().monotonicFrame;
    REQUIRE(live.submit_midi_input(input(releaseFrame, 0, 5,
        MidiInputKind::noteOff, 2, 60, 0)));
    REQUIRE(live.submit_midi_input(input(releaseFrame, kBlock, 6,
        MidiInputKind::watermark)));
    REQUIRE(processBlock(live, left, right));
    CHECK(live.stats().midiActiveNotes == 0);
    REQUIRE(processBlock(live, left, right));
    CHECK(energy(left, right) < 1.0e-12);
}

TEST_CASE("resume replay is a prelude to same-frame CC120") {
    Project project = makeProject();
    Device* synth = findDevice(project, "r2.midiperform.synth");
    REQUIRE(synth != nullptr);
    synth->parameters["waveform"] = 0.0;
    synth->parameters["release_ms"] = 0.0;
    LiveRuntime live;
    REQUIRE(live.publish_committed_snapshot(snapshot(project, "r2-resume-cc120")));
    REQUIRE(waitForActive(live, "r2-resume-cc120"));
    REQUIRE(live.set_active_input_track("r2.midiperform.voice"));
    REQUIRE(live.play());
    std::array<float, kBlock> left{}, right{};
    REQUIRE(processBlock(live, left, right));

    const std::uint64_t noteFrame = live.transport().monotonicFrame;
    REQUIRE(live.submit_midi_input(input(noteFrame, 0, 1,
        MidiInputKind::noteOn, 2, 60, 100)));
    REQUIRE(live.submit_midi_input(input(noteFrame, kBlock, 2,
        MidiInputKind::watermark)));
    REQUIRE(processBlock(live, left, right));
    REQUIRE(live.stats().midiActiveNotes == 1);

    REQUIRE(live.pause());
    REQUIRE(processBlock(live, left, right));
    REQUIRE(live.transport().state == LiveTransportSnapshot::State::paused);
    REQUIRE(live.stats().midiActiveNotes == 1);
    REQUIRE(live.play());
    const std::uint64_t resumeFrame = live.transport().monotonicFrame;
    REQUIRE(live.submit_midi_input(input(resumeFrame, 0, 3,
        MidiInputKind::controlChange, 2, 120, 0)));
    REQUIRE(live.submit_midi_input(input(resumeFrame, kBlock, 4,
        MidiInputKind::watermark)));
    REQUIRE(processBlock(live, left, right));
    CHECK(live.transport().state == LiveTransportSnapshot::State::playing);
    CHECK(live.stats().midiActiveNotes == 0);
    const std::uint64_t releaseFrame = live.transport().monotonicFrame;
    REQUIRE(live.submit_midi_input(input(releaseFrame, 0, 5,
        MidiInputKind::noteOff, 2, 60, 0)));
    REQUIRE(live.submit_midi_input(input(releaseFrame, kBlock, 6,
        MidiInputKind::watermark)));
    REQUIRE(processBlock(live, left, right));
    CHECK(live.stats().midiActiveNotes == 0);
    REQUIRE(processBlock(live, left, right));
    CHECK(energy(left, right) < 1.0e-12);
}

TEST_CASE("disconnecting successive sources never resurrects an offline CC value") {
    Project project = makeProject();
    Device* synth = findDevice(project, "r2.midiperform.synth");
    REQUIRE(synth != nullptr);
    synth->parameters["waveform"] = 0.0;
    synth->parameters["release_ms"] = 0.0;
    LiveRuntime live;
    LiveRuntime reference;
    REQUIRE(live.publish_committed_snapshot(snapshot(project, "r2-owner-live")));
    REQUIRE(reference.publish_committed_snapshot(snapshot(project, "r2-owner-reference")));
    REQUIRE(waitForActive(live, "r2-owner-live"));
    REQUIRE(waitForActive(reference, "r2-owner-reference"));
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

    std::uint64_t frame = live.transport().monotonicFrame;
    REQUIRE(live.submit_midi_input(input(frame, 0, 1,
        MidiInputKind::controlChange, 2, 7, 0, 0)));
    REQUIRE(live.submit_midi_input(input(frame, kBlock, 2,
        MidiInputKind::watermark, 0, 0, 0, 0)));
    REQUIRE(processBlock(live, liveLeft, liveRight));
    REQUIRE(processBlock(reference, referenceLeft, referenceRight));
    REQUIRE(live.disconnect_midi_source(0));
    REQUIRE(processBlock(live, liveLeft, liveRight));
    REQUIRE(processBlock(reference, referenceLeft, referenceRight));

    frame = live.transport().monotonicFrame;
    REQUIRE(live.submit_midi_input(input(frame, 0, 1,
        MidiInputKind::controlChange, 2, 7, 100, 1)));
    REQUIRE(live.submit_midi_input(input(frame, kBlock, 2,
        MidiInputKind::watermark, 0, 0, 0, 1)));
    REQUIRE(processBlock(live, liveLeft, liveRight));
    REQUIRE(processBlock(reference, referenceLeft, referenceRight));
    REQUIRE(live.disconnect_midi_source(1));
    REQUIRE(processBlock(live, liveLeft, liveRight));
    REQUIRE(processBlock(reference, referenceLeft, referenceRight));

    frame = live.transport().monotonicFrame;
    const std::uint64_t referenceFrame = reference.transport().monotonicFrame;
    REQUIRE(live.submit_midi_input(input(frame, 0, 1,
        MidiInputKind::noteOn, 2, 60, 100, 2)));
    REQUIRE(live.submit_midi_input(input(frame, kBlock, 2,
        MidiInputKind::watermark, 0, 0, 0, 2)));
    REQUIRE(reference.submit_midi_input(input(referenceFrame, 0, 1,
        MidiInputKind::noteOn, 2, 60, 100)));
    REQUIRE(reference.submit_midi_input(input(referenceFrame, kBlock, 2,
        MidiInputKind::watermark)));
    REQUIRE(processBlock(live, liveLeft, liveRight));
    REQUIRE(processBlock(reference, referenceLeft, referenceRight));
    const double liveEnergy = energy(liveLeft, liveRight);
    const double referenceEnergy = energy(referenceLeft, referenceRight);
    CHECK(liveEnergy > referenceEnergy * 0.65);
    CHECK(liveEnergy < referenceEnergy * 1.4);

    frame = live.transport().monotonicFrame;
    const std::uint64_t referenceOffFrame = reference.transport().monotonicFrame;
    REQUIRE(live.submit_midi_input(input(frame, 0, 3,
        MidiInputKind::noteOff, 2, 60, 0, 2)));
    REQUIRE(live.submit_midi_input(input(frame, kBlock, 4,
        MidiInputKind::watermark, 0, 0, 0, 2)));
    REQUIRE(reference.submit_midi_input(input(referenceOffFrame, 0, 3,
        MidiInputKind::noteOff, 2, 60, 0)));
    REQUIRE(reference.submit_midi_input(input(referenceOffFrame, kBlock, 4,
        MidiInputKind::watermark)));
    REQUIRE(processBlock(live, liveLeft, liveRight));
    REQUIRE(processBlock(reference, referenceLeft, referenceRight));
}

TEST_CASE("pending controller reset ignores an offline source fallback") {
    Project project = makeProject();
    Device* synth = findDevice(project, "r2.midiperform.synth");
    REQUIRE(synth != nullptr);
    synth->parameters["waveform"] = 0.0;
    synth->parameters["release_ms"] = 0.0;
    LiveCommittedSnapshot committed = snapshot(std::move(project), "r2-owner-pending");
    committed.compileOptions.engine.performanceEventCapacity = 512;
    LiveRuntime live;
    REQUIRE(live.publish_committed_snapshot(std::move(committed)));
    REQUIRE(waitForActive(live, "r2-owner-pending"));
    REQUIRE(live.set_active_input_track("r2.midiperform.voice"));
    REQUIRE(live.play());
    std::array<float, kBlock> left{};
    std::array<float, kBlock> right{};
    REQUIRE(processBlock(live, left, right));

    const std::uint64_t frame = live.transport().monotonicFrame;
    std::uint64_t sourceASequence = 1;
    for (std::uint8_t channel = 0; channel < 16; ++channel)
        REQUIRE(live.submit_midi_input(input(frame, 0, sourceASequence++,
            MidiInputKind::controlChange, channel, 2, 64, 0)));

    std::uint64_t sourceBSequence = 1;
    for (std::uint8_t channel = 0; channel < 16; ++channel) {
        std::size_t controls = 0;
        std::uint8_t firstController = 0;
        for (std::uint8_t controller = 0; controller < 128 && controls < 30;
             ++controller) {
            if (controller == 2 || controller == 64 || controller == 120 ||
                controller == 121 || controller == 123) continue;
            if (controls == 0) firstController = controller;
            const std::uint8_t value = channel == 2 && controller == 7 ? 0 : 64;
            REQUIRE(live.submit_midi_input(input(frame, 0, sourceBSequence++,
                MidiInputKind::controlChange, channel, controller, value, 1)));
            ++controls;
        }
        REQUIRE(controls == 30);
        if (channel < 15) {
            REQUIRE(live.submit_midi_input(input(frame, 0, sourceBSequence++,
                MidiInputKind::controlChange, channel, firstController, 64, 1)));
        }
    }

    MidiInputEvent sourceATerminated = input(frame, 0, sourceASequence,
        MidiInputKind::sourceTerminated, 0, 0, 0, 0);
    sourceATerminated.terminationReason = MidiSourceTerminationReason::disconnected;
    REQUIRE(live.submit_midi_input(sourceATerminated));
    REQUIRE(processBlock(live, left, right));
    CHECK(live.stats().midiInputDroppedEvents >= 496);
    REQUIRE(live.disconnect_midi_source(1));

    const std::uint64_t noteFrame = live.transport().monotonicFrame;
    REQUIRE(live.submit_midi_input(input(noteFrame, 0, 1,
        MidiInputKind::noteOn, 2, 60, 100, 2)));
    REQUIRE(processBlock(live, left, right));
    CHECK(live.stats().midiActiveNotes == 1);
    CHECK(energy(left, right) > 1.0e-8);

    const std::uint64_t offFrame = live.transport().monotonicFrame;
    REQUIRE(live.submit_midi_input(input(offFrame, 0, 2,
        MidiInputKind::noteOff, 2, 60, 0, 2)));
    REQUIRE(processBlock(live, left, right));
    CHECK(live.stats().midiActiveNotes == 0);
}

TEST_CASE("same-frame source termination reset preserves the later source CC in rendered audio") {
    Project project = makeProject();
    Device* synth = findDevice(project, "r2.midiperform.synth");
    REQUIRE(synth != nullptr);
    synth->parameters["waveform"] = 0.0;
    LiveRuntime live;
    LiveRuntime reference;
    REQUIRE(live.publish_committed_snapshot(snapshot(project, "r2-terminal-order-live")));
    REQUIRE(reference.publish_committed_snapshot(snapshot(project, "r2-terminal-order-reference")));
    REQUIRE(waitForActive(live, "r2-terminal-order-live"));
    REQUIRE(waitForActive(reference, "r2-terminal-order-reference"));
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

    const std::uint64_t liveFrame = live.transport().monotonicFrame;
    REQUIRE(live.submit_midi_input(input(liveFrame, 0, 1,
        MidiInputKind::controlChange, 2, 7, 100, 0)));
    MidiInputEvent terminated = input(liveFrame, 0, 2,
        MidiInputKind::sourceTerminated, 0, 0, 0, 0);
    terminated.terminationReason = MidiSourceTerminationReason::disconnected;
    REQUIRE(live.submit_midi_input(terminated));
    REQUIRE(live.submit_midi_input(input(liveFrame, 0, 1,
        MidiInputKind::controlChange, 2, 7, 0, 1)));
    REQUIRE(live.submit_midi_input(input(liveFrame, 16, 2,
        MidiInputKind::noteOn, 2, 60, 100, 1)));
    REQUIRE(live.submit_midi_input(input(liveFrame, kBlock, 3,
        MidiInputKind::watermark, 0, 0, 0, 1)));

    const std::uint64_t referenceFrame = reference.transport().monotonicFrame;
    REQUIRE(reference.submit_midi_input(input(referenceFrame, 0, 1,
        MidiInputKind::controlChange, 2, 7, 0)));
    REQUIRE(reference.submit_midi_input(input(referenceFrame, 16, 2,
        MidiInputKind::noteOn, 2, 60, 100)));
    REQUIRE(reference.submit_midi_input(input(referenceFrame, kBlock, 3,
        MidiInputKind::watermark)));
    REQUIRE(processBlock(live, liveLeft, liveRight));
    REQUIRE(processBlock(reference, referenceLeft, referenceRight));
    CHECK(live.stats().midiActiveNotes == 1);
    CHECK(reference.stats().midiActiveNotes == 1);
    CHECK(energy(liveLeft, liveRight) < 1.0e-10);
    CHECK(energy(referenceLeft, referenceRight) < 1.0e-10);

    const std::uint64_t liveOffFrame = live.transport().monotonicFrame;
    const std::uint64_t referenceOffFrame = reference.transport().monotonicFrame;
    REQUIRE(live.submit_midi_input(input(liveOffFrame, 0, 4,
        MidiInputKind::noteOff, 2, 60, 0, 1)));
    REQUIRE(live.submit_midi_input(input(liveOffFrame, kBlock, 5,
        MidiInputKind::watermark, 0, 0, 0, 1)));
    REQUIRE(reference.submit_midi_input(input(referenceOffFrame, 0, 4,
        MidiInputKind::noteOff, 2, 60, 0)));
    REQUIRE(reference.submit_midi_input(input(referenceOffFrame, kBlock, 5,
        MidiInputKind::watermark)));
    REQUIRE(processBlock(live, liveLeft, liveRight));
    REQUIRE(processBlock(reference, referenceLeft, referenceRight));
    CHECK(live.stats().midiActiveNotes == 0);
}

TEST_CASE("external CC121 releases sustained voices but preserves held keys and Take data") {
    Project project = makeProject();
    Device* synth = findDevice(project, "r2.midiperform.synth");
    REQUIRE(synth != nullptr);
    synth->parameters["waveform"] = 0.0;
    synth->parameters["release_ms"] = 0.0;
    LiveRuntime live;
    LiveRuntime reference;
    REQUIRE(live.publish_committed_snapshot(snapshot(project, "r2-cc121-live")));
    REQUIRE(reference.publish_committed_snapshot(snapshot(project, "r2-cc121-reference")));
    REQUIRE(waitForActive(live, "r2-cc121-live"));
    REQUIRE(waitForActive(reference, "r2-cc121-reference"));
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
    constexpr std::uint64_t takeId = 901;
    REQUIRE(live.begin_take(takeId));
    REQUIRE(processBlock(live, liveLeft, liveRight));
    REQUIRE(processBlock(reference, referenceLeft, referenceRight));

    const std::uint64_t liveFrame = live.transport().monotonicFrame;
    REQUIRE(live.submit_midi_input(input(liveFrame, 0, 1,
        MidiInputKind::noteOn, 2, 60, 100)));
    REQUIRE(live.submit_midi_input(input(liveFrame, 0, 2,
        MidiInputKind::sustain, 2, 64, 127)));
    REQUIRE(live.submit_midi_input(input(liveFrame, 32, 3,
        MidiInputKind::noteOff, 2, 60, 0)));
    REQUIRE(live.submit_midi_input(input(liveFrame, 64, 4,
        MidiInputKind::noteOn, 2, 64, 100)));
    REQUIRE(live.submit_midi_input(input(liveFrame, kBlock, 5,
        MidiInputKind::watermark)));
    const std::uint64_t referenceFrame = reference.transport().monotonicFrame;
    REQUIRE(reference.submit_midi_input(input(referenceFrame, 64, 1,
        MidiInputKind::noteOn, 2, 64, 100)));
    REQUIRE(reference.submit_midi_input(input(referenceFrame, kBlock, 2,
        MidiInputKind::watermark)));
    REQUIRE(processBlock(live, liveLeft, liveRight));
    REQUIRE(processBlock(reference, referenceLeft, referenceRight));
    REQUIRE(live.stats().midiActiveNotes == 1);

    const std::uint64_t resetFrame = live.transport().monotonicFrame;
    REQUIRE(live.submit_midi_input(input(resetFrame, 0, 6,
        MidiInputKind::controlChange, 2, 121, 0)));
    REQUIRE(live.submit_midi_input(input(resetFrame, kBlock, 7,
        MidiInputKind::watermark)));
    const std::uint64_t referenceWatermarkFrame = reference.transport().monotonicFrame;
    REQUIRE(reference.submit_midi_input(input(referenceWatermarkFrame, kBlock, 3,
        MidiInputKind::watermark)));
    REQUIRE(processBlock(live, liveLeft, liveRight));
    REQUIRE(processBlock(reference, referenceLeft, referenceRight));
    CHECK(live.stats().midiActiveNotes == 1);
    double liveEnergy = energy(liveLeft, liveRight);
    double referenceEnergy = energy(referenceLeft, referenceRight);
    for (int block = 1; block < 8; ++block) {
        REQUIRE(processBlock(live, liveLeft, liveRight));
        REQUIRE(processBlock(reference, referenceLeft, referenceRight));
        liveEnergy += energy(liveLeft, liveRight);
        referenceEnergy += energy(referenceLeft, referenceRight);
    }
    CHECK(liveEnergy > referenceEnergy * 0.65);
    CHECK(liveEnergy < referenceEnergy * 1.35);

    const std::uint64_t liveOffFrame = live.transport().monotonicFrame;
    const std::uint64_t referenceOffFrame = reference.transport().monotonicFrame;
    REQUIRE(live.submit_midi_input(input(liveOffFrame, 0, 8,
        MidiInputKind::noteOff, 2, 64, 0)));
    REQUIRE(live.submit_midi_input(input(liveOffFrame, kBlock, 9,
        MidiInputKind::watermark)));
    REQUIRE(reference.submit_midi_input(input(referenceOffFrame, 0, 4,
        MidiInputKind::noteOff, 2, 64, 0)));
    REQUIRE(reference.submit_midi_input(input(referenceOffFrame, kBlock, 5,
        MidiInputKind::watermark)));
    REQUIRE(processBlock(live, liveLeft, liveRight));
    REQUIRE(processBlock(reference, referenceLeft, referenceRight));
    CHECK(live.stats().midiActiveNotes == 0);

    REQUIRE(live.end_take(takeId));
    REQUIRE(processBlock(live, liveLeft, liveRight));
    LiveTakeCaptureEvent captured;
    std::size_t cc121Events = 0;
    while (live.poll_take_capture(captured))
        if (captured.captureKind == LiveTakeCaptureKind::midi &&
            captured.midiKind == MidiInputKind::controlChange &&
            captured.controller == 121)
            ++cc121Events;
    CHECK(cc121Events == 1);
}

TEST_CASE("CC121 clears every routed sustain source with monitoring on or off") {
    for (const bool monitor : {true, false}) {
        LiveRuntime live;
        Project project = makeProject();
        REQUIRE(live.publish_committed_snapshot(snapshot(
            project, monitor ? "r2-cc121-multi-on-r1" : "r2-cc121-multi-off-r1")));
        REQUIRE(waitForActive(live,
            monitor ? "r2-cc121-multi-on-r1" : "r2-cc121-multi-off-r1"));
        REQUIRE(live.set_active_input_track("r2.midiperform.voice"));
        if (!monitor) REQUIRE(live.set_midi_monitor_enabled(false));
        REQUIRE(live.play());

        std::array<float, kBlock> left{};
        std::array<float, kBlock> right{};
        REQUIRE(processBlock(live, left, right));
        const std::uint64_t firstFrame = live.transport().monotonicFrame;
        for (const std::uint32_t source : {0U, 1U}) {
            REQUIRE(live.submit_midi_input(input(firstFrame, 0, 1,
                MidiInputKind::sustain, 2, 64, 127, source)));
            REQUIRE(live.submit_midi_input(input(firstFrame, kBlock, 2,
                MidiInputKind::watermark, 0, 0, 0, source)));
        }
        REQUIRE(processBlock(live, left, right));

        const std::uint64_t resetFrame = live.transport().monotonicFrame;
        REQUIRE(live.submit_midi_input(input(resetFrame, 0, 3,
            MidiInputKind::controlChange, 2, 121, 0, 0)));
        REQUIRE(live.submit_midi_input(input(resetFrame, kBlock, 4,
            MidiInputKind::watermark, 0, 0, 0, 0)));
        REQUIRE(processBlock(live, left, right));

        if (!monitor) REQUIRE(live.set_midi_monitor_enabled(true));
        REQUIRE(live.pause());
        REQUIRE(processBlock(live, left, right));
        REQUIRE(live.transport().state == LiveTransportSnapshot::State::paused);

        std::uint64_t frame = live.transport().monotonicFrame;
        REQUIRE(live.submit_midi_input(input(frame, 0, 3,
            MidiInputKind::noteOn, 2, 60, 100, 1)));
        REQUIRE(live.submit_midi_input(input(frame, kBlock, 4,
            MidiInputKind::watermark, 0, 0, 0, 1)));
        REQUIRE(processBlock(live, left, right));
        frame = live.transport().monotonicFrame;
        REQUIRE(live.submit_midi_input(input(frame, 0, 5,
            MidiInputKind::noteOff, 2, 60, 0, 1)));
        REQUIRE(live.submit_midi_input(input(frame, kBlock, 6,
            MidiInputKind::watermark, 0, 0, 0, 1)));
        REQUIRE(processBlock(live, left, right));
        REQUIRE(live.stats().midiActiveNotes == 0);

        double lateEnergy = 0.0;
        for (int block = 0; block < 80; ++block) {
            REQUIRE(processBlock(live, left, right));
            if (block >= 70) lateEnergy += energy(left, right);
        }
        CHECK(lateEnergy < 1.0e-10);
    }
}

TEST_CASE("full MIDI control queue retries a control reset without faking source disconnect") {
    Project project = makeProject();
    LiveCommittedSnapshot committed = snapshot(project, "r2-reset-retry-r1");
    committed.compileOptions.engine.performanceEventCapacity = 512;
    LiveRuntime live;
    REQUIRE(live.publish_committed_snapshot(std::move(committed)));
    REQUIRE(waitForActive(live, "r2-reset-retry-r1"));
    REQUIRE(live.set_active_input_track("r2.midiperform.voice"));
    REQUIRE(live.play());

    std::array<float, kBlock> left{};
    std::array<float, kBlock> right{};
    REQUIRE(processBlock(live, left, right));
    std::uint64_t frame = live.transport().monotonicFrame;
    REQUIRE(live.submit_midi_input(input(frame, 0, 1,
        MidiInputKind::controlChange, 2, 1, 64)));
    REQUIRE(live.submit_midi_input(input(frame, kBlock, 2,
        MidiInputKind::watermark)));
    REQUIRE(processBlock(live, left, right));

    frame = live.transport().monotonicFrame;
    for (std::uint64_t index = 0; index < 512; ++index) {
        REQUIRE(live.submit_midi_input(input(frame, 0, 3 + index,
            MidiInputKind::controlChange, 2, 1,
            static_cast<std::uint8_t>(index % 128U))));
    }
    MidiInputEvent loss = input(frame, 0, 515, MidiInputKind::captureLoss, 2);
    loss.droppedEventCount = 1;
    REQUIRE(live.submit_midi_input(loss));
    REQUIRE(live.submit_midi_input(input(frame, kBlock, 516,
        MidiInputKind::watermark)));
    REQUIRE(processBlock(live, left, right));

    REQUIRE(processBlock(live, left, right));
    frame = live.transport().monotonicFrame;
    REQUIRE(live.submit_midi_input(input(frame, 0, 517,
        MidiInputKind::noteOn, 2, 60, 100)));
    REQUIRE(live.submit_midi_input(input(frame, kBlock, 518,
        MidiInputKind::watermark)));
    REQUIRE(processBlock(live, left, right));
    CHECK(live.stats().midiActiveNotes == 1);
}

TEST_CASE("MIDI loss ownership counts direct, upstream, and full-critical rejection once") {
    const MidiLossResult direct = runMidiLossScenario(false, false, 9101);
    const MidiLossResult upstream = runMidiLossScenario(true, false, 9102);
    const MidiLossResult fullCritical = runMidiLossScenario(true, true, 9103);
    CHECK(direct.complete);
    CHECK(direct.droppedEvents == 1);
    CHECK(direct.overflowCount == 1);
    CHECK(direct.overflowEventCount == 1);
    CHECK(direct.overflowExact);
    CHECK(upstream.complete);
    CHECK(upstream.upstreamCaptureLossAccepted);
    CHECK(upstream.droppedEvents == 1);
    CHECK(upstream.overflowCount == 1);
    CHECK(!upstream.overflowExact);
    CHECK(fullCritical.complete);
    CHECK(!fullCritical.upstreamCaptureLossAccepted);
    CHECK(fullCritical.rejectedWatermark);
    CHECK(fullCritical.droppedEvents == 1);
    CHECK(fullCritical.overflowCount == 1);
    CHECK(!fullCritical.overflowExact);
}

TEST_CASE("MIDI admission rejects an unset route but preserves route-independent bookkeeping") {
    LiveRuntime live;
    REQUIRE(live.publish_committed_snapshot(snapshot(makeProject(), "r2-no-midi-route")));
    REQUIRE(waitForActive(live, "r2-no-midi-route"));

    const std::uint64_t frame = live.transport().monotonicFrame;
    const std::uint64_t rejectedBefore = live.stats().midiInputRejectedEvents;
    CHECK_FALSE(live.submit_midi_input(input(frame, 0, 1,
        MidiInputKind::noteOn, 0, 60, 100)));
    CHECK(live.stats().midiInputRejectedEvents == rejectedBefore + 1);
    CHECK(live.submit_midi_input(input(frame, kBlock, 2, MidiInputKind::watermark)));
    std::array<float, kBlock> left{};
    std::array<float, kBlock> right{};
    REQUIRE(processBlock(live, left, right));
    CHECK(live.stats().midiActiveNotes == 0);
}

TEST_CASE("MIDI source-sequence ordering stays valid when unsequenced events are mixed in") {
    LiveRuntime live;
    REQUIRE(live.publish_committed_snapshot(snapshot(makeProject(), "r2-mixed-sequence")));
    REQUIRE(waitForActive(live, "r2-mixed-sequence"));
    REQUIRE(live.set_active_input_track("r2.midiperform.voice"));
    REQUIRE(live.play());

    std::array<float, kBlock> left{};
    std::array<float, kBlock> right{};
    REQUIRE(processBlock(live, left, right));
    const std::uint64_t takeId = 9201;
    REQUIRE(live.begin_take(takeId));
    REQUIRE(processBlock(live, left, right));

    const std::uint64_t frame = live.transport().monotonicFrame;
    const std::uint64_t rejectedBefore = live.stats().midiInputRejectedEvents;
    REQUIRE(live.submit_midi_input(input(frame, 0, 2,
        MidiInputKind::controlChange, 0, 74, 80)));
    REQUIRE(live.submit_midi_input(input(frame, 0, 0,
        MidiInputKind::controlChange, 0, 1, 22)));
    REQUIRE(live.submit_midi_input(input(frame, 0, 1,
        MidiInputKind::controlChange, 0, 74, 40)));
    REQUIRE(live.submit_midi_input(input(frame, kBlock, 3, MidiInputKind::watermark)));
    REQUIRE(processBlock(live, left, right));

    CHECK(live.stats().midiInputRejectedEvents == rejectedBefore);
    std::vector<LiveTakeCaptureEvent> controls;
    LiveTakeCaptureEvent captured;
    while (live.poll_take_capture(captured))
        if (captured.captureKind == LiveTakeCaptureKind::midi &&
            captured.midiKind == MidiInputKind::controlChange)
            controls.push_back(captured);
    REQUIRE(controls.size() == 3);
    CHECK(std::any_of(controls.begin(), controls.end(), [](const auto& event) {
        return event.controller == 74 && event.value == 40;
    }));
    CHECK(std::any_of(controls.begin(), controls.end(), [](const auto& event) {
        return event.controller == 74 && event.value == 80;
    }));
}

TEST_CASE("interrupted CC121 capture is safe with a null graph during drain") {
    LiveRuntime live;
    REQUIRE(live.publish_committed_snapshot(snapshot(makeProject(), "r2-null-graph-reset")));
    REQUIRE(waitForActive(live, "r2-null-graph-reset"));
    REQUIRE(live.set_active_input_track("r2.midiperform.voice"));
    REQUIRE(live.play());

    std::array<float, kBlock> left{};
    std::array<float, kBlock> right{};
    REQUIRE(processBlock(live, left, right));
    const std::uint64_t sourceAnchor = live.transport().monotonicFrame;
    REQUIRE(live.submit_midi_input(input(sourceAnchor, 0, 1,
        MidiInputKind::controlChange, 0, 74, 90)));
    REQUIRE(processBlock(live, left, right));

    constexpr std::uint64_t takeId = 9202;
    REQUIRE(live.begin_take(takeId));
    REQUIRE(processBlock(live, left, right));
    const std::uint64_t resetSourceFrame = sourceAnchor + kBlock + kBlock / 2U;
    REQUIRE(live.submit_midi_input(input(resetSourceFrame, 0, 2,
        MidiInputKind::controlChange, 0, 121, 0)));
    REQUIRE(live.finalize_interrupted_take(takeId));

    bool sawReset = false;
    LiveTakeCaptureEvent captured;
    while (live.poll_take_capture(captured)) {
        sawReset = sawReset ||
            (captured.captureKind == LiveTakeCaptureKind::midi &&
             captured.midiKind == MidiInputKind::controlChange &&
             captured.controller == 121 &&
             captured.monotonicFrame == resetSourceFrame);
    }
    CHECK(sawReset);
}

TEST_CASE("MIDI consumption rejects a queued route invalidated before its timestamp") {
    LiveRuntime live;
    REQUIRE(live.publish_committed_snapshot(snapshot(makeProject(), "r2-route-before")));
    REQUIRE(waitForActive(live, "r2-route-before"));
    REQUIRE(live.set_active_input_track("r2.midiperform.voice"));
    REQUIRE(live.play());

    std::array<float, kBlock> left{};
    std::array<float, kBlock> right{};
    REQUIRE(processBlock(live, left, right));
    constexpr std::uint64_t takeId = 9203;
    REQUIRE(live.begin_take(takeId));
    REQUIRE(processBlock(live, left, right));

    Project disabled = makeProject();
    Track* voice = findTrack(disabled, "r2.midiperform.voice");
    REQUIRE(voice != nullptr);
    voice->enabled = false;
    REQUIRE(live.publish_committed_snapshot(snapshot(std::move(disabled), "r2-route-disabled")));
    REQUIRE(waitForCompile(live));

    const std::uint64_t frame = live.transport().monotonicFrame;
    const std::uint64_t rejectedBefore = live.stats().midiInputRejectedEvents;
    REQUIRE(live.submit_midi_input(input(frame, kBlock * 4U, 1,
        MidiInputKind::controlChange, 0, 121, 0)));
    for (std::uint32_t block = 0; block < 5; ++block)
        REQUIRE(processBlock(live, left, right));

    CHECK(live.graph_status().activeRevision == "r2-route-disabled");
    CHECK(live.stats().midiInputRejectedEvents == rejectedBefore + 1);
    LiveTakeCaptureEvent captured;
    bool sawInvalidReset = false;
    while (live.poll_take_capture(captured))
        sawInvalidReset = sawInvalidReset ||
            (captured.captureKind == LiveTakeCaptureKind::midi &&
             captured.midiKind == MidiInputKind::controlChange &&
             captured.controller == 121);
    CHECK_FALSE(sawInvalidReset);
}

TEST_CASE("disabling a routed track releases held MIDI state and allows rearming") {
    LiveRuntime live;
    REQUIRE(live.publish_committed_snapshot(snapshot(makeProject(), "r2-disable-r1")));
    REQUIRE(waitForActive(live, "r2-disable-r1"));
    REQUIRE(live.set_active_input_track("r2.midiperform.voice"));
    REQUIRE(live.play());

    std::array<float, kBlock> left{};
    std::array<float, kBlock> right{};
    REQUIRE(processBlock(live, left, right));
    std::uint64_t frame = live.transport().monotonicFrame;
    REQUIRE(live.submit_midi_input(input(frame, 0, 1,
        MidiInputKind::noteOn, 0, 60, 100)));
    REQUIRE(live.submit_midi_input(input(frame, kBlock, 2,
        MidiInputKind::watermark)));
    REQUIRE(processBlock(live, left, right));
    REQUIRE(live.stats().midiActiveNotes == 1);

    Project disabled = makeProject();
    Track* voice = findTrack(disabled, "r2.midiperform.voice");
    REQUIRE(voice != nullptr);
    voice->enabled = false;
    REQUIRE(live.publish_committed_snapshot(snapshot(std::move(disabled), "r2-disable-r2")));
    // While playing, give the worker a real callback cadence for graph pre-roll.
    REQUIRE(waitForActiveAtAudioCadence(live, "r2-disable-r2"));
    CHECK(live.stats().midiActiveNotes == 0);
    CHECK_FALSE(live.set_active_input_track("r2.midiperform.voice"));
    frame = live.transport().monotonicFrame;
    const std::uint64_t rejectedBefore = live.stats().midiInputRejectedEvents;
    CHECK_FALSE(live.submit_midi_input(input(frame, 0, 3,
        MidiInputKind::noteOff, 0, 60, 0)));
    CHECK(live.stats().midiInputRejectedEvents == rejectedBefore + 1);

    REQUIRE(live.publish_committed_snapshot(snapshot(makeProject(), "r2-disable-r3")));
    REQUIRE(waitForActiveAtAudioCadence(live, "r2-disable-r3"));
    REQUIRE(processBlock(live, left, right));
    const auto silent = [](float sample) { return std::abs(sample) < 1.0e-7F; };
    CHECK(std::ranges::all_of(left, silent));
    CHECK(std::ranges::all_of(right, silent));
    REQUIRE(live.set_active_input_track("r2.midiperform.voice"));
    frame = live.transport().monotonicFrame;
    REQUIRE(live.submit_midi_input(input(frame, 0, 4,
        MidiInputKind::noteOn, 0, 64, 100)));
    REQUIRE(live.submit_midi_input(input(frame, kBlock, 5,
        MidiInputKind::watermark)));
    REQUIRE(processBlock(live, left, right));
    REQUIRE(live.stats().midiActiveNotes == 1);
    CHECK_FALSE(std::ranges::all_of(left, silent));
    frame = live.transport().monotonicFrame;
    REQUIRE(live.submit_midi_input(input(frame, 0, 6,
        MidiInputKind::noteOff, 0, 64, 0)));
    REQUIRE(live.submit_midi_input(input(frame, kBlock, 7,
        MidiInputKind::watermark)));
    REQUIRE(processBlock(live, left, right));
    CHECK(live.stats().midiActiveNotes == 0);
}
