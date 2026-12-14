#include <divisi/live.hpp>
#include <divisi/timeline_clock.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <memory>
#include <utility>
#include <string_view>
#include <thread>

namespace {
using namespace divisi;

constexpr std::uint32_t kFrames = 256;

[[nodiscard]] Project clockProject() {
    Project project;
    project.id = "p3.live.clock";
    project.name = "P3 live clock fixture";
    project.sampleRate = 48'000;
    project.tempoMap = {
        {MusicalTime{0, 1}, 120.0, {}},
        {MusicalTime{4, 1}, 90.0, {}},
        {MusicalTime{7, 1}, 150.0, {}},
    };
    project.timeSignatureMap = {
        {MusicalTime{0, 1}, 4, 4, {}},
        {MusicalTime{4, 1}, 3, 4, {}},
        {MusicalTime{7, 1}, 7, 8, {}},
    };

    Track master;
    master.id = "p3.master";
    master.name = "Master";
    master.kind = TrackKind::master;
    master.order = 100;

    Track voice;
    voice.id = "p3.voice";
    voice.name = "Voice";
    voice.kind = TrackKind::instrument;
    voice.order = 0;
    voice.outputId = master.id;
    voice.deviceIds = {"p3.synth"};
    project.tracks = {master, voice};

    Device synth;
    synth.id = "p3.synth";
    synth.kind = "synth";
    synth.seed = 123;
    synth.parameters = {
        {"level", 0.0}, {"unison", 1.0}, {"detune_cents", 0.0},
        {"stereo_width", 0.0}, {"attack_ms", 0.0}, {"decay_ms", 0.0},
        {"sustain", 1.0}, {"release_ms", 0.0}, {"sub_level", 0.0},
        {"oscillator2_level", 0.0}, {"waveform", 4.0},
    };
    project.devices.push_back(std::move(synth));
    return project;
}

[[nodiscard]] LiveCommittedSnapshot snapshot(Project project, std::string revision) {
    LiveCommittedSnapshot committed;
    committed.project = std::make_shared<const Project>(std::move(project));
    committed.branch = "main";
    committed.revision = std::move(revision);
    committed.compileOptions.engine.sampleRate = committed.project->sampleRate;
    committed.compileOptions.engine.maxFrames = kFrames;
    return committed;
}

[[nodiscard]] bool render(LiveRuntime& live, std::uint32_t frames,
                          std::uint32_t sampleRate) {
    std::array<float, kFrames> left{};
    std::array<float, kFrames> right{};
    return frames <= kFrames &&
        live.process(left.data(), right.data(), frames, sampleRate);
}

[[nodiscard]] bool waitForLatest(LiveRuntime& live, std::string_view revision,
                                 std::uint32_t sampleRate) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    do {
        if (!render(live, 128, sampleRate)) return false;
        const LiveGraphStatus graph = live.graph_status();
        const LiveTransportSnapshot transport = live.transport();
        if (graph.activeRevision == revision && graph.activeRequest == graph.request &&
            transport.sampleRate == sampleRate && !transport.graphPending)
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    } while (std::chrono::steady_clock::now() < deadline);
    return false;
}

[[nodiscard]] std::optional<TimelineClock::BeatFrame> nextBeat(
    const TimelineClock& clock, const MusicalTime& time) {
    return clock.next_beat(clock.frame_at(time));
}
} // namespace

