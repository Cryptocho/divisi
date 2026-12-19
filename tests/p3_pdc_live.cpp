#include <divisi/live.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <memory>
#include <string>
#include <stdexcept>
#include <thread>
#include <string_view>
#include <utility>

namespace {
using namespace divisi;

constexpr std::uint32_t kBlockFrames = 128;
constexpr std::uint32_t kOutputRate = 48'000;
constexpr std::uint32_t kLookaheadFrames = 37;

[[nodiscard]] Project liveProject(std::uint32_t lookahead, std::string revision) {
    Project project;
    project.id = "p3.pdc.live";
    project.name = "PDC live fixture";
    project.revisionId = std::move(revision);
    project.sampleRate = kOutputRate;
    project.tempoMap = {{MusicalTime{0, 1}, 120.0, {}}};
    project.timeSignatureMap = {{MusicalTime{0, 1}, 4, 4, {}}};

    Track master;
    master.id = "p3.pdc.master";
    master.kind = TrackKind::master;
    master.order = 100;

    Track voice;
    voice.id = "p3.pdc.voice";
    voice.kind = TrackKind::instrument;
    voice.order = 0;
    voice.outputId = master.id;
    voice.deviceIds = {"p3.pdc.synth", "p3.pdc.limiter"};
    project.tracks = {master, voice};

    Device synth;
    synth.id = "p3.pdc.synth";
    synth.kind = "synth";
    synth.seed = 123;
    synth.parameters = {
        {"level", 0.2}, {"unison", 1.0}, {"detune_cents", 0.0},
        {"stereo_width", 0.0}, {"attack_ms", 0.0}, {"decay_ms", 0.0},
        {"sustain", 1.0}, {"release_ms", 0.0}, {"sub_level", 0.0},
        {"oscillator2_level", 0.0}, {"waveform", 4.0},
    };
    Device limiter;
    limiter.id = "p3.pdc.limiter";
    limiter.kind = "limiter";
    limiter.parameters = {{"ceiling_db", -6.0},
                          {"lookahead_frames", static_cast<double>(lookahead)}};
    project.devices = {std::move(synth), std::move(limiter)};
    return project;
}

[[nodiscard]] LiveCommittedSnapshot snapshot(Project project) {
    LiveCommittedSnapshot committed;
    committed.revision = project.revisionId;
    committed.branch = "main";
    committed.project = std::make_shared<const Project>(std::move(project));
    committed.compileOptions.engine.sampleRate = kOutputRate;
    committed.compileOptions.engine.maxFrames = kBlockFrames;
    return committed;
}

[[nodiscard]] bool renderBlock(LiveRuntime& live) {
    std::array<float, kBlockFrames> left{};
    std::array<float, kBlockFrames> right{};
    return live.process(left.data(), right.data(), kBlockFrames, kOutputRate);
}

[[nodiscard]] float renderPeak(LiveRuntime& live) {
    std::array<float, kBlockFrames> left{};
    std::array<float, kBlockFrames> right{};
    if (!live.process(left.data(), right.data(), kBlockFrames, kOutputRate)) return 0.0F;
    float peak = 0.0F;
    for (std::size_t i = 0; i < left.size(); ++i)
        peak = std::max({peak, std::abs(left[i]), std::abs(right[i])});
    return peak;
}

[[nodiscard]] bool sendNoteOn(LiveRuntime& live, std::uint64_t sequence) {
    MidiInputEvent event;
    event.sourceFrame = live.transport().monotonicFrame;
    event.cycleStartFrame = static_cast<std::uint32_t>(event.sourceFrame);
    event.sourceSequence = sequence;
    event.sourceSampleRate = kOutputRate;
    event.sourceClockId = 1;
    event.kind = MidiInputKind::noteOn;
    event.channel = 2;
    event.data1 = 60;
    event.data2 = 108;
    if (!live.submit_midi_input(event)) return false;
    event.kind = MidiInputKind::watermark;
    event.frameOffset = kBlockFrames;
    event.sourceFrame += kBlockFrames;
    ++event.sourceSequence;
    return live.submit_midi_input(event);
}

[[nodiscard]] bool waitForRevision(LiveRuntime& live, std::string_view revision) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    do {
        if (!renderBlock(live)) return false;
        const LiveGraphStatus graph = live.graph_status();
        if (graph.activeRevision == revision && graph.activeRequest == graph.request &&
            !live.transport().graphPending) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    } while (std::chrono::steady_clock::now() < deadline);
    return false;
}

