#include <divisi/live.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <memory>
#include <string>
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