TEST_CASE("TimelineClock drives live beats across non-beat tempo and short-bar splits") {
    const Project project = clockProject();
    const TimelineClock clock(project, 48'000);

    const auto atThree = nextBeat(clock, MusicalTime{3, 1});
    REQUIRE(atThree.has_value());
    CHECK(atThree->frame == 72'000);
    CHECK_FALSE(atThree->accent);

    const auto afterThree = clock.next_beat(72'001);
    REQUIRE(afterThree.has_value());
    CHECK(afterThree->frame == 96'000);
    CHECK(afterThree->accent);

    const auto afterFour = clock.next_beat(96'001);
    REQUIRE(afterFour.has_value());
    CHECK(afterFour->frame == 128'000);
    CHECK_FALSE(afterFour->accent);

    const auto beforeSeven = clock.next_beat(191'999);
    REQUIRE(beforeSeven.has_value());
    CHECK(beforeSeven->frame == 192'000);
    CHECK(beforeSeven->accent);

    const auto afterSeven = clock.next_beat(192'001);
    REQUIRE(afterSeven.has_value());
    CHECK(afterSeven->frame == 201'600);
    CHECK_FALSE(afterSeven->accent);

    Project shortBar = project;
    shortBar.tempoMap = {{MusicalTime{0, 1}, 120.0, {}}};
    shortBar.timeSignatureMap = {
        {MusicalTime{0, 1}, 4, 4, {}},
        {MusicalTime{3, 2}, 3, 8, {}},
    };
    const TimelineClock shortClock(shortBar, 48'000);
    const auto splitAccent = shortClock.next_beat(30'001);
    REQUIRE(splitAccent.has_value());
    CHECK(splitAccent->frame == 36'000);
    CHECK(splitAccent->accent);
    const auto beatTwo = shortClock.next_beat(36'001);
    REQUIRE(beatTwo.has_value());
    CHECK(beatTwo->frame == 48'000);
    CHECK_FALSE(beatTwo->accent);
    const auto shortBarEnd = shortClock.next_beat(60'001);
    REQUIRE(shortBarEnd.has_value());
    CHECK(shortBarEnd->frame == 72'000);
    CHECK(shortBarEnd->accent);
}

TEST_CASE("Live musical loops retain QN through tempo and actual output-rate changes") {
    LiveRuntime live;
    Project project = clockProject();
    REQUIRE(live.publish_committed_snapshot(snapshot(project, "p3-live-r1")));
    REQUIRE(waitForLatest(live, "p3-live-r1", 48'000));

    const MusicalTime loopStart{3999, 1000};
    const MusicalTime loopEnd{4001, 1000};
    REQUIRE(live.set_musical_loop(loopStart, loopEnd));
    REQUIRE(waitForLatest(live, "p3-live-r1", 48'000));
    const TimelineClock projectClock(project, 48'000);
    const LoopRegion expected48{
        projectClock.frame_at(loopStart), projectClock.frame_at(loopEnd)};
    REQUIRE(live.transport().loop.has_value());
    CHECK(live.transport().loop->startFrame == expected48.startFrame);
    CHECK(live.transport().loop->endFrame == expected48.endFrame);
    CHECK_FALSE(live.set_musical_loop(loopEnd, loopStart));
    CHECK(live.transport().loop->startFrame == expected48.startFrame);
    CHECK(live.transport().loop->endFrame == expected48.endFrame);

    REQUIRE(live.seek(expected48.startFrame));
    REQUIRE(waitForLatest(live, "p3-live-r1", 48'000));
    REQUIRE(live.transport().timelineFrame == expected48.startFrame);
    REQUIRE(live.set_metronome_enabled(true));
    REQUIRE(live.play());
    const std::uint64_t clicksBefore = live.stats().metronomeClicks;
    constexpr std::uint64_t totalFrames = 100U * 56U;
    constexpr std::array<std::uint32_t, 3> blockSizes{64, 128, 256};
    std::uint64_t renderedFrames = 0;
    std::size_t blockIndex = 0;
    while (renderedFrames < totalFrames) {
        const std::uint32_t amount = static_cast<std::uint32_t>(std::min<std::uint64_t>(
            blockSizes[blockIndex++ % blockSizes.size()], totalFrames - renderedFrames));
        REQUIRE(render(live, amount, 48'000));
        renderedFrames += amount;
    }
    CHECK(live.stats().metronomeClicks - clicksBefore == 100);
    CHECK(live.transport().loopPass == 100);
    CHECK(live.transport().timelineFrame == expected48.startFrame);

    REQUIRE(live.pause());
    REQUIRE(render(live, 64, 48'000));
    REQUIRE(live.transport().state == LiveTransportSnapshot::State::paused);
    REQUIRE(render(live, 64, 44'100));
    REQUIRE(waitForLatest(live, "p3-live-r1", 44'100));
    const TimelineClock outputClock44(project, 44'100);
    const LoopRegion expected44{
        outputClock44.frame_at(loopStart), outputClock44.frame_at(loopEnd)};
    REQUIRE(live.transport().loop.has_value());
    CHECK(live.transport().loop->startFrame == expected44.startFrame);
    CHECK(live.transport().loop->endFrame == expected44.endFrame);

    Project changedTempo = project;
    changedTempo.tempoMap[1].bpm = 60.0;
    REQUIRE(live.publish_committed_snapshot(snapshot(changedTempo, "p3-live-r2")));
    REQUIRE(waitForLatest(live, "p3-live-r2", 44'100));
    const TimelineClock changedClock44(changedTempo, 44'100);
    CHECK(live.transport().loop->startFrame == changedClock44.frame_at(loopStart));
    CHECK(live.transport().loop->endFrame == changedClock44.frame_at(loopEnd));

    REQUIRE(render(live, 64, 32'000));
    REQUIRE(waitForLatest(live, "p3-live-r2", 32'000));
    const TimelineClock changedClock32(changedTempo, 32'000);
    const LoopRegion expected32{
        changedClock32.frame_at(loopStart), changedClock32.frame_at(loopEnd)};
    REQUIRE(live.transport().loop.has_value());
    CHECK(live.transport().loop->startFrame == expected32.startFrame);
    CHECK(live.transport().loop->endFrame == expected32.endFrame);

    REQUIRE(live.seek(expected32.startFrame));
    REQUIRE(waitForLatest(live, "p3-live-r2", 32'000));
    CHECK(live.transport().timelineFrame == expected32.startFrame);
    CHECK(live.transport().loopPass == 0);
    REQUIRE(live.play());
    REQUIRE(render(live, 64, 32'000));
    CHECK(live.transport().state == LiveTransportSnapshot::State::playing);
    CHECK(live.transport().loopPass == 1);
    CHECK(live.transport().timelineFrame == expected32.startFrame + 16);
}

TEST_CASE("Live explicit frame loops remain frame-based") {
    LiveRuntime live;
    REQUIRE(live.publish_committed_snapshot(snapshot(clockProject(), "p3-frame-r1")));
    REQUIRE(waitForLatest(live, "p3-frame-r1", 48'000));

    const LoopRegion frameLoop{512, 2'048, LoopMode::restartFromPreRoll};
    REQUIRE(live.set_loop(frameLoop));
    REQUIRE(waitForLatest(live, "p3-frame-r1", 48'000));
    REQUIRE(live.transport().loop.has_value());
    CHECK(live.transport().loop->startFrame == frameLoop.startFrame);
    CHECK(live.transport().loop->endFrame == frameLoop.endFrame);
    CHECK(live.transport().loop->mode == frameLoop.mode);

    REQUIRE(live.clear_loop());
    REQUIRE(waitForLatest(live, "p3-frame-r1", 48'000));
    CHECK_FALSE(live.transport().loop.has_value());
}