[[nodiscard]] bool waitForRevisionPair(
    LiveRuntime& first, LiveRuntime& second, std::string_view revision) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    do {
        if (!renderBlock(first) || !renderBlock(second)) return false;
        const LiveGraphStatus firstGraph = first.graph_status();
        const LiveGraphStatus secondGraph = second.graph_status();
        if (firstGraph.activeRevision == revision &&
            firstGraph.activeRequest == firstGraph.request &&
            !first.transport().graphPending &&
            secondGraph.activeRevision == revision &&
            secondGraph.activeRequest == secondGraph.request &&
            !second.transport().graphPending) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    } while (std::chrono::steady_clock::now() < deadline);
    return false;
}
} // namespace

TEST_CASE("Live reports actual graph delay without shifting transport and recompiles lookahead") {
    LiveRuntime live;
    REQUIRE(live.publish_committed_snapshot(snapshot(liveProject(kLookaheadFrames, "r1"))));
    REQUIRE(waitForRevision(live, "r1"));

    const LiveGraphStatus delayedGraph = live.graph_status();
    CHECK(delayedGraph.delayCompensationFrames == kLookaheadFrames);
    CHECK_FALSE(delayedGraph.renderingOriginalSources);

    const LiveTransportSnapshot beforePlay = live.transport();
    REQUIRE(live.play());
    REQUIRE(renderBlock(live));
    const auto tap = live.tap_snapshot("p3.pdc.voice");
    REQUIRE(tap.has_value());
    CHECK(tap->delayCompensationFrames == kLookaheadFrames);
    const LiveTransportSnapshot afterBlock = live.transport();
    CHECK(afterBlock.monotonicFrame == beforePlay.monotonicFrame + kBlockFrames);
    CHECK(afterBlock.timelineFrame == beforePlay.timelineFrame + kBlockFrames);
    CHECK(live.graph_status().delayCompensationFrames == kLookaheadFrames);

    REQUIRE(live.publish_committed_snapshot(snapshot(liveProject(0, "r2"))));
    REQUIRE(waitForRevision(live, "r2"));
    CHECK(live.graph_status().delayCompensationFrames == 0);
    CHECK_FALSE(live.graph_status().renderingOriginalSources);
}

