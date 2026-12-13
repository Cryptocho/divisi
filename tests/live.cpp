#include <divisi/live.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

namespace {
using namespace divisi;

constexpr std::uint32_t kBlock = 128;
constexpr std::uint32_t kMaxFrames = 512;

[[nodiscard]] Project makeLiveProject(double level) {
    Project project;
    project.id = "live.test.project";
    project.name = "Live runtime focused test";
    project.sampleRate = 48'000;
    project.tempoMap = {{MusicalTime{0, 1}, 120.0, {}}};

    Track master;
    master.id = "live.master";
    master.name = "Master";
    master.kind = TrackKind::master;
    master.order = 100;

    Track voice;
    voice.id = "live.voice";
    voice.name = "Voice";
    voice.kind = TrackKind::instrument;
    voice.order = 0;
    voice.outputId = master.id;
    voice.deviceIds = {"live.synth", "live.env", "live.filter"};
    project.tracks = {master, voice};

    Device synth;
    synth.id = "live.synth";
    synth.kind = "synth";
    synth.seed = 123;
    synth.parameters = {{"level", level}, {"unison", 1.0}, {"detune_cents", 0.0},
                        {"stereo_width", 0.0}, {"attack_ms", 0.0}, {"decay_ms", 0.0},
                        {"sustain", 1.0}, {"release_ms", 0.0}, {"sub_level", 0.0},
                        {"oscillator2_level", 0.0}, {"waveform", 4.0}};

    Device envelope;
    envelope.id = "live.env";
    envelope.kind = "envelope";
    envelope.parameters = {{"attack_ms", 2.0}, {"release_ms", 150.0}};
    Device filter;
    filter.id = "live.filter";
    filter.kind = "filter";
    filter.parameters = {{"cutoff", 12'000.0}, {"depth_octaves", 0.0}};
    project.devices = {synth, envelope, filter};
    project.modulations.push_back({"live.modulation", envelope.id,
                                   {filter.id, "cutoff"}, -3.0, false, "octaves", {}});

    Pattern pattern;
    pattern.id = "live.pattern";
    pattern.name = "held note";
    pattern.loopDuration = MusicalTime{8, 1};
    Note note;
    note.id = "live.note";
    note.start = MusicalTime{0, 1};
    note.length = MusicalTime{8, 1};
    note.pitch = 60;
    note.velocity = 1.0;
    pattern.notes.push_back(std::move(note));
    project.patterns.push_back(std::move(pattern));

    Clip clip;
    clip.id = "live.clip";
    clip.trackId = voice.id;
    clip.length = MusicalTime{8, 1};
    clip.patternId = "live.pattern";
    project.clips.push_back(std::move(clip));
    return project;
}

[[nodiscard]] bool processBlock(LiveRuntime& live, std::array<float, kBlock>& left,
                                std::array<float, kBlock>& right) {
    return live.process(left.data(), right.data(), kBlock, 48'000);
}

[[nodiscard]] bool waitForActive(LiveRuntime& live, std::uint64_t request,
                                 std::string_view revision, bool runAudio = true) {
    std::array<float, kBlock> left{};
    std::array<float, kBlock> right{};
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    do {
        if (runAudio) (void)processBlock(live, left, right);
        const LiveGraphStatus status = live.graph_status();
        if (status.activeRequest == request && status.activeRevision == revision) return true;
        std::this_thread::yield();
    } while (std::chrono::steady_clock::now() < deadline);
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

[[nodiscard]] LiveCommittedSnapshot snapshot(Project project, std::string revision) {
    auto immutable = std::make_shared<const Project>(std::move(project));
    LiveCommittedSnapshot result;
    result.project = std::move(immutable);
    result.branch = "main";
    result.revision = std::move(revision);
    result.compileOptions.engine.sampleRate = 48'000.0;
    result.compileOptions.engine.maxFrames = kMaxFrames;
    return result;
}

} // namespace

TEST_CASE("A08: stale Agent parameter bounce is rejected after direct manual takeover") {
    LiveRuntime live;
    REQUIRE(live.publish_committed_snapshot(snapshot(makeLiveProject(1.0), "r1")));
    CHECK(waitForActive(live, live.graph_status().request, "r1"));

    REQUIRE(live.play());
    const std::uint64_t playRequest = live.graph_status().request;
    CHECK(waitForActive(live, playRequest, "r1"));
    REQUIRE(live.transport().state == LiveTransportSnapshot::State::playing);

    const LiveParameterTarget target{"main", ParameterAddress{"live.synth", "level"}};
    LiveParameterGesture stale{target, 0, 0.9, live.transport().monotonicFrame + 256};
    REQUIRE(live.submit_agent_parameter(stale));

    REQUIRE(live.invalidate_agent_target(target, 1));
    LiveParameterGesture begin{target, 1, 0.25};
    REQUIRE(live.parameter_gesture_begin(begin));
    CHECK_FALSE(live.parameter_gesture_change({target, 1, 3.0}));

    std::array<float, kBlock> left{};
    std::array<float, kBlock> right{};
    for (int block = 0; block < 5; ++block) CHECK(processBlock(live, left, right));

    const auto parameters = live.parameter_snapshots();
    const auto parameter = std::find_if(parameters.begin(), parameters.end(), [&](const auto& item) {
        return item.target.address == target.address && item.target.branch == target.branch;
    });
    REQUIRE(parameter != parameters.end());
    CHECK(parameter->generation == 1);
    CHECK(parameter->manualGestureActive);
    CHECK(parameter->effectiveValue == doctest::Approx(0.25).epsilon(1e-5));
    CHECK(live.stats().rejectedAgentEvents >= 1);
}

TEST_CASE("A08: candidate graph stays isolated until block-boundary adoption") {
    LiveRuntime live;
    REQUIRE(live.publish_committed_snapshot(snapshot(makeLiveProject(1.0), "r1")));
    CHECK(waitForActive(live, live.graph_status().request, "r1"));
    REQUIRE(live.play());
    const std::uint64_t playRequest = live.graph_status().request;
    CHECK(waitForActive(live, playRequest, "r1"));

    std::array<float, kBlock> left{};
    std::array<float, kBlock> right{};
    REQUIRE(processBlock(live, left, right));
    CHECK(std::any_of(left.begin(), left.end(), [](float value) { return std::abs(value) > 1.0e-6F; }));

    Project candidate = makeLiveProject(1.0);
    Track* candidateVoice = findTrack(candidate, "live.voice");
    REQUIRE(candidateVoice != nullptr);
    candidateVoice->muted = true;
    REQUIRE(live.publish_committed_snapshot(snapshot(std::move(candidate), "r2")));
    const std::uint64_t candidateRequest = live.graph_status().request;
    CHECK(waitForCompile(live));

    // Compilation and pre-roll happen off-thread. The candidate is prepared but the
    // playing graph remains authoritative until its scheduled audio block boundary.
    REQUIRE(processBlock(live, left, right));
    CHECK(live.graph_status().activeRevision == "r1");
    CHECK(std::any_of(left.begin(), left.end(), [](float value) { return std::abs(value) > 1.0e-6F; }));
    const auto tap = live.tap_snapshot("live.voice");
    REQUIRE(tap.has_value());
    CHECK(tap->samples.size() == kBlock);
    const auto meters = live.track_meters();
    const auto meter = std::find_if(meters.begin(), meters.end(), [](const auto& item) {
        return item.trackId == "live.voice";
    });
    REQUIRE(meter != meters.end());
    CHECK(meter->peakLeft > 0.0F);
    const auto readouts = live.parameter_snapshots();
    const auto cutoff = std::find_if(readouts.begin(), readouts.end(), [](const auto& item) {
        return item.target.address.deviceId == "live.filter" && item.target.address.key == "cutoff";
    });
    REQUIRE(cutoff != readouts.end());
    REQUIRE(cutoff->modulationSources.size() == 1);
    CHECK(cutoff->modulationSources.front().sourceDeviceId == "live.env");
    CHECK(std::isfinite(cutoff->modulationSources.front().value));

    CHECK(waitForActive(live, candidateRequest, "r2"));
    REQUIRE(processBlock(live, left, right));
    CHECK(std::all_of(left.begin(), left.end(), [](float value) { return value == 0.0F; }));
    CHECK(live.transport().state == LiveTransportSnapshot::State::playing);
    CHECK(live.stats().graphAdoptions >= 2);
}
TEST_CASE("parameter-only committed snapshots update changed base without rebuilding or interrupting another gesture") {
    LiveRuntime live;
    REQUIRE(live.publish_committed_snapshot(snapshot(makeLiveProject(1.0), "r1")));
    CHECK(waitForActive(live, live.graph_status().request, "r1"));
    REQUIRE(live.play());
    const std::uint64_t playRequest = live.graph_status().request;
    CHECK(waitForActive(live, playRequest, "r1"));

    const std::uint64_t adoptions = live.stats().graphAdoptions;
    const LiveParameterTarget cutoffTarget{"main", ParameterAddress{"live.filter", "cutoff"}};
    REQUIRE(live.invalidate_agent_target(cutoffTarget, 1));
    REQUIRE(live.parameter_gesture_begin({cutoffTarget, 1, 12'000.0}));
    std::array<float, kBlock> left{};
    std::array<float, kBlock> right{};
    REQUIRE(processBlock(live, left, right));
    const std::uint64_t beforeFrame = live.transport().timelineFrame;

    REQUIRE(live.publish_committed_snapshot(snapshot(makeLiveProject(0.5), "r2")));
    const std::uint64_t request = live.graph_status().request;
    CHECK(waitForCompile(live));
    CHECK(waitForActive(live, request, "r2"));
    CHECK(live.stats().graphAdoptions == adoptions);
    CHECK(live.transport().timelineFrame >= beforeFrame);

    const auto parameters = live.parameter_snapshots();
    const auto level = std::find_if(parameters.begin(), parameters.end(), [](const auto& item) {
        return item.target.address.deviceId == "live.synth" && item.target.address.key == "level";
    });
    REQUIRE(level != parameters.end());
    CHECK(level->baseValue == doctest::Approx(0.5).epsilon(1e-5));
    const auto cutoff = std::find_if(parameters.begin(), parameters.end(), [&](const auto& item) {
        return item.target.branch == cutoffTarget.branch &&
               item.target.address.deviceId == cutoffTarget.address.deviceId &&
               item.target.address.key == cutoffTarget.address.key;
    });
    REQUIRE(cutoff != parameters.end());
    CHECK(cutoff->manualGestureActive);
    CHECK(cutoff->generation == 1);
}

TEST_CASE("late structural edit catches up off-thread without rewinding live timeline") {
    LiveRuntime live;
    REQUIRE(live.publish_committed_snapshot(snapshot(makeLiveProject(1.0), "r1")));
    CHECK(waitForActive(live, live.graph_status().request, "r1"));
    REQUIRE(live.play());
    const std::uint64_t playRequest = live.graph_status().request;
    CHECK(waitForActive(live, playRequest, "r1"));

    std::array<float, kBlock> left{};
    std::array<float, kBlock> right{};
    for (int i = 0; i < 375; ++i) {
        REQUIRE(processBlock(live, left, right));
        std::this_thread::sleep_for(std::chrono::microseconds(2700));
    }
    REQUIRE(live.transport().timelineFrame >= 40'000);

    Project candidate = makeLiveProject(1.0);
    Track* voice = findTrack(candidate, "live.voice");
    REQUIRE(voice != nullptr);
    voice->muted = true;
    REQUIRE(live.publish_committed_snapshot(snapshot(std::move(candidate), "late-r2")));
    const std::uint64_t candidateRequest = live.graph_status().request;

    std::uint64_t previousFrame = live.transport().timelineFrame;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    bool adopted = false;
    while (std::chrono::steady_clock::now() < deadline) {
        REQUIRE(processBlock(live, left, right));
        const std::uint64_t frame = live.transport().timelineFrame;
        CHECK(frame >= previousFrame);
        CHECK(frame - previousFrame <= kBlock * 2U);
        previousFrame = frame;
        const auto status = live.graph_status();
        if (status.activeRequest == candidateRequest && status.activeRevision == "late-r2") {
            adopted = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::microseconds(2700));
    }
    CHECK(adopted);
    CHECK(live.transport().state == LiveTransportSnapshot::State::playing);
}
TEST_CASE("manual gesture cancel releases override back to active automation") {
    Project project = makeLiveProject(1.0);
    Automation automation;
    automation.id = "live.cutoff.automation";
    automation.target = {"live.filter", "cutoff"};
    automation.interpolation = "linear";
    automation.points = {{MusicalTime{0, 1}, 4'000.0, {}},
                         {MusicalTime{8, 1}, 4'000.0, {}}};
    project.automation.push_back(std::move(automation));

    LiveRuntime live;
    REQUIRE(live.publish_committed_snapshot(snapshot(std::move(project), "cancel-r1")));
    CHECK(waitForActive(live, live.graph_status().request, "cancel-r1"));
    REQUIRE(live.play());
    const std::uint64_t playRequest = live.graph_status().request;
    CHECK(waitForActive(live, playRequest, "cancel-r1"));

    const LiveParameterTarget target{"main", ParameterAddress{"live.filter", "cutoff"}};
    REQUIRE(live.invalidate_agent_target(target, 1));
    REQUIRE(live.parameter_gesture_begin({target, 1, 15'000.0}));
    std::array<float, kBlock> left{};
    std::array<float, kBlock> right{};
    REQUIRE(processBlock(live, left, right));
    const auto during = live.parameter_snapshots();
    const auto duringCutoff = std::find_if(during.begin(), during.end(), [&](const auto& item) {
        return item.target.branch == target.branch &&
               item.target.address.deviceId == target.address.deviceId &&
               item.target.address.key == target.address.key;
    });
    REQUIRE(duringCutoff != during.end());
    CHECK(duringCutoff->baseValue == doctest::Approx(15'000.0).epsilon(1e-5));

    REQUIRE(live.parameter_gesture_cancel({target, 1, 4'000.0}));
    REQUIRE(processBlock(live, left, right));
    const auto after = live.parameter_snapshots();
    const auto afterCutoff = std::find_if(after.begin(), after.end(), [&](const auto& item) {
        return item.target.branch == target.branch &&
               item.target.address.deviceId == target.address.deviceId &&
               item.target.address.key == target.address.key;
    });
    REQUIRE(afterCutoff != after.end());
    CHECK_FALSE(afterCutoff->manualGestureActive);
    CHECK(afterCutoff->baseValue == doctest::Approx(4'000.0).epsilon(1e-5));
}
TEST_CASE("prepared seek play, pause resume, and stop restart preserve transport anchors") {
    LiveRuntime live;
    REQUIRE(live.publish_committed_snapshot(snapshot(makeLiveProject(1.0), "transport-r1")));
    CHECK(waitForActive(live, live.graph_status().request, "transport-r1"));

    const LoopRegion loop{512, 2'048};
    REQUIRE(live.set_loop(loop));
    CHECK(waitForActive(live, live.graph_status().request, "transport-r1"));
    REQUIRE(live.seek(768));
    const std::uint64_t seekRequest = live.graph_status().request;
    CHECK(waitForActive(live, seekRequest, "transport-r1"));
    CHECK(live.transport().state == LiveTransportSnapshot::State::stopped);
    CHECK(live.transport().timelineFrame == 768);

    const std::uint64_t adoptionsBeforePlay = live.stats().graphAdoptions;
    std::array<float, kBlock> left{};
    std::array<float, kBlock> right{};
    REQUIRE(live.play());
    CHECK(processBlock(live, left, right));
    CHECK(live.transport().state == LiveTransportSnapshot::State::playing);
    CHECK(live.transport().timelineFrame == 768 + kBlock);
    CHECK(live.graph_status().request == seekRequest);
    CHECK(live.stats().graphAdoptions == adoptionsBeforePlay);

    REQUIRE(live.pause());
    CHECK(processBlock(live, left, right));
    CHECK(live.transport().state == LiveTransportSnapshot::State::paused);
    CHECK(live.transport().timelineFrame == 768 + kBlock);
    REQUIRE(live.play());
    CHECK(processBlock(live, left, right));
    CHECK(live.transport().state == LiveTransportSnapshot::State::playing);
    CHECK(live.transport().timelineFrame == 768 + 2U * kBlock);
    CHECK(live.stats().graphAdoptions == adoptionsBeforePlay);

    REQUIRE(live.stop(false));
    // A restart can be requested before the audio thread has consumed Stop.
    // It must still prepare the loop-start anchor and not resume the old timeline.
    REQUIRE(live.play());
    const std::uint64_t restartRequest = live.graph_status().request;
    CHECK(restartRequest != seekRequest);
    CHECK(waitForActive(live, restartRequest, "transport-r1"));
    CHECK(live.transport().state == LiveTransportSnapshot::State::playing);
    CHECK(live.transport().timelineFrame == loop.startFrame + kBlock);
}


TEST_CASE("published asset owner remains alive with active Live graph") {
    std::weak_ptr<int> ownerLifetime;
    {
        LiveRuntime live;
        auto owner = std::make_shared<int>(42);
        ownerLifetime = owner;
        LiveCommittedSnapshot committed = snapshot(makeLiveProject(1.0), "owned-r1");
        committed.compileOptions.assetOwner = owner;
        REQUIRE(live.publish_committed_snapshot(std::move(committed)));
        owner.reset();
        CHECK(waitForActive(live, live.graph_status().request, "owned-r1"));
        CHECK_FALSE(ownerLifetime.expired());
    }
    CHECK(ownerLifetime.expired());
}