TEST_CASE("pruned wet effects do not delay live graph adoption after note release") {
    const auto addMutedWetBus = [](Project project) {
        const auto voice = std::find_if(project.tracks.begin(), project.tracks.end(),
            [](const Track& track) { return track.id == "p3.pdc.voice"; });
        if (voice == project.tracks.end())
            throw std::runtime_error("PDC fixture lost its voice track");
        voice->sends.push_back(Send{
            "p3.pdc.zero-send", "p3.pdc.muted-bus", 0.0, false, {}, false});

        Track bus;
        bus.id = "p3.pdc.muted-bus";
        bus.kind = TrackKind::bus;
        bus.order = 1;
        bus.muted = true;
        bus.outputId = "p3.pdc.master";
        bus.deviceIds = {"p3.pdc.muted-delay", "p3.pdc.muted-limiter"};
        project.tracks.push_back(std::move(bus));

        Device delay;
        delay.id = "p3.pdc.muted-delay";
        delay.kind = "delay";
        delay.parameters = {{"wet", 1.0}, {"time_ms", 200.0},
                            {"feedback", 0.95}, {"sync", 0.0}};
        Device limiter;
        limiter.id = "p3.pdc.muted-limiter";
        limiter.kind = "limiter";
        limiter.parameters = {{"ceiling_db", -6.0}, {"lookahead_frames", 64.0}};
        project.devices.push_back(std::move(delay));
        project.devices.push_back(std::move(limiter));
        return project;
    };

    LiveRuntime live;
    REQUIRE(live.publish_committed_snapshot(
        snapshot(addMutedWetBus(liveProject(kLookaheadFrames, "pruned-wet-r1")))));
    REQUIRE(waitForRevision(live, "pruned-wet-r1"));
    REQUIRE(live.set_active_input_track("p3.pdc.voice"));
    REQUIRE(live.play());
    REQUIRE(renderBlock(live));
    REQUIRE(sendNoteOn(live, 1));
    REQUIRE(renderBlock(live));
    REQUIRE(live.stats().midiActiveNotes == 1);

    MidiInputEvent noteOff;
    noteOff.sourceFrame = live.transport().monotonicFrame;
    noteOff.cycleStartFrame = static_cast<std::uint32_t>(noteOff.sourceFrame);
    noteOff.sourceSequence = 3;
    noteOff.sourceSampleRate = kOutputRate;
    noteOff.sourceClockId = 1;
    noteOff.kind = MidiInputKind::noteOff;
    noteOff.channel = 2;
    noteOff.data1 = 60;
    REQUIRE(live.submit_midi_input(noteOff));
    noteOff.kind = MidiInputKind::watermark;
    noteOff.frameOffset = kBlockFrames;
    noteOff.sourceFrame += kBlockFrames;
    ++noteOff.sourceSequence;
    REQUIRE(live.submit_midi_input(noteOff));
    REQUIRE(renderBlock(live));
    REQUIRE(live.stats().midiActiveNotes == 0);

    REQUIRE(live.publish_committed_snapshot(
        snapshot(addMutedWetBus(liveProject(0, "pruned-wet-r2")))));
    REQUIRE(waitForRevision(live, "pruned-wet-r2"));
    CHECK(live.graph_status().delayCompensationFrames == 0);
}

TEST_CASE("Live PDC graph replacement drains live performance without stopping transport") {
    LiveRuntime live;
    LiveRuntime reference;
    for (auto* runtime : {&live, &reference}) {
        Project initial = liveProject(kLookaheadFrames, "held");
        initial.devices.front().parameters["release_ms"] = 15.0;
        REQUIRE(runtime->publish_committed_snapshot(snapshot(std::move(initial))));
        REQUIRE(waitForRevision(*runtime, "held"));
        REQUIRE(runtime->set_active_input_track("p3.pdc.voice"));
        REQUIRE(runtime->play());
        REQUIRE(renderBlock(*runtime));
    }
    REQUIRE(live.graph_status().delayCompensationFrames == kLookaheadFrames);

    const auto sendNote = [](LiveRuntime& target, MidiInputKind kind, std::uint64_t sequence) {
        MidiInputEvent event;
        event.sourceFrame = target.transport().monotonicFrame;
        event.cycleStartFrame = static_cast<std::uint32_t>(event.sourceFrame);
        event.sourceSequence = sequence;
        event.sourceSampleRate = kOutputRate;
        event.sourceClockId = 1;
        event.kind = kind;
        event.channel = 2;
        event.data1 = 60;
        event.data2 = kind == MidiInputKind::noteOn ? 108 : 0;
        if (!target.submit_midi_input(event)) return false;
        event.kind = MidiInputKind::watermark;
        event.frameOffset = kBlockFrames;
        event.sourceFrame += kBlockFrames;
        ++event.sourceSequence;
        return target.submit_midi_input(event);
    };
    const auto compareBlock = [&](bool expectSound) {
        std::array<float, kBlockFrames> left{}, right{}, refLeft{}, refRight{};
        const auto before = live.transport();
        REQUIRE(live.process(left.data(), right.data(), kBlockFrames, kOutputRate));
        REQUIRE(reference.process(refLeft.data(), refRight.data(), kBlockFrames, kOutputRate));
        const auto after = live.transport();
        CHECK(after.state == LiveTransportSnapshot::State::playing);
        CHECK(after.timelineFrame == before.timelineFrame + kBlockFrames);
        CHECK(after.monotonicFrame == before.monotonicFrame + kBlockFrames);
        float peak = 0.0F;
        float difference = 0.0F;
        for (std::size_t i = 0; i < left.size(); ++i) {
            peak = std::max({peak, std::abs(left[i]), std::abs(right[i])});
            difference = std::max({difference, std::abs(left[i] - refLeft[i]),
                                  std::abs(right[i] - refRight[i])});
        }
        CHECK(difference < 1.0e-6F);
        if (expectSound) CHECK(peak > 1.0e-6F);
    };
    for (auto* runtime : {&live, &reference})
        REQUIRE(sendNote(*runtime, MidiInputKind::noteOn, 1));
    compareBlock(true);
    REQUIRE(live.stats().midiActiveNotes == 1);

    REQUIRE(live.publish_committed_snapshot(snapshot(liveProject(0, "replacement"))));
    const auto request = live.graph_status().request;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (live.graph_status().compiling && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    REQUIRE_FALSE(live.graph_status().compiling);
    for (int i = 0; i < 8; ++i) {
        compareBlock(true);
        CHECK(live.graph_status().activeRevision == "held");
        CHECK(live.graph_status().request == request);
        CHECK(live.stats().midiActiveNotes == 1);
    }

    for (auto* runtime : {&live, &reference})
        REQUIRE(sendNote(*runtime, MidiInputKind::noteOff, 3));
    compareBlock(true);
    CHECK(live.stats().midiActiveNotes == 0);
    for (int i = 0; i < 3; ++i) {
        compareBlock(true);
        CHECK(live.graph_status().activeRevision == "held");
    }
    const auto idleDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (live.graph_status().activeRevision != "replacement" &&
           std::chrono::steady_clock::now() < idleDeadline) {
        compareBlock(false);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK(live.graph_status().activeRevision == "replacement");
    CHECK(live.graph_status().delayCompensationFrames == 0);
}

TEST_CASE("Live Studio fader preview changes rendered gain, cancels smoothly, and commits without bounce") {
    LiveRuntime live;
    LiveRuntime reference;
    Project initial = liveProject(0, "fader-r1");
    initial.tracks[1].deviceIds = {"p3.pdc.synth"};
    initial.devices.pop_back();
    const std::string projectId = initial.id;
    const std::string trackId = "p3.pdc.voice";
    REQUIRE(live.publish_committed_snapshot(snapshot(initial)));
    REQUIRE(reference.publish_committed_snapshot(snapshot(initial)));
    REQUIRE(waitForRevisionPair(live, reference, "fader-r1"));

    for (LiveRuntime* runtime : {&live, &reference}) {
        REQUIRE(runtime->set_active_input_track(trackId));
        REQUIRE(runtime->play());
        REQUIRE(renderBlock(*runtime));
    }
    REQUIRE(sendNoteOn(live, 1));
    REQUIRE(sendNoteOn(reference, 1));

    const auto renderPair = [&]() {
        const float actual = renderPeak(live);
        const float baseline = renderPeak(reference);
        return std::pair{actual, baseline};
    };
    std::pair<float, float> peaks{};
    for (int i = 0; i < 12; ++i) peaks = renderPair();
    REQUIRE(peaks.second > 1.0e-6F);
    CHECK(peaks.first / peaks.second == doctest::Approx(1.0F).epsilon(0.03));

    LiveTrackFaderGesture gesture{
        projectId, "main", "fader-r1", trackId, 1, 0.0, liveFrameNow};
    REQUIRE(live.track_fader_gesture_begin(gesture));
    REQUIRE(renderPair().second > 1.0e-6F);
    gesture.value = -18.0;
    REQUIRE(live.track_fader_gesture_change(gesture));
    for (int i = 0; i < 32; ++i) peaks = renderPair();
    CHECK(peaks.first / peaks.second < 0.15F);

    REQUIRE(live.track_fader_gesture_cancel(gesture));
    for (int i = 0; i < 40; ++i) peaks = renderPair();
    CHECK(peaks.first / peaks.second == doctest::Approx(1.0F).epsilon(0.03));

    Project parameterOnly = initial;
    parameterOnly.revisionId = "fader-r1-parameter";
    parameterOnly.devices[0].parameters["level"] = 0.25;
    REQUIRE(live.publish_committed_snapshot(snapshot(parameterOnly)));
    REQUIRE(reference.publish_committed_snapshot(snapshot(parameterOnly)));
    REQUIRE(waitForRevisionPair(live, reference, "fader-r1-parameter"));
    gesture.revision = "fader-r1-parameter";
    gesture.generation = 2;
    gesture.value = 0.0;
    REQUIRE(live.track_fader_gesture_begin(gesture));
    gesture.value = -12.0;
    REQUIRE(live.track_fader_gesture_change(gesture));
    for (int i = 0; i < 32; ++i) peaks = renderPair();
    CHECK(peaks.first / peaks.second < 0.30F);
    REQUIRE(live.track_fader_gesture_cancel(gesture));
    for (int i = 0; i < 40; ++i) peaks = renderPair();
    CHECK(peaks.first / peaks.second == doctest::Approx(1.0F).epsilon(0.03));

    Project noOp = parameterOnly;
    noOp.revisionId = "fader-r1-noop";
    REQUIRE(live.publish_committed_snapshot(snapshot(noOp)));
    REQUIRE(reference.publish_committed_snapshot(snapshot(noOp)));
    REQUIRE(waitForRevisionPair(live, reference, "fader-r1-noop"));
    gesture.revision = "fader-r1-noop";
    gesture.generation = 3;
    gesture.value = 0.0;
    REQUIRE(live.track_fader_gesture_begin(gesture));
    gesture.value = -6.0;
    REQUIRE(live.track_fader_gesture_change(gesture));
    for (int i = 0; i < 32; ++i) peaks = renderPair();
    CHECK(peaks.first / peaks.second < 0.60F);
    REQUIRE(live.track_fader_gesture_cancel(gesture));
    for (int i = 0; i < 40; ++i) peaks = renderPair();
    CHECK(peaks.first / peaks.second == doctest::Approx(1.0F).epsilon(0.03));

    gesture.generation = 4;
    gesture.value = 0.0;
    REQUIRE(live.track_fader_gesture_begin(gesture));
    gesture.value = -12.0;
    REQUIRE(live.track_fader_gesture_change(gesture));
    for (int i = 0; i < 3; ++i) peaks = renderPair();
    float preCommitRatio = peaks.first / peaks.second;
    Project committed = noOp;
    committed.revisionId = "fader-r2";
    committed.tracks[1].faderDb = -12.0;
    REQUIRE(live.publish_committed_snapshot(snapshot(committed)));
    REQUIRE(live.track_fader_gesture_end(gesture));
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    bool firstCommittedBlockObserved = false;
    float committedRatio = 0.0F;
    while (std::chrono::steady_clock::now() < deadline) {
        const bool wasCommitted =
            live.graph_status().activeRevision == "fader-r2";
        peaks = renderPair();
        const float ratio = peaks.first / peaks.second;
        if (!wasCommitted &&
            live.graph_status().activeRevision == "fader-r2") {
            committedRatio = ratio;
            firstCommittedBlockObserved = true;
            break;
        }
        preCommitRatio = ratio;
        if (wasCommitted) {
            committedRatio = ratio;
            firstCommittedBlockObserved = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(live.graph_status().activeRevision == "fader-r2");
    REQUIRE(firstCommittedBlockObserved);
    CHECK(committedRatio < preCommitRatio + 0.1F);
    for (int i = 0; i < 32; ++i) peaks = renderPair();
    CHECK(peaks.first / peaks.second ==
          doctest::Approx(std::pow(10.0F, -12.0F / 20.0F)).epsilon(0.03));

    LiveTrackFaderGesture stale = gesture;
    stale.generation = 5;
    stale.value = -6.0;
    CHECK_FALSE(live.track_fader_gesture_begin(stale));
    stale.projectId = "another-project";
    stale.revision = "fader-r2";
    stale.generation = 6;
    CHECK_FALSE(live.track_fader_gesture_begin(stale));
}
