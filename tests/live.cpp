#include <divisi/live.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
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

template <std::size_t Capacity>
[[nodiscard]] bool processFrames(LiveRuntime& live, std::array<float, Capacity>& left,
                                 std::array<float, Capacity>& right, std::uint32_t frames) {
    return frames <= Capacity && live.process(left.data(), right.data(), frames, 48'000);
}

template <std::size_t Frames>
[[nodiscard]] bool processBlock(LiveRuntime& live, std::array<float, Frames>& left,
                                std::array<float, Frames>& right) {
    return processFrames(live, left, right, static_cast<std::uint32_t>(Frames));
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

[[nodiscard]] bool waitForActiveRealtime(LiveRuntime& live, std::uint64_t request,
                                         std::string_view revision) {
    std::array<float, kBlock> left{};
    std::array<float, kBlock> right{};
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    do {
        if (!processBlock(live, left, right)) return false;
        const LiveGraphStatus status = live.graph_status();
        if (status.activeRequest == request && status.activeRevision == revision) return true;
        std::this_thread::sleep_for(std::chrono::microseconds(2'667));
    } while (std::chrono::steady_clock::now() < deadline);
    return false;
}

[[nodiscard]] bool waitForLatestActiveRealtime(LiveRuntime& live,
                                               std::string_view revision) {
    std::array<float, kBlock> left{};
    std::array<float, kBlock> right{};
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    do {
        const LiveGraphStatus status = live.graph_status();
        if (status.activeRevision == revision && status.activeRequest == status.request)
            return true;
        if (!processBlock(live, left, right)) return false;
        std::this_thread::sleep_for(std::chrono::microseconds(2'667));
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

[[nodiscard]] MidiInputEvent midiInput(std::uint32_t sourceSlot, std::uint32_t cycleStart,
                                       std::uint32_t frameOffset, std::uint64_t sequence,
                                       MidiInputKind kind, std::uint8_t channel = 0,
                                       std::uint8_t data1 = 0, std::uint8_t data2 = 0,
                                       std::uint32_t sourceClock = 1) {
    MidiInputEvent event;
    event.cycleStartFrame = cycleStart;
    event.sourceFrame = static_cast<std::uint64_t>(cycleStart) + frameOffset;
    event.sourceSequence = sequence;
    event.frameOffset = frameOffset;
    event.sourceSampleRate = 48'000;
    event.sourceClockId = sourceClock;
    event.sourceSlot = sourceSlot;
    event.kind = kind;
    event.channel = channel;
    event.data1 = data1;
    event.data2 = data2;
    return event;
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

TEST_CASE("live parameter writability does not require MIDI performance eligibility") {
    Project project = makeLiveProject(1.0);
    Track* master = findTrack(project, "live.master");
    REQUIRE(master != nullptr);
    Device gain;
    gain.id = "live.master.gain";
    gain.kind = "gain";
    gain.parameters = {{"gain_db", 0.0}};
    master->deviceIds.push_back(gain.id);
    project.devices.push_back(std::move(gain));

    LiveRuntime live;
    LiveRuntime reference;
    REQUIRE(live.publish_committed_snapshot(snapshot(project, "master-gain-r1")));
    REQUIRE(reference.publish_committed_snapshot(snapshot(project, "master-gain-r1")));
    REQUIRE(waitForActive(live, live.graph_status().request, "master-gain-r1"));
    REQUIRE(waitForActive(reference, reference.graph_status().request, "master-gain-r1"));
    REQUIRE(live.play());
    REQUIRE(reference.play());

    std::array<float, kBlock> left{}, right{}, referenceLeft{}, referenceRight{};
    const auto renderPair = [&]() {
        const bool liveRendered = processBlock(live, left, right);
        const bool referenceRendered = processBlock(
            reference, referenceLeft, referenceRight);
        CHECK(liveRendered);
        CHECK(referenceRendered);
        float livePeak = 0.0F;
        float referencePeak = 0.0F;
        for (std::size_t i = 0; i < left.size(); ++i) {
            livePeak = std::max({livePeak, std::abs(left[i]), std::abs(right[i])});
            referencePeak = std::max({referencePeak, std::abs(referenceLeft[i]),
                                      std::abs(referenceRight[i])});
        }
        return std::pair{livePeak, referencePeak};
    };
    std::pair<float, float> peaks{};
    for (int block = 0; block < 8; ++block) peaks = renderPair();
    REQUIRE(peaks.second > 1.0e-6F);
    CHECK(peaks.first / peaks.second == doctest::Approx(1.0).epsilon(0.02));

    const LiveParameterTarget target{"main", ParameterAddress{"live.master.gain", "gain_db"}};
    constexpr std::uint64_t previewGeneration = 1;
    REQUIRE(live.invalidate_agent_target(target, previewGeneration));
    REQUIRE(live.parameter_gesture_begin({target, previewGeneration, 0.0}));
    REQUIRE(live.parameter_gesture_change({target, previewGeneration, -12.0}));
    for (int block = 0; block < 12; ++block) peaks = renderPair();
    CHECK(peaks.first / peaks.second ==
          doctest::Approx(std::pow(10.0, -12.0 / 20.0)).epsilon(0.05));

    auto parameters = live.parameter_snapshots();
    auto gainParameter = std::find_if(parameters.begin(), parameters.end(),
        [&](const auto& item) { return item.target.address == target.address; });
    REQUIRE(gainParameter != parameters.end());
    CHECK(gainParameter->manualGestureActive);
    CHECK(gainParameter->effectiveValue == doctest::Approx(-12.0).epsilon(1e-5));

    REQUIRE(live.parameter_gesture_end({target, previewGeneration, -12.0}));
    for (int block = 0; block < 12; ++block) peaks = renderPair();
    CHECK(peaks.first / peaks.second == doctest::Approx(1.0).epsilon(0.02));
    parameters = live.parameter_snapshots();
    gainParameter = std::find_if(parameters.begin(), parameters.end(),
        [&](const auto& item) { return item.target.address == target.address; });
    REQUIRE(gainParameter != parameters.end());
    CHECK_FALSE(gainParameter->manualGestureActive);
    CHECK(gainParameter->baseValue == doctest::Approx(0.0).epsilon(1e-5));
    CHECK(gainParameter->effectiveValue == doctest::Approx(0.0).epsilon(1e-5));

    constexpr std::uint64_t commitGeneration = 2;
    REQUIRE(live.invalidate_agent_target(target, commitGeneration));
    REQUIRE(live.parameter_gesture_begin({target, commitGeneration, 0.0}));
    REQUIRE(live.parameter_gesture_change({target, commitGeneration, -12.0}));
    peaks = renderPair();
    Project committed = project;
    Device* committedGain = findDevice(committed, "live.master.gain");
    REQUIRE(committedGain != nullptr);
    committedGain->parameters["gain_db"] = -6.0;
    REQUIRE(live.publish_committed_snapshot(
        snapshot(std::move(committed), "master-gain-r2")));
    const std::uint64_t request = live.graph_status().request;
    REQUIRE(waitForCompile(live));
    REQUIRE(live.parameter_gesture_end_committed(
        {target, commitGeneration, -6.0}));
    REQUIRE(waitForActive(live, request, "master-gain-r2"));

    parameters = live.parameter_snapshots();
    gainParameter = std::find_if(parameters.begin(), parameters.end(),
        [&](const auto& item) { return item.target.address == target.address; });
    REQUIRE(gainParameter != parameters.end());
    CHECK_FALSE(gainParameter->manualGestureActive);
    CHECK(gainParameter->baseValue == doctest::Approx(-6.0).epsilon(1e-5));
    CHECK(gainParameter->effectiveValue == doctest::Approx(-6.0).epsilon(1e-5));
}

TEST_CASE("physical graph adoption invalidates snapshots for taps removed from the graph") {
    LiveRuntime live;
    REQUIRE(live.publish_committed_snapshot(snapshot(makeLiveProject(1.0), "tap-remove-r1")));
    REQUIRE(waitForActive(live, live.graph_status().request, "tap-remove-r1"));
    REQUIRE(live.play());
    REQUIRE(waitForActive(live, live.graph_status().request, "tap-remove-r1"));

    std::array<float, kBlock> left{};
    std::array<float, kBlock> right{};
    REQUIRE(processBlock(live, left, right));
    const auto oldTap = live.tap_snapshot("live.filter");
    REQUIRE(oldTap.has_value());
    CHECK(std::any_of(oldTap->samples.begin(), oldTap->samples.end(),
                      [](Stereo sample) {
                          return std::abs(sample.l) > 1.0e-6F ||
                                 std::abs(sample.r) > 1.0e-6F;
                      }));

    const std::uint64_t physicalAdoptions = live.stats().graphAdoptions;
    Project logicalUpdate = makeLiveProject(1.0);
    Device* synth = findDevice(logicalUpdate, "live.synth");
    REQUIRE(synth != nullptr);
    synth->parameters["level"] = 0.75;
    REQUIRE(live.publish_committed_snapshot(
        snapshot(std::move(logicalUpdate), "tap-remove-logical-r2")));
    const std::uint64_t logicalRequest = live.graph_status().request;
    REQUIRE(waitForActive(live, logicalRequest, "tap-remove-logical-r2"));
    CHECK(live.stats().graphAdoptions == physicalAdoptions);
    CHECK(live.tap_snapshot("live.filter").has_value());

    Project next = makeLiveProject(1.0);
    Track* voice = findTrack(next, "live.voice");
    REQUIRE(voice != nullptr);
    voice->deviceIds.erase(std::remove(voice->deviceIds.begin(), voice->deviceIds.end(),
                                       "live.filter"), voice->deviceIds.end());
    next.devices.erase(std::remove_if(next.devices.begin(), next.devices.end(),
        [](const Device& device) { return device.id == "live.filter"; }), next.devices.end());
    next.modulations.clear();
    REQUIRE(live.publish_committed_snapshot(snapshot(std::move(next), "tap-remove-r3")));
    const std::uint64_t request = live.graph_status().request;
    REQUIRE(waitForActive(live, request, "tap-remove-r3"));
    CHECK_FALSE(live.tap_snapshot("live.filter").has_value());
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

TEST_CASE("logical no-op and value commits retain a physical graph source for later structural adoption") {
    const auto makeProject = [] {
        Project project = makeLiveProject(1.0);
        project.clips.clear();
        project.patterns.clear();
        project.modulations.clear();
        return project;
    };
    const auto privateSnapshot = [](Project project, std::string revision) {
        LiveCommittedSnapshot result = snapshot(std::move(project), std::move(revision));
        result.branch = "private";
        return result;
    };
    LiveRuntime live;
    REQUIRE(live.publish_committed_snapshot(
        privateSnapshot(makeProject(), "logical-r1")));
    const std::uint64_t initialRequest = live.graph_status().request;
    REQUIRE(waitForActive(live, initialRequest, "logical-r1"));
    const auto initialParameters = live.parameter_snapshots();
    const auto initialCutoff = std::find_if(
        initialParameters.begin(), initialParameters.end(), [](const auto& item) {
            return item.target.branch == "private" &&
                   item.target.address.deviceId == "live.filter" &&
                   item.target.address.key == "cutoff";
        });
    REQUIRE(initialCutoff != initialParameters.end());
    CHECK(initialCutoff->baseValue == doctest::Approx(12'000.0).epsilon(1e-5));
    CHECK(initialCutoff->baseValue != doctest::Approx(9'600.0).epsilon(1e-5));
    const std::uint64_t initialAdoptions = live.stats().graphAdoptions;
    REQUIRE(live.play());
    for (int block = 0; block < 8 &&
         live.transport().state != LiveTransportSnapshot::State::playing; ++block) {
        std::array<float, kBlock> left{};
        std::array<float, kBlock> right{};
        REQUIRE(processBlock(live, left, right));
    }
    REQUIRE(live.transport().state == LiveTransportSnapshot::State::playing);
    REQUIRE(live.pause());
    for (int block = 0; block < 8 &&
         live.transport().state != LiveTransportSnapshot::State::paused; ++block) {
        std::array<float, kBlock> left{};
        std::array<float, kBlock> right{};
        REQUIRE(processBlock(live, left, right));
    }
    REQUIRE(live.transport().state == LiveTransportSnapshot::State::paused);
    const std::uint64_t pausedTimeline = live.transport().timelineFrame;
    REQUIRE(pausedTimeline > 0);

    REQUIRE(live.publish_committed_snapshot(
        privateSnapshot(makeProject(), "logical-r2-noop")));
    const std::uint64_t noOpRequest = live.graph_status().request;
    REQUIRE(noOpRequest > initialRequest);
    REQUIRE(waitForActive(live, noOpRequest, "logical-r2-noop"));
    CHECK(live.stats().graphAdoptions == initialAdoptions);
    CHECK(live.transport().state == LiveTransportSnapshot::State::paused);
    CHECK(live.transport().timelineFrame == pausedTimeline);

    Project valueUpdate = makeProject();
    Device* filter = findDevice(valueUpdate, "live.filter");
    REQUIRE(filter != nullptr);
    filter->parameters["cutoff"] = 9'600.0;
    REQUIRE(live.publish_committed_snapshot(
        privateSnapshot(valueUpdate, "logical-r3-value")));
    const std::uint64_t valueRequest = live.graph_status().request;
    REQUIRE(valueRequest > noOpRequest);
    REQUIRE(waitForActive(live, valueRequest, "logical-r3-value"));
    CHECK(live.stats().graphAdoptions == initialAdoptions);
    CHECK(live.transport().state == LiveTransportSnapshot::State::paused);
    CHECK(live.transport().timelineFrame == pausedTimeline);
    const auto valueParameters = live.parameter_snapshots();
    const auto valueCutoff = std::find_if(
        valueParameters.begin(), valueParameters.end(), [](const auto& item) {
            return item.target.branch == "private" &&
                   item.target.address.deviceId == "live.filter" &&
                   item.target.address.key == "cutoff";
        });
    REQUIRE(valueCutoff != valueParameters.end());
    CHECK(valueCutoff->baseValue == doctest::Approx(9'600.0).epsilon(1e-5));

    Project structuralUpdate = valueUpdate;
    Device* originalSynth = findDevice(structuralUpdate, "live.synth");
    REQUIRE(originalSynth != nullptr);
    Device otherSynth = *originalSynth;
    otherSynth.id = "logical.unrelated.synth";
    Track otherTrack;
    otherTrack.id = "logical.unrelated.track";
    otherTrack.name = "Unrelated";
    otherTrack.kind = TrackKind::instrument;
    otherTrack.order = 1;
    otherTrack.outputId = "live.master";
    otherTrack.deviceIds = {otherSynth.id};
    structuralUpdate.tracks.push_back(std::move(otherTrack));
    structuralUpdate.devices.push_back(std::move(otherSynth));
    REQUIRE(live.publish_committed_snapshot(
        privateSnapshot(std::move(structuralUpdate), "logical-r4-structural")));
    const std::uint64_t structuralRequest = live.graph_status().request;
    REQUIRE(structuralRequest > valueRequest);
    CHECK(waitForCompile(live));

    bool adopted = false;
    bool requestStable = true;
    bool pausedStable = true;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (!adopted && std::chrono::steady_clock::now() < deadline) {
        std::array<float, kBlock> left{};
        std::array<float, kBlock> right{};
        REQUIRE(processBlock(live, left, right));
        const LiveTransportSnapshot transport = live.transport();
        const LiveGraphStatus status = live.graph_status();
        requestStable = requestStable && status.request == structuralRequest;
        pausedStable = pausedStable &&
            transport.state == LiveTransportSnapshot::State::paused &&
            transport.timelineFrame == pausedTimeline;
        adopted = status.activeRequest == structuralRequest &&
            status.activeRevision == "logical-r4-structural";
        if (!adopted) std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
    CHECK(adopted);
    CHECK(requestStable);
    CHECK(pausedStable);
    CHECK(live.stats().graphAdoptions == initialAdoptions + 1U);
    const LiveGraphStatus finalStatus = live.graph_status();
    CHECK(finalStatus.activeBranch == "private");
    CHECK(finalStatus.activeRevision == "logical-r4-structural");
    const auto finalParameters = live.parameter_snapshots();
    const auto finalCutoff = std::find_if(
        finalParameters.begin(), finalParameters.end(), [](const auto& item) {
            return item.target.branch == "private" &&
                   item.target.address.deviceId == "live.filter" &&
                   item.target.address.key == "cutoff";
        });
    REQUIRE(finalCutoff != finalParameters.end());
    CHECK(finalCutoff->baseValue == doctest::Approx(9'600.0).epsilon(1e-5));
}

TEST_CASE("playing transport adopts structural graph after logical parameter update without rewind") {
    const auto makeProject = [] {
        Project project = makeLiveProject(1.0);
        project.clips.clear();
        project.patterns.clear();
        project.modulations.clear();
        return project;
    };
    const auto privateSnapshot = [](Project project, std::string revision) {
        LiveCommittedSnapshot result = snapshot(std::move(project), std::move(revision));
        result.branch = "private";
        return result;
    };
    LiveRuntime live;
    REQUIRE(live.publish_committed_snapshot(
        privateSnapshot(makeProject(), "playing-r1")));
    const std::uint64_t initialRequest = live.graph_status().request;
    REQUIRE(waitForActive(live, initialRequest, "playing-r1"));
    const std::uint64_t initialAdoptions = live.stats().graphAdoptions;
    std::array<float, kBlock> left{};
    std::array<float, kBlock> right{};
    REQUIRE(live.play());
    for (int block = 0; block < 8 &&
         live.transport().state != LiveTransportSnapshot::State::playing; ++block)
        REQUIRE(processBlock(live, left, right));
    REQUIRE(live.transport().state == LiveTransportSnapshot::State::playing);
    std::uint64_t previousFrame = live.transport().timelineFrame;
    REQUIRE(previousFrame > 0);

    Project valueUpdate = makeProject();
    Device* filter = findDevice(valueUpdate, "live.filter");
    REQUIRE(filter != nullptr);
    filter->parameters["cutoff"] = 9'600.0;
    REQUIRE(live.publish_committed_snapshot(
        privateSnapshot(valueUpdate, "playing-r2-value")));
    const std::uint64_t valueRequest = live.graph_status().request;
    bool valueCommitted = false;
    bool valueFrameStable = true;
    const auto valueDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!valueCommitted && std::chrono::steady_clock::now() < valueDeadline) {
        REQUIRE(processBlock(live, left, right));
        const std::uint64_t frame = live.transport().timelineFrame;
        valueFrameStable = valueFrameStable && frame == previousFrame + kBlock;
        previousFrame = frame;
        const LiveGraphStatus status = live.graph_status();
        valueCommitted = status.activeRequest == valueRequest &&
            status.activeRevision == "playing-r2-value";
        if (!valueCommitted) std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
    CHECK(valueCommitted);
    CHECK(valueFrameStable);
    CHECK(live.stats().graphAdoptions == initialAdoptions);
    CHECK(live.transport().state == LiveTransportSnapshot::State::playing);
    const auto valueParameters = live.parameter_snapshots();
    const auto valueCutoff = std::find_if(
        valueParameters.begin(), valueParameters.end(), [](const auto& item) {
            return item.target.branch == "private" &&
                   item.target.address.deviceId == "live.filter" &&
                   item.target.address.key == "cutoff";
        });
    REQUIRE(valueCutoff != valueParameters.end());
    CHECK(valueCutoff->baseValue == doctest::Approx(9'600.0).epsilon(1e-5));

    Project structuralUpdate = valueUpdate;
    Device* originalSynth = findDevice(structuralUpdate, "live.synth");
    REQUIRE(originalSynth != nullptr);
    Device otherSynth = *originalSynth;
    otherSynth.id = "playing.unrelated.synth";
    Track otherTrack;
    otherTrack.id = "playing.unrelated.track";
    otherTrack.name = "Unrelated";
    otherTrack.kind = TrackKind::instrument;
    otherTrack.order = 1;
    otherTrack.outputId = "live.master";
    otherTrack.deviceIds = {otherSynth.id};
    structuralUpdate.tracks.push_back(std::move(otherTrack));
    structuralUpdate.devices.push_back(std::move(otherSynth));
    REQUIRE(live.publish_committed_snapshot(
        privateSnapshot(std::move(structuralUpdate), "playing-r3-structural")));
    const std::uint64_t structuralRequest = live.graph_status().request;
    REQUIRE(structuralRequest > valueRequest);
    REQUIRE(waitForCompile(live));

    bool adopted = false;
    bool requestStable = true;
    bool playingFrameStable = true;
    const auto structuralDeadline = std::chrono::steady_clock::now() +
        std::chrono::seconds(5);
    while (!adopted && std::chrono::steady_clock::now() < structuralDeadline) {
        REQUIRE(processBlock(live, left, right));
        const std::uint64_t frame = live.transport().timelineFrame;
        playingFrameStable = playingFrameStable && frame == previousFrame + kBlock;
        previousFrame = frame;
        const LiveGraphStatus status = live.graph_status();
        requestStable = requestStable && status.request == structuralRequest;
        adopted = status.activeRequest == structuralRequest &&
            status.activeRevision == "playing-r3-structural";
        if (!adopted) std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
    CHECK(adopted);
    CHECK(requestStable);
    CHECK(playingFrameStable);
    CHECK(live.stats().graphAdoptions == initialAdoptions + 1U);
    CHECK(live.transport().state == LiveTransportSnapshot::State::playing);
    const LiveGraphStatus finalStatus = live.graph_status();
    CHECK(finalStatus.activeBranch == "private");
    CHECK(finalStatus.activeRevision == "playing-r3-structural");
    const auto finalParameters = live.parameter_snapshots();
    const auto finalCutoff = std::find_if(
        finalParameters.begin(), finalParameters.end(), [](const auto& item) {
            return item.target.branch == "private" &&
                   item.target.address.deviceId == "live.filter" &&
                   item.target.address.key == "cutoff";
        });
    REQUIRE(finalCutoff != finalParameters.end());
    CHECK(finalCutoff->baseValue == doctest::Approx(9'600.0).epsilon(1e-5));
}

TEST_CASE("paused structural adoption ignores frozen main-engine release tails") {
    Project project = makeLiveProject(1.0);
    project.clips.clear();
    project.patterns.clear();
    project.modulations.clear();
    for (Device& device : project.devices)
        if (device.id == "live.synth") device.parameters["release_ms"] = 500.0;
    Track* voice = findTrack(project, "live.voice");
    REQUIRE(voice != nullptr);
    voice->deviceIds.push_back("pause-tail.limiter");
    Device limiter;
    limiter.id = "pause-tail.limiter";
    limiter.kind = "limiter";
    limiter.parameters = {{"ceiling_db", -6.0}, {"lookahead_frames", 1.0}};
    project.devices.push_back(std::move(limiter));

    LiveRuntime live;
    REQUIRE(live.publish_committed_snapshot(snapshot(project, "pause-tail-r1")));
    REQUIRE(waitForActive(live, live.graph_status().request, "pause-tail-r1"));
    REQUIRE(live.set_active_input_track("live.voice"));
    REQUIRE(live.play());
    std::array<float, kBlock> left{};
    std::array<float, kBlock> right{};
    REQUIRE(processBlock(live, left, right));

    const auto noteFrame = static_cast<std::uint32_t>(live.transport().monotonicFrame);
    REQUIRE(live.submit_midi_input(midiInput(0, noteFrame, 0, 1,
        MidiInputKind::noteOn, 2, 60, 108)));
    REQUIRE(live.submit_midi_input(midiInput(0, noteFrame, kBlock, 2,
        MidiInputKind::watermark)));
    REQUIRE(processBlock(live, left, right));
    const auto releaseFrame = static_cast<std::uint32_t>(live.transport().monotonicFrame);
    REQUIRE(live.submit_midi_input(midiInput(0, releaseFrame, 0, 3,
        MidiInputKind::noteOff, 2, 60, 0)));
    REQUIRE(live.submit_midi_input(midiInput(0, releaseFrame, kBlock, 4,
        MidiInputKind::watermark)));
    REQUIRE(processBlock(live, left, right));
    CHECK(live.stats().midiActiveNotes == 0);

    REQUIRE(live.pause());
    REQUIRE(processBlock(live, left, right));
    REQUIRE(live.transport().state == LiveTransportSnapshot::State::paused);
    const std::uint64_t pausedTimeline = live.transport().timelineFrame;

    Device extraSynth = *findDevice(project, "live.synth");
    extraSynth.id = "pause-tail.extra.synth";
    Track extra;
    extra.id = "pause-tail.extra.track";
    extra.name = "Unrelated";
    extra.kind = TrackKind::instrument;
    extra.order = 1;
    extra.outputId = "live.master";
    extra.deviceIds = {extraSynth.id};
    project.tracks.push_back(std::move(extra));
    project.devices.push_back(std::move(extraSynth));
    REQUIRE(live.publish_committed_snapshot(
        snapshot(std::move(project), "pause-tail-r2")));
    const std::uint64_t request = live.graph_status().request;
    REQUIRE(waitForCompile(live));
    CHECK(waitForActive(live, request, "pause-tail-r2"));
    CHECK(live.transport().state == LiveTransportSnapshot::State::paused);
    CHECK(live.transport().timelineFrame == pausedTimeline);
}

TEST_CASE("live CC120 canonical forms clear scoped input and pedal state without pause replay") {
    Project project = makeLiveProject(1.0);
    project.clips.clear();
    project.patterns.clear();
    project.modulations.clear();
    LiveRuntime live;
    REQUIRE(live.publish_committed_snapshot(snapshot(std::move(project), "live-cc120-r1")));
    REQUIRE(waitForActive(live, live.graph_status().request, "live-cc120-r1"));
    REQUIRE(live.set_active_input_track("live.voice"));
    REQUIRE(live.set_midi_monitor_enabled(true));
    REQUIRE(live.play());
    std::array<float, kBlock> left{};
    std::array<float, kBlock> right{};
    REQUIRE(processBlock(live, left, right));

    const auto sendAndProcess = [&](std::uint32_t sourceSlot, std::uint64_t sequence,
                                   MidiInputKind kind, std::uint8_t pitch,
                                   std::uint8_t velocity) {
        const auto frame = static_cast<std::uint32_t>(live.transport().monotonicFrame);
        return live.submit_midi_input(midiInput(sourceSlot, frame, 0, sequence,
                   kind, 2, pitch, velocity)) &&
            live.submit_midi_input(midiInput(sourceSlot, frame, kBlock, sequence + 1U,
                   MidiInputKind::watermark)) &&
            processBlock(live, left, right);
    };
    REQUIRE(sendAndProcess(0, 1, MidiInputKind::noteOn, 60, 108));
    REQUIRE(sendAndProcess(1, 1, MidiInputKind::noteOn, 64, 108));
    REQUIRE(live.stats().midiActiveNotes == 2);
    REQUIRE(sendAndProcess(0, 3, MidiInputKind::sustain, 64, 127));

    auto frame = static_cast<std::uint32_t>(live.transport().monotonicFrame);
    REQUIRE(live.submit_midi_input(midiInput(
        0, frame, 0, 5, MidiInputKind::controlChange, 2, 120, 0)));
    REQUIRE(live.submit_midi_input(midiInput(
        0, frame, 0, 6, MidiInputKind::sustain, 2, 64, 127)));
    REQUIRE(live.submit_midi_input(midiInput(
        0, frame, kBlock, 7, MidiInputKind::watermark)));
    REQUIRE(processBlock(live, left, right));
    CHECK(live.stats().midiActiveNotes == 1); // Same-channel slot 1 survives slot 0's CC120.

    REQUIRE(live.pause());
    REQUIRE(processBlock(live, left, right));
    REQUIRE(live.transport().state == LiveTransportSnapshot::State::paused);
    REQUIRE(live.play());
    REQUIRE(processBlock(live, left, right));
    CHECK(live.stats().midiActiveNotes == 1); // Paused replay restores only the surviving source.

    REQUIRE(sendAndProcess(1, 3, MidiInputKind::noteOff, 64, 0));
    CHECK(live.stats().midiActiveNotes == 0);
    frame = static_cast<std::uint32_t>(live.transport().monotonicFrame);
    REQUIRE(live.submit_midi_input(midiInput(
        0, frame, 0, 8, MidiInputKind::controlChange, 2, 120, 0)));
    REQUIRE(live.submit_midi_input(midiInput(
        0, frame, 0, 9, MidiInputKind::sustain, 2, 64, 127)));
    REQUIRE(live.submit_midi_input(midiInput(
        0, frame, kBlock, 10, MidiInputKind::watermark)));
    REQUIRE(processBlock(live, left, right));
    REQUIRE(sendAndProcess(0, 11, MidiInputKind::noteOn, 61, 108));
    REQUIRE(sendAndProcess(0, 13, MidiInputKind::noteOff, 61, 0));
    CHECK(live.stats().midiActiveNotes == 0);
    CHECK(std::any_of(left.begin(), left.end(), [](float sample) {
        return std::abs(sample) > 1.0e-6F;
    })); // CC64 after CC120 stays ordered and sustains the subsequent note.

    REQUIRE(sendAndProcess(0, 15, MidiInputKind::allNotesOff, 120, 0));
    CHECK(live.stats().midiActiveNotes == 0);
    REQUIRE(live.pause());
    REQUIRE(processBlock(live, left, right));
    CHECK(live.transport().state == LiveTransportSnapshot::State::paused);
    REQUIRE(live.play());
    REQUIRE(processBlock(live, left, right));
    CHECK(live.stats().midiActiveNotes == 0);
    CHECK_FALSE(std::any_of(left.begin(), left.end(), [](float sample) {
        return std::abs(sample) > 1.0e-6F;
    })); // A hard-stopped note is not replayed from stale Live key bookkeeping.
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

TEST_CASE("late graph adoption aligns to a 192-frame callback with a mismatched engine capacity") {
    LiveRuntime live;
    REQUIRE(live.publish_committed_snapshot(snapshot(makeLiveProject(1.0), "q192-r1")));
    const std::uint64_t initialRequest = live.graph_status().request;
    std::array<float, 192> left{};
    std::array<float, 192> right{};
    const auto startupDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    bool started = false;
    while (std::chrono::steady_clock::now() < startupDeadline) {
        REQUIRE(processBlock(live, left, right));
        const LiveGraphStatus status = live.graph_status();
        if (status.activeRequest == initialRequest && status.activeRevision == "q192-r1") {
            started = true;
            break;
        }
        std::this_thread::yield();
    }
    REQUIRE(started);
    REQUIRE(live.play());
    for (int i = 0; i < 8 &&
         live.transport().state != LiveTransportSnapshot::State::playing; ++i)
        REQUIRE(processBlock(live, left, right));
    REQUIRE(live.transport().state == LiveTransportSnapshot::State::playing);
    for (int i = 0; i < 4; ++i) REQUIRE(processBlock(live, left, right));

    Project candidate = makeLiveProject(1.0);
    Track* voice = findTrack(candidate, "live.voice");
    REQUIRE(voice != nullptr);
    voice->muted = true;
    REQUIRE(live.publish_committed_snapshot(snapshot(std::move(candidate), "q192-r2")));
    const std::uint64_t candidateRequest = live.graph_status().request;
    REQUIRE(waitForCompile(live));
    const std::uint64_t adoptionsBefore = live.stats().graphAdoptions;
    std::uint64_t previousFrame = live.transport().timelineFrame;
    bool adopted = false;
    std::uint32_t blocks = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline && blocks < 16) {
        REQUIRE(processBlock(live, left, right));
        const std::uint64_t frame = live.transport().timelineFrame;
        CHECK(frame >= previousFrame);
        CHECK(frame - previousFrame == 192U);
        previousFrame = frame;
        ++blocks;
        const LiveGraphStatus status = live.graph_status();
        if (status.activeRequest == candidateRequest && status.activeRevision == "q192-r2") {
            adopted = true;
            break;
        }
    }
    CHECK(adopted);
    CHECK(blocks <= 6);
    CHECK(live.stats().graphAdoptions == adoptionsBefore + 1U);
}

TEST_CASE("late graph adoption stays aligned through a repeating variable callback quantum") {
    LiveRuntime live;
    REQUIRE(live.publish_committed_snapshot(snapshot(makeLiveProject(1.0), "variable-r1")));
    const std::uint64_t initialRequest = live.graph_status().request;
    const std::array<std::uint32_t, 3> quanta{64, 128, 256};
    std::size_t quantumIndex = 0;
    std::array<float, kMaxFrames> left{};
    std::array<float, kMaxFrames> right{};
    const auto processNext = [&]() {
        const std::uint32_t frames = quanta[quantumIndex % quanta.size()];
        ++quantumIndex;
        return processFrames(live, left, right, frames);
    };
    const auto startupDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    bool started = false;
    while (std::chrono::steady_clock::now() < startupDeadline) {
        REQUIRE(processNext());
        const LiveGraphStatus status = live.graph_status();
        if (status.activeRequest == initialRequest && status.activeRevision == "variable-r1") {
            started = true;
            break;
        }
        std::this_thread::yield();
    }
    REQUIRE(started);
    REQUIRE(live.play());
    for (int i = 0; i < 8 &&
         live.transport().state != LiveTransportSnapshot::State::playing; ++i)
        REQUIRE(processNext());
    REQUIRE(live.transport().state == LiveTransportSnapshot::State::playing);
    for (int i = 0; i < 24; ++i) REQUIRE(processNext());

    Project candidate = makeLiveProject(1.0);
    Track* voice = findTrack(candidate, "live.voice");
    REQUIRE(voice != nullptr);
    voice->muted = true;
    REQUIRE(live.publish_committed_snapshot(snapshot(std::move(candidate), "variable-r2")));
    const std::uint64_t candidateRequest = live.graph_status().request;
    REQUIRE(waitForCompile(live));
    const std::uint64_t adoptionsBefore = live.stats().graphAdoptions;
    std::uint64_t previousFrame = live.transport().timelineFrame;
    bool adopted = false;
    std::uint32_t blocks = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline && blocks < 20) {
        const std::uint32_t frames = quanta[quantumIndex % quanta.size()];
        REQUIRE(processNext());
        const std::uint64_t frame = live.transport().timelineFrame;
        CHECK(frame >= previousFrame);
        CHECK(frame - previousFrame == frames);
        previousFrame = frame;
        ++blocks;
        const LiveGraphStatus status = live.graph_status();
        if (status.activeRequest == candidateRequest && status.activeRevision == "variable-r2") {
            adopted = true;
            break;
        }
    }
    CHECK(adopted);
    CHECK(blocks <= 10);
    CHECK(live.stats().graphAdoptions == adoptionsBefore + 1U);
}

TEST_CASE("pause and resume parameter sync stays bounded and applies the latest manual value") {
    Project project = makeLiveProject(1.0);
    project.clips.clear();
    project.patterns.clear();
    project.modulations.clear();
    LiveRuntime live;
    REQUIRE(live.publish_committed_snapshot(snapshot(std::move(project), "sync-r1")));
    CHECK(waitForActive(live, live.graph_status().request, "sync-r1"));
    REQUIRE(live.set_midi_monitor_enabled(false));
    REQUIRE(live.play());
    const std::uint64_t playRequest = live.graph_status().request;
    CHECK(waitForActive(live, playRequest, "sync-r1"));
    REQUIRE(live.transport().state == LiveTransportSnapshot::State::playing);

    const LiveParameterTarget target{"main", ParameterAddress{"live.filter", "cutoff"}};
    REQUIRE(live.invalidate_agent_target(target, 1));
    REQUIRE(live.parameter_gesture_begin({target, 1, 6'000.0}));
    std::array<float, kBlock> left{};
    std::array<float, kBlock> right{};
    REQUIRE(processBlock(live, left, right));
    for (int cycle = 0; cycle < 32; ++cycle) {
        REQUIRE(live.pause());
        REQUIRE(processBlock(live, left, right));
        REQUIRE(live.transport().state == LiveTransportSnapshot::State::paused);
        REQUIRE(live.play());
        REQUIRE(processBlock(live, left, right));
        REQUIRE(live.transport().state == LiveTransportSnapshot::State::playing);
    }
    const std::uint64_t droppedBeforeLatest = live.stats().droppedManualEvents;
    REQUIRE(live.pause());
    REQUIRE(processBlock(live, left, right));
    REQUIRE(live.transport().state == LiveTransportSnapshot::State::paused);
    REQUIRE(live.parameter_gesture_change({target, 1, 9'000.0}));
    REQUIRE(processBlock(live, left, right));
    CHECK(live.stats().droppedManualEvents == droppedBeforeLatest);

    const auto parameters = live.parameter_snapshots();
    const auto cutoff = std::find_if(parameters.begin(), parameters.end(), [&](const auto& item) {
        return item.target.branch == target.branch &&
               item.target.address.deviceId == target.address.deviceId &&
               item.target.address.key == target.address.key;
    });
    REQUIRE(cutoff != parameters.end());
    CHECK(cutoff->effectiveValue == doctest::Approx(9'000.0).epsilon(1e-5));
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

TEST_CASE("manual gesture end releases temporary overrides but keeps committed base values") {
    Project automated = makeLiveProject(1.0);
    automated.modulations.clear();
    Automation automation;
    automation.id = "live.cutoff.end-automation";
    automation.target = {"live.filter", "cutoff"};
    automation.interpolation = "linear";
    automation.points = {{MusicalTime{0, 1}, 4'000.0, {}},
                         {MusicalTime{8, 1}, 4'000.0, {}}};
    automated.automation.push_back(std::move(automation));

    LiveRuntime live;
    REQUIRE(live.publish_committed_snapshot(snapshot(std::move(automated), "end-r1")));
    CHECK(waitForActive(live, live.graph_status().request, "end-r1"));
    REQUIRE(live.play());
    CHECK(waitForActive(live, live.graph_status().request, "end-r1"));
    const LiveParameterTarget target{"main", ParameterAddress{"live.filter", "cutoff"}};
    const auto initialParameters = live.parameter_snapshots();
    const auto initialCutoff = std::find_if(initialParameters.begin(), initialParameters.end(),
        [&](const auto& item) { return item.target.address == target.address; });
    REQUIRE(initialCutoff != initialParameters.end());
    const double automationValue = initialCutoff->effectiveValue;
    const std::uint64_t generation = live.target_generation(target);
    REQUIRE(live.parameter_gesture_begin({target, generation, 15'000.0}));
    REQUIRE(live.parameter_gesture_change({target, generation, 9'000.0}));
    REQUIRE(live.parameter_gesture_change({target, generation, 4'000.0}));
    REQUIRE(live.parameter_gesture_end({target, generation, 4'000.0}));
    std::array<float, kBlock> left{};
    std::array<float, kBlock> right{};
    REQUIRE(processBlock(live, left, right));
    auto parameters = live.parameter_snapshots();
    auto cutoff = std::find_if(parameters.begin(), parameters.end(), [&](const auto& item) {
        return item.target.address == target.address;
    });
    REQUIRE(cutoff != parameters.end());
    CHECK_FALSE(cutoff->manualGestureActive);
    CHECK(cutoff->effectiveValue == doctest::Approx(automationValue).epsilon(1e-5));
    CHECK(live.active_live_tap_context().activeOverrides.empty());

    Project committed = makeLiveProject(1.0);
    committed.clips.clear();
    committed.patterns.clear();
    committed.modulations.clear();
    LiveRuntime durable;
    REQUIRE(durable.publish_committed_snapshot(snapshot(std::move(committed), "durable-r1")));
    CHECK(waitForActive(durable, durable.graph_status().request, "durable-r1"));
    REQUIRE(durable.play());
    CHECK(waitForActive(durable, durable.graph_status().request, "durable-r1"));
    const std::uint64_t durableGeneration = durable.target_generation(target);
    REQUIRE(durable.parameter_gesture_begin({target, durableGeneration, 15'000.0}));
    REQUIRE(processBlock(durable, left, right));
    Project next = makeLiveProject(1.0);
    next.clips.clear();
    next.patterns.clear();
    next.modulations.clear();
    findDevice(next, "live.filter")->parameters["cutoff"] = 9'000.0;
    REQUIRE(durable.publish_committed_snapshot(snapshot(std::move(next), "durable-r2")));
    REQUIRE(durable.parameter_gesture_end({target, durableGeneration, 9'000.0}));
    const std::uint64_t request = durable.graph_status().request;
    CHECK(waitForActive(durable, request, "durable-r2"));
    REQUIRE(processBlock(durable, left, right));
    parameters = durable.parameter_snapshots();
    cutoff = std::find_if(parameters.begin(), parameters.end(), [&](const auto& item) {
        return item.target.address == target.address;
    });
    REQUIRE(cutoff != parameters.end());
    CHECK_FALSE(cutoff->manualGestureActive);
    CHECK(cutoff->baseValue == doctest::Approx(9'000.0).epsilon(1e-5));
    CHECK(cutoff->effectiveValue == doctest::Approx(9'000.0).epsilon(1e-5));
}

TEST_CASE("committed parameter base survives a second gesture cancelled before audio handoff") {
    Project project = makeLiveProject(1.0);
    project.clips.clear();
    project.patterns.clear();
    project.modulations.clear();
    Device* filter = findDevice(project, "live.filter");
    REQUIRE(filter != nullptr);
    filter->parameters["cutoff"] = 4'000.0;

    LiveRuntime live;
    REQUIRE(live.publish_committed_snapshot(snapshot(project, "gesture-handoff-r1")));
    REQUIRE(waitForActive(live, live.graph_status().request, "gesture-handoff-r1"));
    REQUIRE(live.play());
    std::array<float, kBlock> left{};
    std::array<float, kBlock> right{};
    REQUIRE(processBlock(live, left, right));

    const LiveParameterTarget target{"main", ParameterAddress{"live.filter", "cutoff"}};
    constexpr std::uint64_t firstGeneration = 1;
    REQUIRE(live.parameter_gesture_begin({target, firstGeneration, 12'000.0}));
    REQUIRE(live.parameter_gesture_change({target, firstGeneration, 9'000.0}));
    REQUIRE(processBlock(live, left, right));

    Project committed = project;
    findDevice(committed, "live.filter")->parameters["cutoff"] = 9'000.0;
    const std::uint64_t adoptionsBeforeCommit = live.stats().graphAdoptions;
    REQUIRE(live.publish_committed_snapshot(
        snapshot(std::move(committed), "gesture-handoff-r2")));
    const std::uint64_t request = live.graph_status().request;
    REQUIRE(waitForCompile(live));
    CHECK(live.graph_status().activeRequest != request);
    REQUIRE(live.parameter_gesture_end_committed(
        {target, firstGeneration, 9'000.0}));

    constexpr std::uint64_t secondGeneration = 2;
    REQUIRE(live.invalidate_agent_target(target, secondGeneration));
    REQUIRE(live.parameter_gesture_begin({target, secondGeneration, 15'000.0}));
    REQUIRE(live.parameter_gesture_cancel({target, secondGeneration, 9'000.0}));
    REQUIRE(processBlock(live, left, right));
    CHECK(waitForActive(live, request, "gesture-handoff-r2"));
    CHECK(live.stats().graphAdoptions == adoptionsBeforeCommit);

    const auto parameters = live.parameter_snapshots();
    const auto cutoff = std::find_if(parameters.begin(), parameters.end(),
        [&](const auto& item) { return item.target.address == target.address; });
    REQUIRE(cutoff != parameters.end());
    CHECK_FALSE(cutoff->manualGestureActive);
    CHECK(cutoff->baseValue == doctest::Approx(9'000.0));
    CHECK(cutoff->effectiveValue == doctest::Approx(9'000.0));
}

TEST_CASE("uncommitted no-op gesture releases during an unrelated PDC graph wait") {
    Project project = makeLiveProject(1.0);
    project.clips.clear();
    project.patterns.clear();
    project.modulations.clear();
    Device* synth = findDevice(project, "live.synth");
    REQUIRE(synth != nullptr);
    synth->parameters["level"] = 0.2;
    Track* voice = findTrack(project, "live.voice");
    REQUIRE(voice != nullptr);
    voice->deviceIds.push_back("no-op-pdc.limiter");
    Device limiter;
    limiter.id = "no-op-pdc.limiter";
    limiter.kind = "limiter";
    limiter.parameters = {{"ceiling_db", -6.0}, {"lookahead_frames", 37.0}};
    project.devices.push_back(std::move(limiter));
    Automation automation;
    automation.id = "no-op-pdc.level-automation";
    automation.target = {"live.synth", "level"};
    automation.interpolation = "linear";
    automation.points = {{MusicalTime{0, 1}, 0.8, {}},
                         {MusicalTime{8, 1}, 0.8, {}}};
    project.automation.push_back(std::move(automation));

    LiveRuntime live;
    REQUIRE(live.publish_committed_snapshot(snapshot(project, "no-op-pdc-r1")));
    REQUIRE(waitForActive(live, live.graph_status().request, "no-op-pdc-r1"));
    REQUIRE(live.set_active_input_track("live.voice"));
    REQUIRE(live.play());
    std::array<float, kBlock> left{};
    std::array<float, kBlock> right{};
    REQUIRE(processBlock(live, left, right));

    const LiveParameterTarget target{"main", ParameterAddress{"live.synth", "level"}};
    const std::uint64_t generation = live.target_generation(target);
    REQUIRE(live.parameter_gesture_begin({target, generation, 0.2}));
    REQUIRE(processBlock(live, left, right));
    const auto preview = live.parameter_snapshots();
    const auto previewLevel = std::find_if(preview.begin(), preview.end(),
        [&](const auto& item) { return item.target.address == target.address; });
    REQUIRE(previewLevel != preview.end());
    CHECK(previewLevel->effectiveValue == doctest::Approx(0.2));

    const auto noteFrame = static_cast<std::uint32_t>(live.transport().monotonicFrame);
    REQUIRE(live.submit_midi_input(midiInput(0, noteFrame, 0, 1,
        MidiInputKind::noteOn, 2, 60, 108)));
    REQUIRE(live.submit_midi_input(midiInput(0, noteFrame, kBlock, 2,
        MidiInputKind::watermark)));
    REQUIRE(processBlock(live, left, right));
    REQUIRE(live.stats().midiActiveNotes == 1);

    REQUIRE(live.set_loop({0, 96'000}));
    const std::uint64_t loopRequest = live.graph_status().request;
    REQUIRE(waitForCompile(live));
    CHECK(live.graph_status().activeRequest != loopRequest);
    REQUIRE(live.parameter_gesture_end({target, generation, 0.2}));
    REQUIRE(processBlock(live, left, right));
    const auto released = live.parameter_snapshots();
    const auto releasedLevel = std::find_if(released.begin(), released.end(),
        [&](const auto& item) { return item.target.address == target.address; });
    REQUIRE(releasedLevel != released.end());
    CHECK_FALSE(releasedLevel->manualGestureActive);
    CHECK(releasedLevel->effectiveValue == doctest::Approx(0.8).epsilon(1e-4));
    CHECK(live.stats().midiActiveNotes == 1);
    CHECK(live.graph_status().activeRequest != loopRequest);
}

TEST_CASE("active Tap capture continues on its graph while a PDC loop build is blocked") {
    Project project = makeLiveProject(1.0);
    project.clips.clear();
    project.patterns.clear();
    project.modulations.clear();
    Track* voice = findTrack(project, "live.voice");
    REQUIRE(voice != nullptr);
    voice->deviceIds.push_back("tap-pdc.limiter");
    Device limiter;
    limiter.id = "tap-pdc.limiter";
    limiter.kind = "limiter";
    limiter.parameters = {{"ceiling_db", -6.0}, {"lookahead_frames", 37.0}};
    project.devices.push_back(std::move(limiter));

    LiveRuntime live;
    REQUIRE(live.publish_committed_snapshot(snapshot(project, "tap-pdc-r1")));
    REQUIRE(waitForActive(live, live.graph_status().request, "tap-pdc-r1"));
    REQUIRE(live.set_active_input_track("live.voice"));
    REQUIRE(live.play());
    std::array<float, kBlock> left{};
    std::array<float, kBlock> right{};
    REQUIRE(processBlock(live, left, right));

    LiveTapCaptureRequest tapRequest;
    tapRequest.sourceId = "live.voice";
    tapRequest.expectedProjectId = "live.test.project";
    tapRequest.expectedBranch = "main";
    tapRequest.expectedRevision = "tap-pdc-r1";
    tapRequest.durationMs = 1'000;
    std::uint64_t captureId = 0;
    REQUIRE(live.begin_live_tap_capture(tapRequest, captureId));
    const std::uint64_t probeRequest = live.graph_status().request;
    REQUIRE(waitForActiveRealtime(live, probeRequest, "tap-pdc-r1"));

    LiveTapCapturePage beforeLoop;
    REQUIRE(live.read_live_tap_capture(captureId, 0, 4'096, beforeLoop));
    REQUIRE(beforeLoop.status.capturedFrames > 0);
    CHECK(beforeLoop.status.state == LiveTapCaptureState::capturing);

    const auto noteFrame = static_cast<std::uint32_t>(live.transport().monotonicFrame);
    REQUIRE(live.submit_midi_input(midiInput(0, noteFrame, 0, 1,
        MidiInputKind::noteOn, 2, 60, 108)));
    REQUIRE(live.submit_midi_input(midiInput(0, noteFrame, kBlock, 2,
        MidiInputKind::watermark)));
    REQUIRE(processBlock(live, left, right));
    REQUIRE(live.stats().midiActiveNotes == 1);

    REQUIRE(live.set_loop({0, 96'000}));
    const std::uint64_t loopRequest = live.graph_status().request;
    REQUIRE(waitForCompile(live));
    CHECK(live.graph_status().activeRequest != loopRequest);
    for (int block = 0; block < 4; ++block)
        REQUIRE(processBlock(live, left, right));
    LiveTapCapturePage afterLoop;
    REQUIRE(live.read_live_tap_capture(captureId, 0, 4'096, afterLoop));
    CHECK(afterLoop.status.state == LiveTapCaptureState::capturing);
    CHECK(afterLoop.status.endReason == LiveTapCaptureEndReason::none);
    CHECK(afterLoop.status.capturedFrames > beforeLoop.status.capturedFrames);
    CHECK(live.graph_status().activeRequest != loopRequest);

    REQUIRE(live.cancel_live_tap_capture(captureId));
    REQUIRE(processBlock(live, left, right));
    REQUIRE(live.release_live_tap_capture(captureId));
    REQUIRE(live.disconnect_midi_source(0));
    REQUIRE(processBlock(live, left, right));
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
TEST_CASE("Live compiles native-rate audio metadata without changing source-frame semantics") {
    Project project;
    project.id = "live.cross-rate";
    project.name = "cross rate source frame";
    project.sampleRate = 48'000;

    Track master;
    master.id = "rate.master";
    master.kind = TrackKind::master;
    master.order = 10;
    Track audio;
    audio.id = "rate.audio";
    audio.kind = TrackKind::audio;
    audio.order = 0;
    audio.outputId = master.id;
    project.tracks = {master, audio};
    project.assets.push_back({"rate.asset", "native-pcm", "audio/wav", "memory:rate",
                              44'100, 2, 44'100, {}});
    Clip clip;
    clip.id = "rate.clip";
    clip.trackId = audio.id;
    clip.length = MusicalTime{1, 1};
    clip.assetId = "rate.asset";
    clip.sourceStartFrame = 22'050;
    clip.sourceEndFrame = 44'100;
    project.clips.push_back(clip);

    auto pcm = std::make_shared<std::vector<Stereo>>(44'100, Stereo{});
    (*pcm)[22'050] = {0.6F, 0.6F};
    LiveCommittedSnapshot committed = snapshot(std::move(project), "rate-r1");
    committed.compileOptions.assets.push_back(
        {"rate.asset", pcm->data(), pcm->size(), 44'100});
    committed.compileOptions.assetOwner = std::static_pointer_cast<const void>(pcm);

    LiveRuntime live;
    REQUIRE(live.publish_committed_snapshot(std::move(committed)));
    CHECK(waitForActive(live, live.graph_status().request, "rate-r1"));
    REQUIRE(live.play());
    std::array<float, kBlock> left{};
    std::array<float, kBlock> right{};
    REQUIRE(processBlock(live, left, right));
    CHECK(left[0] > 0.1F);
    CHECK(live.stats().renderFailures == 0);
}

TEST_CASE("sparse catalog parameters remain lazily visible and named modulation ports survive snapshots") {
    Project project = makeLiveProject(1.0);
    project.modulations.clear();
    Modulation modulation;
    modulation.id = "live.macro.route";
    modulation.sourceDeviceId = "live.synth";
    modulation.target = {"live.filter", "cutoff"};
    modulation.amount = 1.0;
    modulation.bipolar = false;
    modulation.mapping = "linear";
    modulation.sourcePort = "macro1";
    project.modulations.push_back(std::move(modulation));

    LiveRuntime live;
    REQUIRE(live.publish_committed_snapshot(snapshot(std::move(project), "sparse-r1")));
    CHECK(waitForActive(live, live.graph_status().request, "sparse-r1"));
    const LiveParameterTarget macro{"main", ParameterAddress{"live.synth", "macro1"}};
    auto parameters = live.parameter_snapshots();
    CHECK(std::none_of(parameters.begin(), parameters.end(), [&](const auto& item) {
        return item.target.address == macro.address;
    }));

    REQUIRE(live.play());
    std::array<float, kBlock> left{};
    std::array<float, kBlock> right{};
    REQUIRE(processBlock(live, left, right));
    parameters = live.parameter_snapshots();
    const auto cutoff = std::find_if(parameters.begin(), parameters.end(), [](const auto& item) {
        return item.target.address.deviceId == "live.filter" &&
               item.target.address.key == "cutoff";
    });
    REQUIRE(cutoff != parameters.end());
    REQUIRE(cutoff->modulationSources.size() == 1);
    CHECK(cutoff->modulationSources.front().sourceDeviceId == "live.synth");
    CHECK(cutoff->modulationSources.front().sourcePort == "macro1");

    REQUIRE(live.invalidate_agent_target(macro, 1));
    REQUIRE(live.parameter_gesture_begin({macro, 1, 0.73}));
    REQUIRE(processBlock(live, left, right));
    parameters = live.parameter_snapshots();
    const auto macroValue = std::find_if(parameters.begin(), parameters.end(), [&](const auto& item) {
        return item.target.address == macro.address;
    });
    REQUIRE(macroValue != parameters.end());
    CHECK(macroValue->baseValue == doctest::Approx(0.73).epsilon(1e-5));
    CHECK(macroValue->effectiveValue == doctest::Approx(0.73).epsilon(1e-5));
    CHECK(live.stats().parameterEventsApplied >= 1);
}

TEST_CASE("keyboard audition sustains voices and release tails with external monitor off while stopped or paused") {
    {
        Project project = makeLiveProject(1.0);
        for (Device& device : project.devices)
            if (device.id == "live.synth") device.parameters["release_ms"] = 500.0;
        LiveRuntime live;
        REQUIRE(live.publish_committed_snapshot(snapshot(std::move(project), "keyboard-stopped")));
        CHECK(waitForActive(live, live.graph_status().request, "keyboard-stopped"));
        REQUIRE(live.set_active_input_track("live.voice"));
        REQUIRE(live.set_midi_monitor_enabled(false));
        REQUIRE(live.submit_keyboard_note("live.voice", 64, 110, true));

        std::array<float, kBlock> left{};
        std::array<float, kBlock> right{};
        REQUIRE(processBlock(live, left, right));
        CHECK(live.transport().state == LiveTransportSnapshot::State::stopped);
        CHECK(live.transport().timelineFrame == 0);
        const auto audible = [&] {
            return std::any_of(left.begin(), left.end(),
                [](float sample) { return std::abs(sample) > 1.0e-6F; });
        };
        CHECK(audible());
        CHECK(live.stats().midiActiveNotes == 1);
        REQUIRE(processBlock(live, left, right));
        CHECK(audible()); // No new MIDI event; the held voice still renders.
        CHECK(live.transport().timelineFrame == 0);

        REQUIRE(live.release_keyboard_notes());
        REQUIRE(processBlock(live, left, right));
        CHECK(live.stats().midiActiveNotes == 0);
        CHECK(live.stats().midiPanicReleases >= 1);
        REQUIRE(processBlock(live, left, right));
        CHECK(audible()); // Event-free release tail remains audible.
        CHECK(live.transport().timelineFrame == 0);
    }
    {
        Project project = makeLiveProject(1.0);
        for (Device& device : project.devices)
            if (device.id == "live.synth") device.parameters["release_ms"] = 500.0;
        project.clips.clear();
        LiveRuntime live;
        REQUIRE(live.publish_committed_snapshot(snapshot(std::move(project), "keyboard-paused")));
        CHECK(waitForActive(live, live.graph_status().request, "keyboard-paused"));
        REQUIRE(live.set_active_input_track("live.voice"));
        REQUIRE(live.play());
        std::array<float, kBlock> left{};
        std::array<float, kBlock> right{};
        REQUIRE(processBlock(live, left, right));
        REQUIRE(live.pause());
        REQUIRE(processBlock(live, left, right));
        REQUIRE(live.transport().state == LiveTransportSnapshot::State::paused);
        const std::uint64_t pausedTimeline = live.transport().timelineFrame;
        REQUIRE(live.set_midi_monitor_enabled(false));
        REQUIRE(live.submit_keyboard_note("live.voice", 67, 105, true));

        REQUIRE(processBlock(live, left, right));
        const auto audible = [&] {
            return std::any_of(left.begin(), left.end(),
                [](float sample) { return std::abs(sample) > 1.0e-6F; });
        };
        CHECK(audible());
        CHECK(live.transport().timelineFrame == pausedTimeline);
        REQUIRE(processBlock(live, left, right));
        CHECK(audible());
        CHECK(live.stats().midiActiveNotes == 1);
        CHECK(live.transport().timelineFrame == pausedTimeline);

        REQUIRE(live.release_keyboard_notes());
        REQUIRE(processBlock(live, left, right));
        CHECK(live.stats().midiActiveNotes == 0);
        REQUIRE(processBlock(live, left, right));
        CHECK(audible());
        CHECK(live.transport().timelineFrame == pausedTimeline);
    }
}

TEST_CASE("paused monitoring isolates scheduled voices and resumes the frozen arrangement sample-exactly") {
    LiveRuntime reference;
    LiveRuntime candidate;
    REQUIRE(reference.publish_committed_snapshot(
        snapshot(makeLiveProject(1.0), "pause-reference")));
    REQUIRE(candidate.publish_committed_snapshot(
        snapshot(makeLiveProject(1.0), "pause-candidate")));
    CHECK(waitForActive(reference, reference.graph_status().request, "pause-reference"));
    CHECK(waitForActive(candidate, candidate.graph_status().request, "pause-candidate"));
    REQUIRE(reference.set_active_input_track("live.voice"));
    REQUIRE(candidate.set_active_input_track("live.voice"));
    REQUIRE(reference.play());
    REQUIRE(candidate.play());

    std::array<float, kBlock> referenceLeft{};
    std::array<float, kBlock> referenceRight{};
    std::array<float, kBlock> candidateLeft{};
    std::array<float, kBlock> candidateRight{};
    REQUIRE(processBlock(reference, referenceLeft, referenceRight));
    REQUIRE(processBlock(candidate, candidateLeft, candidateRight));
    CHECK(reference.transport().timelineFrame == kBlock);
    CHECK(candidate.transport().timelineFrame == kBlock);

    REQUIRE(candidate.pause());
    REQUIRE(processBlock(candidate, candidateLeft, candidateRight));
    CHECK(candidate.transport().state == LiveTransportSnapshot::State::paused);
    CHECK(candidate.transport().timelineFrame == kBlock);
    const auto peak = [](const std::array<float, kBlock>& samples) {
        float result = 0.0F;
        for (const float sample : samples) result = std::max(result, std::abs(sample));
        return result;
    };
    CHECK(peak(candidateLeft) < 1.0e-7F);
    for (int i = 0; i < 4; ++i) {
        REQUIRE(processBlock(candidate, candidateLeft, candidateRight));
        CHECK(peak(candidateLeft) < 1.0e-7F);
        CHECK(candidate.transport().timelineFrame == kBlock);
    }

    REQUIRE(candidate.set_midi_monitor_enabled(false));
    REQUIRE(candidate.submit_keyboard_note("live.voice", 67, 105, true));
    REQUIRE(processBlock(candidate, candidateLeft, candidateRight));
    CHECK(peak(candidateLeft) > 1.0e-6F);
    CHECK(candidate.transport().timelineFrame == kBlock);
    REQUIRE(candidate.release_keyboard_notes());
    REQUIRE(processBlock(candidate, candidateLeft, candidateRight));
    CHECK(candidate.stats().midiActiveNotes == 0);
    bool quiet = false;
    for (int i = 0; i < 240; ++i) {
        REQUIRE(processBlock(candidate, candidateLeft, candidateRight));
        quiet = peak(candidateLeft) < 1.0e-7F;
        CHECK(candidate.transport().timelineFrame == kBlock);
    }
    CHECK(quiet);

    REQUIRE(candidate.play());
    REQUIRE(processBlock(candidate, candidateLeft, candidateRight));
    REQUIRE(processBlock(reference, referenceLeft, referenceRight));
    CHECK(candidate.transport().timelineFrame == 2U * kBlock);
    CHECK(reference.transport().timelineFrame == 2U * kBlock);
    float maximumDifference = 0.0F;
    for (std::size_t i = 0; i < kBlock; ++i)
        maximumDifference = std::max(maximumDifference,
            std::max(std::abs(candidateLeft[i] - referenceLeft[i]),
                     std::abs(candidateRight[i] - referenceRight[i])));
    CHECK(maximumDifference < 1.0e-5F);
}
TEST_CASE("stop with preserved tails renders only the deliberate arrangement tail") {
    Project project = makeLiveProject(1.0);
    for (Device& device : project.devices)
        if (device.id == "live.synth") device.parameters["release_ms"] = 500.0;
    LiveRuntime live;
    REQUIRE(live.publish_committed_snapshot(snapshot(std::move(project), "stop-tail")));
    CHECK(waitForActive(live, live.graph_status().request, "stop-tail"));
    REQUIRE(live.play());
    std::array<float, kBlock> left{};
    std::array<float, kBlock> right{};
    REQUIRE(processBlock(live, left, right));
    REQUIRE(live.stop(true));
    REQUIRE(processBlock(live, left, right));
    CHECK(live.transport().state == LiveTransportSnapshot::State::stopped);
    CHECK(std::any_of(left.begin(), left.end(),
        [](float sample) { return std::abs(sample) > 1.0e-6F; }));

    REQUIRE(live.stop(false));
    REQUIRE(processBlock(live, left, right));
    CHECK(std::all_of(left.begin(), left.end(),
        [](float sample) { return std::abs(sample) < 1.0e-7F; }));
}

TEST_CASE("preserved arrangement tail does not retire a live MIDI effect tail on the monitor engine") {
    Project project = makeLiveProject(1.0);
    project.clips.clear();
    project.patterns.clear();
    project.modulations.clear();
    Track* voice = findTrack(project, "live.voice");
    REQUIRE(voice != nullptr);
    voice->deviceIds.push_back("tail.monitor.delay");
    Device delay;
    delay.id = "tail.monitor.delay";
    delay.kind = "delay";
    delay.parameters = {{"time_ms", 100.0}, {"feedback", 0.95}, {"wet", 0.8},
                        {"sync", 0.0}, {"division_beats", 1.0}};
    project.devices.push_back(std::move(delay));

    LiveRuntime live;
    REQUIRE(live.publish_committed_snapshot(snapshot(project, "tail-monitor-r1")));
    REQUIRE(waitForActive(live, live.graph_status().request, "tail-monitor-r1"));
    REQUIRE(live.set_active_input_track("live.voice"));
    REQUIRE(live.play());
    std::array<float, kMaxFrames> left{};
    std::array<float, kMaxFrames> right{};
    REQUIRE(processFrames(live, left, right, kBlock));
    REQUIRE(live.stop(true));
    REQUIRE(processFrames(live, left, right, kBlock));
    REQUIRE(live.transport().state == LiveTransportSnapshot::State::stopped);

    auto frame = static_cast<std::uint32_t>(live.transport().monotonicFrame);
    REQUIRE(live.submit_midi_input(midiInput(0, frame, 0, 1,
        MidiInputKind::noteOn, 2, 60, 108)));
    REQUIRE(live.submit_midi_input(midiInput(0, frame, kBlock, 2,
        MidiInputKind::watermark)));
    REQUIRE(processFrames(live, left, right, kBlock));
    frame = static_cast<std::uint32_t>(live.transport().monotonicFrame);
    REQUIRE(live.submit_midi_input(midiInput(0, frame, 0, 3,
        MidiInputKind::noteOff, 2, 60, 0)));
    REQUIRE(live.submit_midi_input(midiInput(0, frame, kBlock, 4,
        MidiInputKind::watermark)));
    REQUIRE(processFrames(live, left, right, kBlock));
    REQUIRE(live.stats().midiActiveNotes == 0);

    Device extraSynth = *findDevice(project, "live.synth");
    extraSynth.id = "tail.monitor.extra.synth";
    Track extra;
    extra.id = "tail.monitor.extra.track";
    extra.name = "Unrelated";
    extra.kind = TrackKind::instrument;
    extra.order = 1;
    extra.outputId = "live.master";
    extra.deviceIds = {extraSynth.id};
    project.tracks.push_back(std::move(extra));
    project.devices.push_back(std::move(extraSynth));
    REQUIRE(live.publish_committed_snapshot(
        snapshot(std::move(project), "tail-monitor-r2")));
    REQUIRE(waitForCompile(live));

    for (int block = 0; block < 220; ++block)
        REQUIRE(processFrames(live, left, right, static_cast<std::uint32_t>(left.size())));
    CHECK(live.graph_status().activeRevision == "tail-monitor-r1");
}


TEST_CASE("Live meters clear silent paused blocks and retain keyboard monitor levels") {
    LiveRuntime live;
    REQUIRE(live.publish_committed_snapshot(snapshot(makeLiveProject(1.0), "meter-pause")));
    CHECK(waitForActive(live, live.graph_status().request, "meter-pause"));
    REQUIRE(live.set_active_input_track("live.voice"));
    REQUIRE(live.play());
    std::array<float, kBlock> left{};
    std::array<float, kBlock> right{};
    REQUIRE(processBlock(live, left, right));
    const auto voiceMeter = [&]() {
        const auto meters = live.track_meters();
        const auto it = std::find_if(meters.begin(), meters.end(), [](const auto& item) {
            return item.trackId == "live.voice";
        });
        return it == meters.end() ? LiveTrackMeter{} : *it;
    };
    CHECK(voiceMeter().peakLeft > 0.0F);

    REQUIRE(live.pause());
    REQUIRE(processBlock(live, left, right));
    REQUIRE(live.set_midi_monitor_enabled(false));
    REQUIRE(processBlock(live, left, right));
    CHECK(voiceMeter().peakLeft == 0.0F);
    CHECK(voiceMeter().rmsLeft == 0.0F);
    CHECK(live.transport().timelineFrame == kBlock);

    REQUIRE(live.submit_keyboard_note("live.voice", 67, 105, true));
    REQUIRE(processBlock(live, left, right));
    CHECK(std::any_of(left.begin(), left.end(),
        [](float sample) { return std::abs(sample) > 1.0e-6F; }));
    CHECK(voiceMeter().peakLeft > 0.0F);
    CHECK(live.transport().timelineFrame == kBlock);
}

TEST_CASE("Live meters never flicker to zero during concurrent sustained rendering") {
    LiveRuntime live;
    REQUIRE(live.publish_committed_snapshot(snapshot(makeLiveProject(1.0), "meter-steady")));
    CHECK(waitForActive(live, live.graph_status().request, "meter-steady"));
    REQUIRE(live.play());

    std::array<float, kBlock> left{};
    std::array<float, kBlock> right{};
    REQUIRE(processBlock(live, left, right));
    const auto readVoicePeak = [&]() {
        const auto meters = live.track_meters();
        const auto it = std::find_if(meters.begin(), meters.end(), [](const auto& item) {
            return item.trackId == "live.voice";
        });
        return it == meters.end() ? 0.0F : it->peakLeft;
    };
    REQUIRE(readVoicePeak() > 0.0F);

    std::atomic<bool> done{false};
    std::atomic<std::uint32_t> zeroReadings{0};
    std::thread reader([&] {
        while (!done.load(std::memory_order_acquire)) {
            if (readVoicePeak() == 0.0F)
                zeroReadings.fetch_add(1, std::memory_order_relaxed);
            std::this_thread::yield();
        }
    });

    bool allCallbacksSucceeded = true;
    for (int block = 0; block < 500; ++block) {
        if (!processBlock(live, left, right)) {
            allCallbacksSucceeded = false;
            break;
        }
    }
    done.store(true, std::memory_order_release);
    reader.join();
    CHECK(allCallbacksSucceeded);
    CHECK(zeroReadings.load(std::memory_order_relaxed) == 0);
    CHECK(readVoicePeak() > 0.0F);
}

TEST_CASE("Live audition is transport-isolated and reports the actual monitor member") {
    LiveRuntime live;
    REQUIRE(live.publish_committed_snapshot(snapshot(makeLiveProject(1.0), "audition-main")));
    CHECK(waitForActive(live, live.graph_status().request, "audition-main"));

    const auto member = [](float value, float matchGain) {
        AuditionMember result;
        result.samples.assign(8U * kBlock, Stereo{value, value * 0.5F});
        result.matchGain = matchGain;
        return result;
    };
    std::vector<AuditionMember> members;
    members.push_back(member(0.125F, 1.0F));  // Original
    members.push_back(member(0.25F, 0.5F));   // A
    members.push_back(member(0.375F, 0.25F)); // B
    auto group = make_audition_group(48'000, std::move(members));
    REQUIRE(group.has_value());
    REQUIRE(live.start_audition(
        LiveAuditionGroup{"review-group", group.value()}, 0, 0, true, 0));

    std::array<float, kBlock> left{};
    std::array<float, kBlock> right{};
    REQUIRE(processBlock(live, left, right));
    CHECK(left[0] == doctest::Approx(0.125F));
    CHECK(live.transport().state == LiveTransportSnapshot::State::stopped);
    CHECK(live.transport().timelineFrame == 0);
    auto status = live.audition_status();
    CHECK(status.groupId == "review-group");
    CHECK(status.report.selectedMember == 0);
    CHECK(status.report.cursor == kBlock);
    CHECK(status.report.audible);

    REQUIRE(live.select_audition_member(1));
    REQUIRE(processBlock(live, left, right));
    CHECK(left[0] == doctest::Approx(0.125F)); // A compensated by 0.5.
    status = live.audition_status();
    CHECK(status.report.selectedMember == 1);
    CHECK(status.report.appliedGain == doctest::Approx(0.5F));
    CHECK(status.report.cursor == 2U * kBlock);

    REQUIRE(live.set_audition_matching(false));
    REQUIRE(processBlock(live, left, right));
    CHECK(left[0] == doctest::Approx(0.25F));
    status = live.audition_status();
    CHECK(status.report.appliedGain == doctest::Approx(1.0F));
    CHECK(status.report.cursor == 3U * kBlock);

    REQUIRE(live.set_audition_paused(true));
    REQUIRE(processBlock(live, left, right));
    CHECK(std::all_of(left.begin(), left.end(),
        [](float sample) { return sample == 0.0F; }));
    status = live.audition_status();
    CHECK_FALSE(status.report.transportPlaying);
    CHECK_FALSE(status.report.audible);
    CHECK(status.report.cursor == 3U * kBlock);
    CHECK(live.transport().state == LiveTransportSnapshot::State::stopped);
    CHECK(live.transport().timelineFrame == 0);

    REQUIRE(live.set_audition_paused(false));
    REQUIRE(live.set_audition_matching(true));
    REQUIRE(live.select_audition_member(2));
    REQUIRE(processBlock(live, left, right));
    CHECK(left[0] == doctest::Approx(0.09375F)); // B compensated by 0.25.
    status = live.audition_status();
    CHECK(status.report.selectedMember == 2);
    CHECK(status.report.appliedGain == doctest::Approx(0.25F));
    CHECK(status.report.cursor == 4U * kBlock);
    CHECK(live.transport().timelineFrame == 0);

    const std::uint64_t reportBeforeStop = status.reportSequence;
    REQUIRE(live.stop_audition());
    REQUIRE(processBlock(live, left, right));
    CHECK(std::all_of(left.begin(), left.end(),
        [](float sample) { return sample == 0.0F; }));
    status = live.audition_status();
    CHECK_FALSE(status.report.requested);
    CHECK(status.report.selectedMember == -1);
    CHECK(status.reportSequence > reportBeforeStop);
    CHECK(live.transport().timelineFrame == 0);

    REQUIRE(live.start_audition(
        LiveAuditionGroup{"review-project-switch", group.value()}, 0, 1, true, 0));
    REQUIRE(processBlock(live, left, right));
    CHECK(left[0] == doctest::Approx(0.125F));
    Project replacement = makeLiveProject(1.0);
    replacement.id = "live.replacement.project";
    REQUIRE(live.publish_committed_snapshot(snapshot(std::move(replacement), "audition-r2")));
    REQUIRE(processBlock(live, left, right));
    CHECK_FALSE(live.audition_status().report.requested);
    CHECK(live.audition_status().groupId.empty());
    CHECK(waitForActive(live, live.graph_status().request, "audition-r2"));
}

TEST_CASE("Live probe capture is opt-in, bounded, provenance-pinned, and cancellable") {
    LiveRuntime live;
    REQUIRE(live.publish_committed_snapshot(snapshot(makeLiveProject(1.0), "probe-r1")));
    CHECK(waitForActive(live, live.graph_status().request, "probe-r1"));
    REQUIRE(live.play());
    std::array<float, kBlock> left{};
    std::array<float, kBlock> right{};
    REQUIRE(processBlock(live, left, right));

    const LiveParameterTarget cutoff{"main", ParameterAddress{"live.filter", "cutoff"}};
    const std::uint64_t generation = live.target_generation(cutoff);
    REQUIRE(live.parameter_gesture_begin({cutoff, generation, 7'500.0}));
    REQUIRE(live.parameter_gesture_change({cutoff, generation, 7'500.0}));
    REQUIRE(processBlock(live, left, right));
    const LiveTransportSnapshot beforeCapture = live.transport();
    const LiveTapContext context = live.active_live_tap_context();
    CHECK(context.graph.activeProjectId == "live.test.project");
    CHECK(context.graph.activeBranch == "main");
    CHECK(context.graph.activeRevision == "probe-r1");
    CHECK(context.transport.state == LiveTransportSnapshot::State::playing);
    CHECK(std::any_of(context.activeOverrides.begin(), context.activeOverrides.end(),
        [&](const LiveCapturedOverride& value) {
            return value.target.address.deviceId == cutoff.address.deviceId &&
                   value.target.address.key == cutoff.address.key &&
                   value.value == doctest::Approx(7'500.0);
        }));

    LiveTapCaptureRequest request;
    request.sourceId = "live.voice";
    request.expectedProjectId = "live.test.project";
    request.expectedBranch = "main";
    request.expectedRevision = "probe-r1";
    request.durationMs = 1;
    std::uint64_t captureId = 0;
    REQUIRE(live.begin_live_tap_capture(request, captureId));
    REQUIRE(captureId != 0);
    CHECK(live.transport().state == LiveTransportSnapshot::State::playing);
    const std::uint64_t probeRequest = live.graph_status().request;
    const bool probeReady = waitForActiveRealtime(live, probeRequest, "probe-r1");
    INFO(live.graph_status().error);
    CHECK(probeReady);
    CHECK(live.transport().state == LiveTransportSnapshot::State::playing);
    CHECK(live.transport().timelineFrame >= beforeCapture.timelineFrame);
    const auto descriptors = live.live_probe_descriptors();
    CHECK(std::any_of(descriptors.begin(), descriptors.end(),
        [](const LiveProbeDescriptor& descriptor) { return descriptor.sourceId == "live.voice"; }));

    LiveTapCapturePage page;
    REQUIRE(live.read_live_tap_capture(captureId, 0, 4'096, page));
    CHECK(page.status.state == LiveTapCaptureState::complete);
    CHECK(page.status.endReason == LiveTapCaptureEndReason::durationReached);
    CHECK(page.status.projectId == "live.test.project");
    CHECK(page.status.branch == "main");
    CHECK(page.status.revision == "probe-r1");
    CHECK(page.status.sourceId == "live.voice");
    CHECK(page.status.kind == ProbeValueKind::stereo);
    CHECK(page.status.sampleRate == 48'000);
    CHECK(page.status.capturedFrames == 48);
    CHECK(page.status.requestedFrames == 48);
    CHECK(page.samples.size() == 48);
    CHECK(page.status.lostFrames == 0);
    CHECK(page.status.droppedFrames == 0);
    CHECK_FALSE(page.status.truncated);
    REQUIRE_FALSE(page.samples.empty());
    CHECK(std::any_of(page.samples.begin(), page.samples.end(),
        [](const ProbeSample& sample) { return std::abs(sample.stereo.l) > 1.0e-6F; }));
    CHECK(page.samples.front().monotonicFrame == page.status.firstMonotonicFrame);
    CHECK(page.samples.front().timelineFrame == page.status.firstTimelineFrame);
    CHECK(std::any_of(page.status.activeOverrides.begin(), page.status.activeOverrides.end(),
        [&](const LiveCapturedOverride& value) {
            return value.target.address.deviceId == cutoff.address.deviceId &&
                   value.target.address.key == cutoff.address.key;
        }));
    const std::size_t activeOverrideCount = page.status.activeOverrides.size();
    REQUIRE(activeOverrideCount > 0);
    page.status.error = "stale failure";
    CHECK_FALSE(live.read_live_tap_capture(
        captureId, page.status.capturedFrames + 1, 4'096, page));
    CHECK(page.status.error == "stale failure");
    CHECK(page.status.activeOverrides.size() == activeOverrideCount);
    REQUIRE(live.read_live_tap_capture(captureId, 0, 4'096, page));
    CHECK(page.status.error.empty());
    CHECK(page.status.activeOverrides.size() == activeOverrideCount);
    REQUIRE(live.release_live_tap_capture(captureId));

    request.durationMs = 1'000;
    std::uint64_t cancelledId = 0;
    REQUIRE(live.begin_live_tap_capture(request, cancelledId));
    REQUIRE(live.cancel_live_tap_capture(cancelledId));
    REQUIRE(processBlock(live, left, right));
    LiveTapCapturePage cancelledPage;
    REQUIRE(live.read_live_tap_capture(cancelledId, 0, 4'096, cancelledPage));
    CHECK(cancelledPage.status.state == LiveTapCaptureState::cancelled);
    CHECK(cancelledPage.status.endReason == LiveTapCaptureEndReason::cancelled);
    CHECK(cancelledPage.samples.empty());
    REQUIRE(live.release_live_tap_capture(cancelledId));
}

TEST_CASE("predeclared probe capture follows logical revisions on the same physical graph") {
    LiveRuntime live;
    REQUIRE(live.publish_committed_snapshot(snapshot(makeLiveProject(1.0), "tap-logical-r1")));
    CHECK(waitForActive(live, live.graph_status().request, "tap-logical-r1"));
    REQUIRE(live.play());
    CHECK(waitForActive(live, live.graph_status().request, "tap-logical-r1"));
    std::array<float, kBlock> left{};
    std::array<float, kBlock> right{};
    REQUIRE(processBlock(live, left, right));

    const auto captureOneMillisecond = [&](std::string_view revision) {
        LiveTapCaptureRequest request;
        request.sourceId = "live.voice";
        request.expectedProjectId = "live.test.project";
        request.expectedBranch = "main";
        request.expectedRevision = std::string(revision);
        request.durationMs = 1;
        std::uint64_t captureId = 0;
        if (!live.begin_live_tap_capture(request, captureId) || captureId == 0) return false;
        const std::uint64_t requestId = live.graph_status().request;
        if (!waitForActiveRealtime(live, requestId, revision)) {
            (void)live.cancel_live_tap_capture(captureId);
            (void)processBlock(live, left, right);
            (void)live.release_live_tap_capture(captureId);
            return false;
        }
        LiveTapCapturePage page;
        bool captured = false;
        for (int block = 0; block < 8; ++block) {
            if (!live.read_live_tap_capture(captureId, 0, 4'096, page)) break;
            if (page.status.state == LiveTapCaptureState::complete) {
                captured = page.status.capturedFrames == 48 &&
                           page.samples.size() == 48 &&
                           page.status.revision == revision;
                break;
            }
            if (!processBlock(live, left, right)) break;
        }
        const bool released = live.release_live_tap_capture(captureId);
        return captured && released;
    };

    CHECK(captureOneMillisecond("tap-logical-r1"));
    Project noOp = makeLiveProject(1.0);
    REQUIRE(live.publish_committed_snapshot(snapshot(std::move(noOp), "tap-logical-r2")));
    CHECK(waitForActive(live, live.graph_status().request, "tap-logical-r2"));
    CHECK(captureOneMillisecond("tap-logical-r2"));
    CHECK(captureOneMillisecond("tap-logical-r2"));

    Project valueChange = makeLiveProject(1.0);
    findDevice(valueChange, "live.filter")->parameters["cutoff"] = 10'000.0;
    REQUIRE(live.publish_committed_snapshot(
        snapshot(std::move(valueChange), "tap-logical-r3")));
    CHECK(waitForActive(live, live.graph_status().request, "tap-logical-r3"));
    CHECK(captureOneMillisecond("tap-logical-r3"));
    CHECK(captureOneMillisecond("tap-logical-r3"));

    LiveTapCaptureRequest longRequest;
    longRequest.sourceId = "live.voice";
    longRequest.expectedProjectId = "live.test.project";
    longRequest.expectedBranch = "main";
    longRequest.expectedRevision = "tap-logical-r3";
    longRequest.durationMs = 1'000;
    std::uint64_t staleCaptureId = 0;
    REQUIRE(live.begin_live_tap_capture(longRequest, staleCaptureId));
    Project topologyChange = makeLiveProject(1.0);
    Device extraSynth = *findDevice(topologyChange, "live.synth");
    extraSynth.id = "tap-unrelated-synth";
    Track extraTrack;
    extraTrack.id = "tap-unrelated-track";
    extraTrack.name = "Unrelated";
    extraTrack.kind = TrackKind::instrument;
    extraTrack.order = 1;
    extraTrack.outputId = "live.master";
    extraTrack.deviceIds = {extraSynth.id};
    topologyChange.tracks.push_back(std::move(extraTrack));
    topologyChange.devices.push_back(std::move(extraSynth));
    REQUIRE(live.publish_committed_snapshot(
        snapshot(std::move(topologyChange), "tap-logical-r4")));
    LiveTapCapturePage cancelledBeforeAudio;
    REQUIRE(live.read_live_tap_capture(staleCaptureId, 0, 4'096, cancelledBeforeAudio));
    CHECK(cancelledBeforeAudio.status.state == LiveTapCaptureState::cancelled);
    CHECK(cancelledBeforeAudio.status.endReason == LiveTapCaptureEndReason::revisionChanged);
    CHECK(cancelledBeforeAudio.status.capturedFrames == 0);
    CHECK(cancelledBeforeAudio.samples.empty());
    REQUIRE(processBlock(live, left, right));
    const std::uint64_t changedRequest = live.graph_status().request;
    CHECK(waitForCompile(live));
    CHECK(waitForActive(live, changedRequest, "tap-logical-r4"));
    LiveTapCapturePage stalePage;
    CHECK_FALSE(live.read_live_tap_capture(staleCaptureId, 0, 4'096, stalePage));
    REQUIRE(live.release_live_tap_capture(staleCaptureId));
}

TEST_CASE("wet live tails retire by routed feedback lifetime without losing sparse echoes") {
    const auto makeProject = [](bool withWet, bool withReverb, double delayMs,
                                double feedback, double roomSize) {
        Project project = makeLiveProject(1.0);
        project.clips.clear();
        project.patterns.clear();
        project.modulations.clear();
        Track* voice = findTrack(project, "live.voice");
        if (voice == nullptr) return project;
        voice->deviceIds = {"live.synth"};
        std::erase_if(project.devices, [](const Device& device) {
            return device.id != "live.synth";
        });
        if (withWet) {
            if (withReverb) {
                Device reverb;
                reverb.id = "wet.reverb";
                reverb.kind = "reverb";
                reverb.parameters = {{"room_size", roomSize}, {"damping", 0.25}, {"wet", 0.8}};
                project.devices.push_back(std::move(reverb));
                voice->deviceIds.push_back("wet.reverb");
            }
            Device delay;
            delay.id = "wet.delay";
            delay.kind = "delay";
            delay.parameters = {{"time_ms", delayMs}, {"feedback", feedback}, {"wet", 0.8},
                                {"sync", 0.0}, {"division_beats", 1.0}};
            project.devices.push_back(std::move(delay));
            voice->deviceIds.push_back("wet.delay");
        }

        Device unrelatedSynth = *findDevice(project, "live.synth");
        unrelatedSynth.id = "wet.unrelated.synth";
        Track unrelated;
        unrelated.id = "wet.unrelated";
        unrelated.name = "Unrelated";
        unrelated.kind = TrackKind::instrument;
        unrelated.order = 1;
        unrelated.outputId = "live.master";
        unrelated.deviceIds = {unrelatedSynth.id};
        project.devices.push_back(std::move(unrelatedSynth));
        project.tracks.push_back(std::move(unrelated));

        Pattern pattern;
        pattern.id = "wet.unrelated.pattern";
        pattern.name = "Continuing unrelated note";
        pattern.loopDuration = MusicalTime{64, 1};
        Note note;
        note.id = "wet.unrelated.note";
        note.start = MusicalTime{0, 1};
        note.length = MusicalTime{64, 1};
        note.pitch = 48;
        note.velocity = 1.0;
        pattern.notes.push_back(std::move(note));
        project.patterns.push_back(std::move(pattern));
        Clip clip;
        clip.id = "wet.unrelated.clip";
        clip.trackId = "wet.unrelated";
        clip.length = MusicalTime{64, 1};
        clip.patternId = "wet.unrelated.pattern";
        project.clips.push_back(std::move(clip));
        return project;
    };
    const auto withUnrelatedStructuralEdit = [](Project project) {
        Device synth = *findDevice(project, "wet.unrelated.synth");
        synth.id = "wet.extra.synth";
        Track extra;
        extra.id = "wet.extra";
        extra.name = "Extra";
        extra.kind = TrackKind::instrument;
        extra.order = 2;
        extra.outputId = "live.master";
        extra.deviceIds = {synth.id};
        project.devices.push_back(std::move(synth));
        project.tracks.push_back(std::move(extra));
        return project;
    };
    const auto meterPeak = [](LiveRuntime& live, std::string_view id) {
        const auto meters = live.track_meters();
        const auto found = std::find_if(meters.begin(), meters.end(),
            [id](const LiveTrackMeter& meter) { return meter.trackId == id; });
        return found == meters.end()
            ? 0.0F : std::max(found->peakLeft, found->peakRight);
    };
    std::array<float, kMaxFrames> left{};
    std::array<float, kMaxFrames> right{};

    LiveRuntime dry;
    Project dryProject = makeProject(false, false, 1.0, 0.0, 0.0);
    REQUIRE(dry.publish_committed_snapshot(snapshot(dryProject, "dry-tail-r1")));
    INFO("dry initial graph error: " << dry.graph_status().error);
    CHECK(waitForActive(dry, dry.graph_status().request, "dry-tail-r1"));
    REQUIRE(dry.set_active_input_track("live.voice"));
    REQUIRE(dry.play());
    CHECK(waitForActive(dry, dry.graph_status().request, "dry-tail-r1"));
    REQUIRE(processBlock(dry, left, right));
    REQUIRE(dry.submit_keyboard_note("live.voice", 64, 110, true));
    REQUIRE(processBlock(dry, left, right));
    REQUIRE(dry.release_keyboard_notes());
    REQUIRE(processBlock(dry, left, right));
    REQUIRE(dry.publish_committed_snapshot(
        snapshot(withUnrelatedStructuralEdit(dryProject), "dry-tail-r2")));
    const std::uint64_t dryRequest = dry.graph_status().request;
    CHECK(waitForCompile(dry));
    bool dryAdopted = false;
    for (int block = 0; block < 128; ++block) {
        REQUIRE(processFrames(dry, left, right, kMaxFrames));
        if (dry.graph_status().activeRequest == dryRequest) {
            dryAdopted = true;
            break;
        }
    }
    CHECK(dryAdopted);
    CHECK(meterPeak(dry, "wet.unrelated") > 1.0e-6F);
    CHECK(dry.transport().state == LiveTransportSnapshot::State::playing);

    LiveRuntime wet;
    Project wetProject = makeProject(true, true, 1.0, 0.2, 0.0);
    REQUIRE(wet.publish_committed_snapshot(snapshot(wetProject, "wet-tail-r1")));
    INFO("wet initial graph error: " << wet.graph_status().error);
    CHECK(waitForActive(wet, wet.graph_status().request, "wet-tail-r1"));
    REQUIRE(wet.set_active_input_track("live.voice"));
    REQUIRE(wet.play());
    CHECK(waitForActive(wet, wet.graph_status().request, "wet-tail-r1"));
    REQUIRE(processBlock(wet, left, right));
    REQUIRE(wet.submit_keyboard_note("live.voice", 64, 110, true));
    REQUIRE(processBlock(wet, left, right));
    REQUIRE(wet.release_keyboard_notes());
    REQUIRE(processBlock(wet, left, right));
    INFO("wet notes after release: " << wet.stats().midiActiveNotes);
    REQUIRE(wet.publish_committed_snapshot(
        snapshot(withUnrelatedStructuralEdit(wetProject), "wet-tail-r2")));
    CHECK(waitForCompile(wet));

    float earlyWetPeak = 0.0F;
    for (int block = 0; block < 24; ++block) {
        REQUIRE(processFrames(wet, left, right, kMaxFrames));
        earlyWetPeak = std::max(earlyWetPeak, meterPeak(wet, "live.voice"));
    }
    CHECK(wet.graph_status().activeRevision == "wet-tail-r1");
    CHECK(earlyWetPeak > 1.0e-6F);
    CHECK(meterPeak(wet, "wet.unrelated") > 1.0e-6F);

    constexpr std::uint64_t fourteenSeconds = 14U * 48'000U;
    for (std::uint64_t frames = 24U * kMaxFrames; frames < fourteenSeconds;
         frames += kMaxFrames)
        REQUIRE(processFrames(wet, left, right, kMaxFrames));

    CHECK(waitForCompile(wet));
    const bool wetAdopted = waitForLatestActiveRealtime(wet, "wet-tail-r2");
    INFO("wet final active/request " << wet.graph_status().activeRequest << "/"
         << wet.graph_status().request << " error " << wet.graph_status().error
         << " adoptions " << wet.stats().graphAdoptions);
    CHECK(wetAdopted);
    INFO("wet note count final: " << wet.stats().midiActiveNotes
         << " transport frame " << wet.transport().monotonicFrame);
    CHECK(wet.transport().state == LiveTransportSnapshot::State::playing);
    CHECK(meterPeak(wet, "live.voice") < 1.0e-6F);
    CHECK(meterPeak(wet, "wet.unrelated") > 1.0e-6F);

    LiveRuntime sparse;
    Project sparseProject = makeProject(true, false, 1'500.0, 0.8, 0.0);
    REQUIRE(sparse.publish_committed_snapshot(snapshot(sparseProject, "sparse-tail-r1")));
    INFO("sparse initial graph error: " << sparse.graph_status().error);
    CHECK(waitForActive(sparse, sparse.graph_status().request, "sparse-tail-r1"));
    REQUIRE(sparse.set_active_input_track("live.voice"));
    REQUIRE(sparse.play());
    CHECK(waitForActive(sparse, sparse.graph_status().request, "sparse-tail-r1"));
    REQUIRE(processBlock(sparse, left, right));
    const std::uint32_t noteStart =
        static_cast<std::uint32_t>(sparse.transport().monotonicFrame);
    REQUIRE(sparse.submit_midi_input(
        midiInput(0, noteStart, 0, 1, MidiInputKind::noteOn, 2, 60, 120)));
    REQUIRE(sparse.submit_midi_input(
        midiInput(0, noteStart, kBlock, 2, MidiInputKind::watermark)));
    REQUIRE(processBlock(sparse, left, right));
    const std::uint32_t noteOffFrame =
        static_cast<std::uint32_t>(sparse.transport().monotonicFrame);
    REQUIRE(sparse.submit_midi_input(
        midiInput(0, noteOffFrame, 0, 3, MidiInputKind::noteOff, 2, 60, 0)));
    REQUIRE(sparse.submit_midi_input(
        midiInput(0, noteOffFrame, kBlock, 4, MidiInputKind::watermark)));
    REQUIRE(processBlock(sparse, left, right));
    REQUIRE(sparse.publish_committed_snapshot(
        snapshot(withUnrelatedStructuralEdit(sparseProject), "sparse-tail-r2")));
    const std::uint64_t sparseRequest = sparse.graph_status().request;
    CHECK(waitForCompile(sparse));

    for (int block = 0; block < 70; ++block)
        REQUIRE(processFrames(sparse, left, right, kMaxFrames));
    CHECK(sparse.graph_status().activeRevision == "sparse-tail-r1");
    CHECK(meterPeak(sparse, "live.voice") < 1.0e-6F);
    float sparseEchoPeak = 0.0F;
    for (int block = 0; block < 170; ++block) {
        REQUIRE(processFrames(sparse, left, right, kMaxFrames));
        sparseEchoPeak = std::max(sparseEchoPeak, meterPeak(sparse, "live.voice"));
    }
    CHECK(sparseEchoPeak > 1.0e-6F);
    CHECK(sparse.graph_status().activeRequest != sparseRequest);
    CHECK(sparse.transport().state == LiveTransportSnapshot::State::playing);
}

TEST_CASE("direct synth-only live transfer preserves exact phase through an unrelated graph edit") {
    const auto makeProject = [] {
        Project project = makeLiveProject(1.0);
        project.clips.clear();
        project.patterns.clear();
        project.modulations.clear();
        Track* voice = findTrack(project, "live.voice");
        if (voice != nullptr) voice->deviceIds = {"live.synth"};
        std::erase_if(project.devices, [](const Device& device) {
            return device.id != "live.synth";
        });
        for (Device& device : project.devices) device.parameters["release_ms"] = 500.0;
        return project;
    };
    LiveRuntime live;
    LiveRuntime reference;
    REQUIRE(live.publish_committed_snapshot(snapshot(makeProject(), "synth-only-r1")));
    REQUIRE(reference.publish_committed_snapshot(snapshot(makeProject(), "synth-only-r1")));
    CHECK(waitForActive(live, live.graph_status().request, "synth-only-r1"));
    CHECK(waitForActive(reference, reference.graph_status().request, "synth-only-r1"));
    REQUIRE(live.set_active_input_track("live.voice"));
    REQUIRE(reference.set_active_input_track("live.voice"));
    REQUIRE(live.play());
    REQUIRE(reference.play());

    std::array<float, kBlock> left{};
    std::array<float, kBlock> right{};
    std::array<float, kBlock> referenceLeft{};
    std::array<float, kBlock> referenceRight{};
    REQUIRE(processBlock(live, left, right));
    REQUIRE(processBlock(reference, referenceLeft, referenceRight));
    const auto maxDifference = [&] {
        float value = 0.0F;
        for (std::size_t i = 0; i < left.size(); ++i) {
            value = std::max(value, std::abs(left[i] - referenceLeft[i]));
            value = std::max(value, std::abs(right[i] - referenceRight[i]));
        }
        return value;
    };
    for (LiveRuntime* target : {&live, &reference}) {
        const std::uint32_t start =
            static_cast<std::uint32_t>(target->transport().monotonicFrame);
        REQUIRE(target->submit_midi_input(
            midiInput(0, start, 0, 1, MidiInputKind::noteOn, 2, 67, 108)));
        REQUIRE(target->submit_midi_input(
            midiInput(0, start, kBlock, 2, MidiInputKind::watermark)));
    }
    REQUIRE(processBlock(live, left, right));
    REQUIRE(processBlock(reference, referenceLeft, referenceRight));
    CHECK(maxDifference() < 1.0e-6F);
    CHECK(std::any_of(left.begin(), left.end(), [](float value) {
        return std::abs(value) > 1.0e-6F;
    }));

    Project update = makeProject();
    Device otherSynth = update.devices.front();
    otherSynth.id = "synth-only.unrelated";
    Track otherTrack;
    otherTrack.id = "synth-only.unrelated.track";
    otherTrack.name = "Unrelated";
    otherTrack.kind = TrackKind::instrument;
    otherTrack.order = 1;
    otherTrack.outputId = "live.master";
    otherTrack.deviceIds = {otherSynth.id};
    update.tracks.push_back(std::move(otherTrack));
    update.devices.push_back(std::move(otherSynth));
    REQUIRE(live.publish_committed_snapshot(snapshot(std::move(update), "synth-only-r2")));
    const std::uint64_t request = live.graph_status().request;
    CHECK(waitForCompile(live));
    bool adopted = false;
    for (int block = 0; block < 12; ++block) {
        REQUIRE(processBlock(live, left, right));
        REQUIRE(processBlock(reference, referenceLeft, referenceRight));
        CHECK(maxDifference() < 1.0e-5F);
        const LiveGraphStatus status = live.graph_status();
        if (status.activeRequest == request && status.activeRevision == "synth-only-r2") {
            adopted = true;
            break;
        }
    }
    CHECK(adopted);
    CHECK(live.stats().midiActiveNotes == 1);

    for (LiveRuntime* target : {&live, &reference}) {
        const std::uint32_t releaseFrame =
            static_cast<std::uint32_t>(target->transport().monotonicFrame);
        REQUIRE(target->submit_midi_input(
            midiInput(0, releaseFrame, 0, 3, MidiInputKind::noteOff, 2, 67, 0)));
        REQUIRE(target->submit_midi_input(
            midiInput(0, releaseFrame, kBlock, 4, MidiInputKind::watermark)));
    }
    REQUIRE(processBlock(live, left, right));
    REQUIRE(processBlock(reference, referenceLeft, referenceRight));
    CHECK(maxDifference() < 1.0e-5F);
    CHECK(live.stats().midiActiveNotes == 0);
}

TEST_CASE("unrelated structural graph edit keeps live MIDI held until note-off") {
    const auto makeProject = [] {
        Project project = makeLiveProject(1.0);
        project.clips.clear();
        project.patterns.clear();
        project.modulations.clear();
        for (Device& device : project.devices)
            if (device.id == "live.synth") device.parameters["release_ms"] = 500.0;
        return project;
    };
    LiveRuntime live;
    LiveRuntime reference;
    REQUIRE(live.publish_committed_snapshot(snapshot(makeProject(), "held-midi-r1")));
    REQUIRE(reference.publish_committed_snapshot(snapshot(makeProject(), "held-midi-r1")));
    CHECK(waitForActive(live, live.graph_status().request, "held-midi-r1"));
    CHECK(waitForActive(reference, reference.graph_status().request, "held-midi-r1"));
    REQUIRE(live.set_active_input_track("live.voice"));
    REQUIRE(reference.set_active_input_track("live.voice"));
    REQUIRE(live.play());
    REQUIRE(reference.play());

    std::array<float, kBlock> left{};
    std::array<float, kBlock> right{};
    std::array<float, kBlock> referenceLeft{};
    std::array<float, kBlock> referenceRight{};
    REQUIRE(processBlock(live, left, right));
    REQUIRE(processBlock(reference, referenceLeft, referenceRight));
    const auto peak = [&] {
        float value = 0.0F;
        for (std::size_t i = 0; i < left.size(); ++i)
            value = std::max(value, std::max(std::abs(left[i]), std::abs(right[i])));
        return value;
    };
    const auto maxDifference = [&] {
        float value = 0.0F;
        for (std::size_t i = 0; i < left.size(); ++i) {
            value = std::max(value, std::abs(left[i] - referenceLeft[i]));
            value = std::max(value, std::abs(right[i] - referenceRight[i]));
        }
        return value;
    };
    const std::uint32_t start = static_cast<std::uint32_t>(live.transport().monotonicFrame);
    for (LiveRuntime* target : {&live, &reference}) {
        REQUIRE(target->submit_midi_input(
            midiInput(0, start, 0, 1, MidiInputKind::noteOn, 2, 67, 108)));
        REQUIRE(target->submit_midi_input(
            midiInput(0, start, kBlock, 2, MidiInputKind::watermark)));
    }
    REQUIRE(processBlock(live, left, right));
    REQUIRE(processBlock(reference, referenceLeft, referenceRight));
    CHECK(maxDifference() < 1.0e-6F);
    CHECK(live.stats().midiActiveNotes == 1);
    REQUIRE(peak() > 1.0e-6F);

    const std::uint32_t sustainFrame =
        static_cast<std::uint32_t>(live.transport().monotonicFrame);
    for (LiveRuntime* target : {&live, &reference}) {
        REQUIRE(target->submit_midi_input(
            midiInput(0, sustainFrame, 0, 3, MidiInputKind::sustain, 2, 64, 127)));
        REQUIRE(target->submit_midi_input(
            midiInput(0, sustainFrame, kBlock, 4, MidiInputKind::watermark)));
    }
    REQUIRE(processBlock(live, left, right));
    REQUIRE(processBlock(reference, referenceLeft, referenceRight));
    CHECK(maxDifference() < 1.0e-6F);
    CHECK(live.stats().midiActiveNotes == 1);
    REQUIRE(peak() > 1.0e-6F);

    Project update = makeProject();
    Device otherSynth = update.devices.front();
    otherSynth.id = "unrelated.synth";
    Track otherTrack;
    otherTrack.id = "unrelated.track";
    otherTrack.name = "Unrelated";
    otherTrack.kind = TrackKind::instrument;
    otherTrack.order = 1;
    otherTrack.outputId = "live.master";
    otherTrack.deviceIds = {otherSynth.id};
    update.tracks.push_back(std::move(otherTrack));
    update.devices.push_back(std::move(otherSynth));
    REQUIRE(live.publish_committed_snapshot(snapshot(std::move(update), "held-midi-r2")));
    const std::uint64_t request = live.graph_status().request;
    CHECK(waitForCompile(live));

    bool adopted = false;
    bool stayedAudible = true;
    for (int block = 0; block < 12; ++block) {
        REQUIRE(processBlock(live, left, right));
        REQUIRE(processBlock(reference, referenceLeft, referenceRight));
        CHECK(maxDifference() < 1.0e-5F);
        stayedAudible = stayedAudible && peak() > 1.0e-6F;
        const LiveGraphStatus status = live.graph_status();
        if (status.activeRequest == request && status.activeRevision == "held-midi-r2") {
            adopted = true;
            break;
        }
    }
    CHECK(adopted);
    CHECK(stayedAudible);
    CHECK(live.stats().midiActiveNotes == 1);
    CHECK(live.transport().timelineFrame > kBlock);

    const std::uint32_t releaseFrame = static_cast<std::uint32_t>(live.transport().monotonicFrame);
    for (LiveRuntime* target : {&live, &reference}) {
        REQUIRE(target->submit_midi_input(
            midiInput(0, releaseFrame, 0, 5, MidiInputKind::noteOff, 2, 67, 0)));
        REQUIRE(target->submit_midi_input(
            midiInput(0, releaseFrame, kBlock, 6, MidiInputKind::watermark)));
    }
    REQUIRE(processBlock(live, left, right));
    REQUIRE(processBlock(reference, referenceLeft, referenceRight));
    CHECK(maxDifference() < 1.0e-5F);
    CHECK(live.stats().midiActiveNotes == 0);
    CHECK(live.transport().timelineFrame > kBlock);
    REQUIRE(peak() > 1.0e-6F);

    const std::uint32_t pedalReleaseFrame =
        static_cast<std::uint32_t>(live.transport().monotonicFrame);
    for (LiveRuntime* target : {&live, &reference}) {
        REQUIRE(target->submit_midi_input(
            midiInput(0, pedalReleaseFrame, 0, 7, MidiInputKind::sustain, 2, 64, 0)));
        REQUIRE(target->submit_midi_input(
            midiInput(0, pedalReleaseFrame, kBlock, 8, MidiInputKind::watermark)));
    }
    REQUIRE(processBlock(live, left, right));
    REQUIRE(processBlock(reference, referenceLeft, referenceRight));
    CHECK(maxDifference() < 1.0e-5F);
    CHECK(live.stats().midiActiveNotes == 0);
}

TEST_CASE("held keyboard voice survives an unrelated graph edit without retrigger") {
    const auto makeProject = [] {
        Project project = makeLiveProject(1.0);
        project.clips.clear();
        project.patterns.clear();
        project.modulations.clear();
        return project;
    };
    LiveRuntime live;
    LiveRuntime reference;
    REQUIRE(live.publish_committed_snapshot(snapshot(makeProject(), "keyboard-held-r1")));
    REQUIRE(reference.publish_committed_snapshot(snapshot(makeProject(), "keyboard-held-r1")));
    CHECK(waitForActive(live, live.graph_status().request, "keyboard-held-r1"));
    CHECK(waitForActive(reference, reference.graph_status().request, "keyboard-held-r1"));
    REQUIRE(live.set_active_input_track("live.voice"));
    REQUIRE(reference.set_active_input_track("live.voice"));
    REQUIRE(live.play());
    REQUIRE(reference.play());

    std::array<float, kBlock> left{};
    std::array<float, kBlock> right{};
    std::array<float, kBlock> referenceLeft{};
    std::array<float, kBlock> referenceRight{};
    REQUIRE(processBlock(live, left, right));
    REQUIRE(processBlock(reference, referenceLeft, referenceRight));
    const auto peak = [](const std::array<float, kBlock>& l,
                         const std::array<float, kBlock>& r) {
        float value = 0.0F;
        for (std::size_t i = 0; i < l.size(); ++i)
            value = std::max(value, std::max(std::abs(l[i]), std::abs(r[i])));
        return value;
    };
    const auto difference = [&] {
        float value = 0.0F;
        for (std::size_t i = 0; i < left.size(); ++i) {
            value = std::max(value, std::abs(left[i] - referenceLeft[i]));
            value = std::max(value, std::abs(right[i] - referenceRight[i]));
        }
        return value;
    };
    for (LiveRuntime* target : {&live, &reference})
        REQUIRE(target->submit_keyboard_note("live.voice", 69, 108, true));
    REQUIRE(processBlock(live, left, right));
    REQUIRE(processBlock(reference, referenceLeft, referenceRight));
    CHECK(difference() < 1.0e-6F);
    CHECK(live.stats().midiActiveNotes == 1);
    CHECK(peak(left, right) > 1.0e-6F);

    Project update = makeProject();
    Device otherSynth = update.devices.front();
    otherSynth.id = "keyboard.unrelated.synth";
    Track otherTrack;
    otherTrack.id = "keyboard.unrelated.track";
    otherTrack.name = "Unrelated";
    otherTrack.kind = TrackKind::instrument;
    otherTrack.order = 1;
    otherTrack.outputId = "live.master";
    otherTrack.deviceIds = {otherSynth.id};
    update.tracks.push_back(std::move(otherTrack));
    update.devices.push_back(std::move(otherSynth));
    REQUIRE(live.publish_committed_snapshot(snapshot(std::move(update), "keyboard-held-r2")));
    CHECK(waitForCompile(live));
    bool adopted = false;
    for (int block = 0; block < 12; ++block) {
        REQUIRE(processBlock(live, left, right));
        REQUIRE(processBlock(reference, referenceLeft, referenceRight));
        CHECK(difference() < 1.0e-5F);
        CHECK(peak(left, right) > 1.0e-6F);
        if (live.graph_status().activeRevision == "keyboard-held-r2") {
            adopted = true;
            break;
        }
    }
    CHECK(adopted);
    CHECK(live.stats().midiActiveNotes == 1);

    for (LiveRuntime* target : {&live, &reference})
        REQUIRE(target->release_keyboard_notes());
    REQUIRE(processBlock(live, left, right));
    REQUIRE(processBlock(reference, referenceLeft, referenceRight));
    CHECK(difference() < 1.0e-5F);
    CHECK(live.stats().midiActiveNotes == 0);
}

TEST_CASE("take records a deleted MIDI target release at the graph adoption frame") {
    const auto makeProject = [] {
        Project project = makeLiveProject(1.0);
        project.clips.clear();
        project.patterns.clear();
        project.modulations.clear();
        return project;
    };
    LiveRuntime live;
    REQUIRE(live.publish_committed_snapshot(snapshot(makeProject(), "take-release-r1")));
    CHECK(waitForActive(live, live.graph_status().request, "take-release-r1"));
    REQUIRE(live.set_active_input_track("live.voice"));
    REQUIRE(live.play());
    constexpr std::uint64_t takeId = 810;
    REQUIRE(live.begin_take(takeId));

    std::array<float, kBlock> left{};
    std::array<float, kBlock> right{};
    REQUIRE(processBlock(live, left, right));
    const std::uint32_t noteFrame =
        static_cast<std::uint32_t>(live.transport().monotonicFrame);
    REQUIRE(live.submit_midi_input(
        midiInput(0, noteFrame, 0, 1, MidiInputKind::noteOn, 2, 60, 100)));
    REQUIRE(live.submit_midi_input(
        midiInput(0, noteFrame, kBlock, 2, MidiInputKind::watermark)));
    REQUIRE(processBlock(live, left, right));
    REQUIRE(live.stats().midiActiveNotes == 1);
    std::vector<LiveTakeCaptureEvent> captured;
    LiveTakeCaptureEvent event;
    while (live.poll_take_capture(event)) captured.push_back(event);

    Project removed = makeProject();
    removed.tracks.erase(std::remove_if(removed.tracks.begin(), removed.tracks.end(),
        [](const Track& track) { return track.id == "live.voice"; }), removed.tracks.end());
    removed.devices.clear();
    REQUIRE(live.publish_committed_snapshot(snapshot(std::move(removed), "take-release-r2")));
    const std::uint64_t request = live.graph_status().request;
    REQUIRE(waitForCompile(live));

    bool adopted = false;
    bool releaseRecorded = false;
    std::uint64_t releaseFrame = 0;
    std::uint64_t releaseTimeline = 0;
    for (int block = 0; block < 16; ++block) {
        const LiveTransportSnapshot before = live.transport();
        REQUIRE(processBlock(live, left, right));
        while (live.poll_take_capture(event)) {
            if (!releaseRecorded &&
                event.captureKind == LiveTakeCaptureKind::midi &&
                event.midiKind == MidiInputKind::noteOff) {
                releaseFrame = before.monotonicFrame;
                releaseTimeline = before.timelineFrame;
                releaseRecorded = true;
            }
            captured.push_back(event);
        }
        const LiveGraphStatus status = live.graph_status();
        if (status.activeRequest == request &&
            status.activeRevision == "take-release-r2") {
            adopted = true;
            break;
        }
    }
    REQUIRE(adopted);
    REQUIRE(releaseRecorded);
    CHECK(live.stats().midiActiveNotes == 0);

    const std::uint32_t stopFrame =
        static_cast<std::uint32_t>(live.transport().monotonicFrame);
    REQUIRE(live.end_take(takeId));
    REQUIRE(live.submit_midi_input(
        midiInput(0, stopFrame, 0, 3, MidiInputKind::watermark)));
    REQUIRE(processBlock(live, left, right));
    while (live.poll_take_capture(event)) captured.push_back(event);
    REQUIRE(captured.size() == 4);
    CHECK(captured[0].captureKind == LiveTakeCaptureKind::startBoundary);
    CHECK(captured[1].captureKind == LiveTakeCaptureKind::midi);
    CHECK(captured[1].midiKind == MidiInputKind::noteOn);
    CHECK(captured[2].captureKind == LiveTakeCaptureKind::midi);
    CHECK(captured[2].midiKind == MidiInputKind::noteOff);
    CHECK(captured[2].monotonicFrame == releaseFrame);
    CHECK(captured[2].timelineFrame == releaseTimeline);
    CHECK(captured[3].captureKind == LiveTakeCaptureKind::stopBoundary);
}

TEST_CASE("take start boundary maps loop end to loop start when playback resumes") {
    LiveRuntime live;
    REQUIRE(live.publish_committed_snapshot(snapshot(makeLiveProject(1.0), "take-loop-end-r1")));
    CHECK(waitForActive(live, live.graph_status().request, "take-loop-end-r1"));
    REQUIRE(live.set_active_input_track("live.voice"));
    REQUIRE(live.set_loop({0, 256}));
    CHECK(waitForActive(live, live.graph_status().request, "take-loop-end-r1"));
    std::array<float, kBlock> left{};
    std::array<float, kBlock> right{};
    REQUIRE(live.play());
    REQUIRE(processBlock(live, left, right));
    REQUIRE(live.pause());
    REQUIRE(processBlock(live, left, right));
    REQUIRE(live.seek(256));
    const std::uint64_t seekRequest = live.graph_status().request;
    CHECK(waitForActive(live, seekRequest, "take-loop-end-r1"));
    REQUIRE(live.transport().timelineFrame == 256);

    constexpr std::uint64_t takeId = 811;
    REQUIRE(live.play());
    REQUIRE(live.begin_take(takeId));
    REQUIRE(processBlock(live, left, right));
    REQUIRE(live.end_take(takeId));
    REQUIRE(processBlock(live, left, right));

    std::vector<LiveTakeCaptureEvent> captured;
    LiveTakeCaptureEvent event;
    while (live.poll_take_capture(event)) captured.push_back(event);
    REQUIRE(captured.size() == 2);
    CHECK(captured[0].captureKind == LiveTakeCaptureKind::startBoundary);
    CHECK(captured[0].timelineFrame == 0);
    CHECK(captured[1].captureKind == LiveTakeCaptureKind::stopBoundary);
}

TEST_CASE("deleted MIDI target is safely released on source disconnect") {
    Project project = makeLiveProject(1.0);
    project.clips.clear();
    project.patterns.clear();
    for (Device& device : project.devices)
        if (device.id == "live.synth") device.parameters["release_ms"] = 250.0;
    LiveRuntime live;
    REQUIRE(live.publish_committed_snapshot(snapshot(std::move(project), "deleted-midi-r1")));
    CHECK(waitForActive(live, live.graph_status().request, "deleted-midi-r1"));
    REQUIRE(live.set_active_input_track("live.voice"));
    REQUIRE(live.play());

    std::array<float, kBlock> left{};
    std::array<float, kBlock> right{};
    REQUIRE(processBlock(live, left, right));
    const std::uint32_t start = static_cast<std::uint32_t>(live.transport().monotonicFrame);
    REQUIRE(live.submit_midi_input(
        midiInput(0, start, 0, 1, MidiInputKind::noteOn, 4, 60, 108)));
    REQUIRE(live.submit_midi_input(
        midiInput(0, start, kBlock, 2, MidiInputKind::watermark)));
    REQUIRE(processBlock(live, left, right));
    REQUIRE(live.stats().midiActiveNotes == 1);
    const std::uint64_t timelineBefore = live.transport().timelineFrame;

    Project removed = makeLiveProject(1.0);
    removed.clips.clear();
    removed.patterns.clear();
    removed.tracks.erase(std::remove_if(removed.tracks.begin(), removed.tracks.end(),
        [](const Track& track) { return track.id == "live.voice"; }), removed.tracks.end());
    removed.devices.clear();
    removed.modulations.clear();
    REQUIRE(live.publish_committed_snapshot(snapshot(std::move(removed), "deleted-midi-r2")));
    CHECK(waitForCompile(live));
    REQUIRE(live.disconnect_midi_source(0));

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    std::uint64_t previousTimeline = timelineBefore;
    bool timelineAdvancedNormally = true;
    bool adopted = false;
    do {
        REQUIRE(processBlock(live, left, right));
        const std::uint64_t timeline = live.transport().timelineFrame;
        timelineAdvancedNormally = timelineAdvancedNormally && timeline > previousTimeline;
        previousTimeline = timeline;
        adopted = live.graph_status().activeRevision == "deleted-midi-r2";
        if (!adopted) std::this_thread::sleep_for(std::chrono::microseconds(100));
    } while (!adopted && std::chrono::steady_clock::now() < deadline);
    CHECK(adopted);
    CHECK(timelineAdvancedNormally);
    CHECK(previousTimeline > timelineBefore);
    CHECK(live.stats().midiActiveNotes == 0);
    CHECK(live.stats().midiPanicReleases >= 1);
}

TEST_CASE("wet live voice defers unrelated graph adoption until a safe stop") {
    const auto makeWetProject = [] {
        Project project = makeLiveProject(1.0);
        project.clips.clear();
        project.patterns.clear();
        project.modulations.clear();
        Track* voice = findTrack(project, "live.voice");
        if (voice != nullptr) voice->deviceIds.push_back("live.delay");
        Device delay;
        delay.id = "live.delay";
        delay.kind = "delay";
        delay.parameters = {{"time_ms", 1.0}, {"feedback", 0.4}, {"wet", 0.5}};
        project.devices.push_back(std::move(delay));
        return project;
    };
    LiveRuntime live;
    LiveRuntime reference;
    REQUIRE(live.publish_committed_snapshot(snapshot(makeWetProject(), "wet-r1")));
    REQUIRE(reference.publish_committed_snapshot(snapshot(makeWetProject(), "wet-r1")));
    CHECK(waitForActive(live, live.graph_status().request, "wet-r1"));
    CHECK(waitForActive(reference, reference.graph_status().request, "wet-r1"));
    REQUIRE(live.set_active_input_track("live.voice"));
    REQUIRE(reference.set_active_input_track("live.voice"));
    REQUIRE(live.play());
    REQUIRE(reference.play());

    std::array<float, kBlock> left{};
    std::array<float, kBlock> right{};
    std::array<float, kBlock> referenceLeft{};
    std::array<float, kBlock> referenceRight{};
    REQUIRE(processBlock(live, left, right));
    REQUIRE(processBlock(reference, referenceLeft, referenceRight));
    const auto peak = [&] {
        float value = 0.0F;
        for (std::size_t i = 0; i < left.size(); ++i)
            value = std::max(value, std::max(std::abs(left[i]), std::abs(right[i])));
        return value;
    };
    const auto difference = [&] {
        float value = 0.0F;
        for (std::size_t i = 0; i < left.size(); ++i) {
            value = std::max(value, std::abs(left[i] - referenceLeft[i]));
            value = std::max(value, std::abs(right[i] - referenceRight[i]));
        }
        return value;
    };
    const std::uint32_t start = static_cast<std::uint32_t>(live.transport().monotonicFrame);
    for (LiveRuntime* target : {&live, &reference}) {
        REQUIRE(target->submit_midi_input(
            midiInput(0, start, 0, 1, MidiInputKind::noteOn, 2, 60, 108)));
        REQUIRE(target->submit_midi_input(
            midiInput(0, start, kBlock, 2, MidiInputKind::watermark)));
    }
    REQUIRE(processBlock(live, left, right));
    REQUIRE(processBlock(reference, referenceLeft, referenceRight));
    CHECK(difference() < 1.0e-6F);
    REQUIRE(peak() > 1.0e-6F);

    Project update = makeWetProject();
    Device otherSynth = update.devices.front();
    otherSynth.id = "wet.unrelated.synth";
    Track otherTrack;
    otherTrack.id = "wet.unrelated.track";
    otherTrack.name = "Unrelated";
    otherTrack.kind = TrackKind::instrument;
    otherTrack.order = 1;
    otherTrack.outputId = "live.master";
    otherTrack.deviceIds = {otherSynth.id};
    update.tracks.push_back(std::move(otherTrack));
    update.devices.push_back(std::move(otherSynth));
    REQUIRE(live.publish_committed_snapshot(snapshot(std::move(update), "wet-r2")));
    CHECK(waitForCompile(live));

    bool stayedOnOldGraph = true;
    for (int block = 0; block < 12; ++block) {
        REQUIRE(processBlock(live, left, right));
        REQUIRE(processBlock(reference, referenceLeft, referenceRight));
        CHECK(difference() < 1.0e-5F);
        stayedOnOldGraph = stayedOnOldGraph &&
            live.graph_status().activeRevision == "wet-r1" && peak() > 1.0e-6F;
    }
    CHECK(stayedOnOldGraph);
    CHECK(live.graph_status().requestedRevision == "wet-r2");
    CHECK(live.stats().midiActiveNotes == 1);

    const std::uint32_t noteOffFrame =
        static_cast<std::uint32_t>(live.transport().monotonicFrame);
    for (LiveRuntime* target : {&live, &reference}) {
        REQUIRE(target->submit_midi_input(
            midiInput(0, noteOffFrame, 0, 3, MidiInputKind::noteOff, 2, 60, 0)));
        REQUIRE(target->submit_midi_input(
            midiInput(0, noteOffFrame, kBlock, 4, MidiInputKind::watermark)));
    }
    REQUIRE(processBlock(live, left, right));
    REQUIRE(processBlock(reference, referenceLeft, referenceRight));
    CHECK(difference() < 1.0e-5F);
    CHECK(live.graph_status().activeRevision == "wet-r1");
    CHECK(live.stats().midiActiveNotes == 0);

    REQUIRE(live.stop(false));
    REQUIRE(reference.stop(false));
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    bool adopted = false;
    do {
        REQUIRE(processBlock(live, left, right));
        REQUIRE(processBlock(reference, referenceLeft, referenceRight));
        adopted = live.graph_status().activeRevision == "wet-r2";
        if (!adopted) std::this_thread::sleep_for(std::chrono::microseconds(100));
    } while (!adopted && std::chrono::steady_clock::now() < deadline);
    CHECK(adopted);
    CHECK(live.transport().state == LiveTransportSnapshot::State::stopped);
    CHECK(live.stats().midiActiveNotes == 0);
}

TEST_CASE("changed filter preroll defers live transfer until explicit stop") {
    const auto makeProject = [] {
        Project project = makeLiveProject(1.0);
        project.clips.clear();
        project.patterns.clear();
        project.modulations.clear();
        for (Device& device : project.devices)
            if (device.id == "live.synth") device.parameters["release_ms"] = 500.0;
        return project;
    };
    LiveRuntime live;
    LiveRuntime reference;
    REQUIRE(live.publish_committed_snapshot(snapshot(makeProject(), "filter-r1")));
    REQUIRE(reference.publish_committed_snapshot(snapshot(makeProject(), "filter-r1")));
    CHECK(waitForActive(live, live.graph_status().request, "filter-r1"));
    CHECK(waitForActive(reference, reference.graph_status().request, "filter-r1"));
    REQUIRE(live.set_active_input_track("live.voice"));
    REQUIRE(reference.set_active_input_track("live.voice"));
    REQUIRE(live.play());
    REQUIRE(reference.play());

    std::array<float, kBlock> left{};
    std::array<float, kBlock> right{};
    std::array<float, kBlock> referenceLeft{};
    std::array<float, kBlock> referenceRight{};
    REQUIRE(processBlock(live, left, right));
    REQUIRE(processBlock(reference, referenceLeft, referenceRight));
    const auto difference = [&] {
        float value = 0.0F;
        for (std::size_t i = 0; i < left.size(); ++i) {
            value = std::max(value, std::abs(left[i] - referenceLeft[i]));
            value = std::max(value, std::abs(right[i] - referenceRight[i]));
        }
        return value;
    };
    const auto peak = [&] {
        float value = 0.0F;
        for (std::size_t i = 0; i < left.size(); ++i)
            value = std::max(value, std::max(std::abs(left[i]), std::abs(right[i])));
        return value;
    };
    for (LiveRuntime* target : {&live, &reference}) {
        const std::uint32_t start =
            static_cast<std::uint32_t>(target->transport().monotonicFrame);
        REQUIRE(target->submit_midi_input(
            midiInput(0, start, 0, 1, MidiInputKind::noteOn, 2, 60, 108)));
        REQUIRE(target->submit_midi_input(
            midiInput(0, start, kBlock, 2, MidiInputKind::watermark)));
    }
    REQUIRE(processBlock(live, left, right));
    REQUIRE(processBlock(reference, referenceLeft, referenceRight));
    CHECK(difference() < 1.0e-6F);
    REQUIRE(peak() > 1.0e-6F);
    CHECK(live.stats().midiActiveNotes == 1);

    Project update = makeProject();
    Device* filter = findDevice(update, "live.filter");
    REQUIRE(filter != nullptr);
    filter->parameters["cutoff"] = 4'000.0;
    Device otherSynth = update.devices.front();
    otherSynth.id = "filter.unrelated.synth";
    Track otherTrack;
    otherTrack.id = "filter.unrelated.track";
    otherTrack.name = "Unrelated";
    otherTrack.kind = TrackKind::instrument;
    otherTrack.order = 1;
    otherTrack.outputId = "live.master";
    otherTrack.deviceIds = {otherSynth.id};
    update.tracks.push_back(std::move(otherTrack));
    update.devices.push_back(std::move(otherSynth));
    REQUIRE(live.publish_committed_snapshot(snapshot(std::move(update), "filter-r2")));
    CHECK(waitForCompile(live));
    for (int block = 0; block < 12; ++block) {
        REQUIRE(processBlock(live, left, right));
        REQUIRE(processBlock(reference, referenceLeft, referenceRight));
        CHECK(difference() < 1.0e-5F);
        CHECK(live.graph_status().activeRevision == "filter-r1");
        REQUIRE(peak() > 1.0e-6F);
    }
    CHECK(live.graph_status().requestedRevision == "filter-r2");
    CHECK(live.stats().midiActiveNotes == 1);

    for (LiveRuntime* target : {&live, &reference}) {
        const std::uint32_t noteOffFrame =
            static_cast<std::uint32_t>(target->transport().monotonicFrame);
        REQUIRE(target->submit_midi_input(
            midiInput(0, noteOffFrame, 0, 3, MidiInputKind::noteOff, 2, 60, 0)));
        REQUIRE(target->submit_midi_input(
            midiInput(0, noteOffFrame, kBlock, 4, MidiInputKind::watermark)));
    }
    REQUIRE(processBlock(live, left, right));
    REQUIRE(processBlock(reference, referenceLeft, referenceRight));
    CHECK(difference() < 1.0e-5F);
    CHECK(live.graph_status().activeRevision == "filter-r1");
    CHECK(live.stats().midiActiveNotes == 0);

    REQUIRE(live.stop(false));
    REQUIRE(reference.stop(false));
    std::uint64_t previousMonotonic = live.transport().monotonicFrame;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    bool adopted = false;
    do {
        REQUIRE(processBlock(live, left, right));
        REQUIRE(processBlock(reference, referenceLeft, referenceRight));
        const std::uint64_t monotonic = live.transport().monotonicFrame;
        CHECK(monotonic >= previousMonotonic);
        previousMonotonic = monotonic;
        adopted = live.graph_status().activeRevision == "filter-r2";
        if (!adopted) std::this_thread::sleep_for(std::chrono::microseconds(100));
    } while (!adopted && std::chrono::steady_clock::now() < deadline);
    CHECK(adopted);
    CHECK(live.transport().state == LiveTransportSnapshot::State::stopped);
    const auto parameters = live.parameter_snapshots();
    const auto cutoff = std::find_if(parameters.begin(), parameters.end(), [](const auto& item) {
        return item.target.address.deviceId == "live.filter" &&
               item.target.address.key == "cutoff";
    });
    REQUIRE(cutoff != parameters.end());
    CHECK(cutoff->baseValue == doctest::Approx(4'000.0).epsilon(1e-5));
}

TEST_CASE("MIDI monitor can be paused independently and disconnect releases held notes") {
    LiveRuntime live;
    REQUIRE(live.publish_committed_snapshot(snapshot(makeLiveProject(1.0), "midi-r1")));
    CHECK(waitForActive(live, live.graph_status().request, "midi-r1"));
    REQUIRE(live.set_active_input_track("live.voice"));
    REQUIRE(live.set_midi_monitor_enabled(false));
    REQUIRE(live.submit_midi_input(
        midiInput(0, 0, 0, 1, MidiInputKind::noteOn, 2, 60, 100)));
    REQUIRE(live.submit_midi_input(
        midiInput(0, 0, kBlock, 2, MidiInputKind::watermark)));

    std::array<float, kBlock> left{};
    std::array<float, kBlock> right{};
    REQUIRE(processBlock(live, left, right));
    CHECK(std::all_of(left.begin(), left.end(), [](float sample) { return sample == 0.0F; }));
    CHECK(live.stats().midiActiveNotes == 1);

    REQUIRE(live.set_midi_monitor_enabled(true));
    REQUIRE(live.submit_midi_input(
        midiInput(0, kBlock, 0, 3, MidiInputKind::noteOn, 2, 64, 110)));
    REQUIRE(live.submit_midi_input(
        midiInput(0, kBlock, kBlock, 4, MidiInputKind::watermark)));
    REQUIRE(processBlock(live, left, right));
    CHECK(std::any_of(left.begin(), left.end(), [](float sample) { return std::abs(sample) > 1.0e-6F; }));
    CHECK(live.stats().midiActiveNotes == 2);
    CHECK(live.stats().midiInputAppliedEvents >= 1);

    REQUIRE(live.disconnect_midi_source(0));
    REQUIRE(processBlock(live, left, right));
    CHECK(live.stats().midiActiveNotes == 0);
    CHECK(live.stats().midiPanicReleases >= 2);
}

TEST_CASE("take captures paired channels and loop passes and excludes the stop-frame event") {
    LiveRuntime live;
    REQUIRE(live.publish_committed_snapshot(snapshot(makeLiveProject(1.0), "take-r1")));
    CHECK(waitForActive(live, live.graph_status().request, "take-r1"));
    REQUIRE(live.set_loop({0, 256}));
    CHECK(waitForActive(live, live.graph_status().request, "take-r1"));
    REQUIRE(live.set_active_input_track("live.voice"));
    REQUIRE(live.play());
    std::array<float, kBlock> left{};
    std::array<float, kBlock> right{};
    REQUIRE(processBlock(live, left, right));
    CHECK(live.transport().timelineFrame == 128);
    const std::uint64_t takeStartMonotonic = live.transport().monotonicFrame;

    constexpr std::uint64_t takeId = 77;
    REQUIRE(live.begin_take(takeId));
    REQUIRE(live.submit_midi_input(
        midiInput(0, 128, 32, 1, MidiInputKind::noteOn, 7, 60, 90)));
    REQUIRE(live.submit_midi_input(
        midiInput(0, 128, kBlock, 2, MidiInputKind::watermark)));
    REQUIRE(live.submit_midi_input(
        midiInput(0, 128, 112, 3, MidiInputKind::noteOff, 7, 60, 0)));
    REQUIRE(live.submit_midi_input(
        midiInput(0, 128, kBlock, 4, MidiInputKind::watermark)));
    REQUIRE(processBlock(live, left, right));

    REQUIRE(live.submit_midi_input(
        midiInput(0, 256, 44, 5, MidiInputKind::noteOn, 7, 62, 100)));
    REQUIRE(live.submit_midi_input(
        midiInput(0, 256, 94, 6, MidiInputKind::noteOff, 7, 62, 0)));
    REQUIRE(live.submit_midi_input(
        midiInput(0, 256, kBlock, 7, MidiInputKind::watermark)));
    REQUIRE(processBlock(live, left, right));
    CHECK(live.transport().loopPass == 1);

    REQUIRE(live.end_take(takeId));
    REQUIRE(live.submit_midi_input(
        midiInput(0, 384, 0, 8, MidiInputKind::noteOn, 7, 65, 80)));
    REQUIRE(live.submit_midi_input(
        midiInput(0, 384, kBlock, 9, MidiInputKind::watermark)));
    REQUIRE(processBlock(live, left, right));
    CHECK_FALSE(live.stats().takeCaptureActive);

    std::vector<LiveTakeCaptureEvent> captured;
    LiveTakeCaptureEvent event;
    while (live.poll_take_capture(event)) captured.push_back(event);
    REQUIRE(captured.size() == 6);
    CHECK(captured.front().captureKind == LiveTakeCaptureKind::startBoundary);
    CHECK(captured.front().monotonicFrame == takeStartMonotonic);
    CHECK(captured.front().timelineFrame == 128);
    CHECK(captured.back().captureKind == LiveTakeCaptureKind::stopBoundary);
    const std::uint64_t stopFrame = takeStartMonotonic + 2U * kBlock;
    CHECK(captured.back().monotonicFrame == stopFrame);
    CHECK(captured.back().loopPass == 1);
    CHECK(std::is_sorted(captured.begin(), captured.end(), [](const auto& a, const auto& b) {
        return a.sequence < b.sequence;
    }));

    std::array<std::uint64_t, 2> noteTokens{};
    std::array<std::uint64_t, 2> noteOnPasses{};
    std::size_t noteOns = 0;
    std::size_t noteOffs = 0;
    for (const LiveTakeCaptureEvent& capturedEvent : captured) {
        if (capturedEvent.captureKind != LiveTakeCaptureKind::midi) continue;
        CHECK(capturedEvent.sourceSlot == 0);
        CHECK(capturedEvent.channel == 7);
        CHECK(capturedEvent.monotonicFrame < stopFrame);
        if (capturedEvent.midiKind == MidiInputKind::noteOn) {
            REQUIRE(noteOns < noteTokens.size());
            noteTokens[noteOns] = capturedEvent.token;
            noteOnPasses[noteOns] = capturedEvent.loopPass;
            CHECK(capturedEvent.token != 0);
            if (noteOns == 0) {
                CHECK(capturedEvent.monotonicFrame == takeStartMonotonic + 32U);
                CHECK(capturedEvent.timelineFrame == 160);
            } else {
                CHECK(capturedEvent.monotonicFrame == takeStartMonotonic + 172U);
                CHECK(capturedEvent.timelineFrame == 44);
            }
            ++noteOns;
        } else if (capturedEvent.midiKind == MidiInputKind::noteOff) {
            REQUIRE(noteOffs < noteTokens.size());
            CHECK(capturedEvent.token == noteTokens[noteOffs]);
            if (noteOffs == 0) {
                CHECK(capturedEvent.monotonicFrame == takeStartMonotonic + 112U);
                CHECK(capturedEvent.timelineFrame == 240);
            } else {
                CHECK(capturedEvent.monotonicFrame == takeStartMonotonic + 222U);
                CHECK(capturedEvent.timelineFrame == 94);
            }
            ++noteOffs;
        }
    }
    CHECK(noteOns == 2);
    CHECK(noteOffs == 2);
    CHECK(noteOnPasses[0] == 0);
    CHECK(noteOnPasses[1] == 1);
    CHECK(std::none_of(captured.begin(), captured.end(), [](const auto& item) {
        return item.captureKind == LiveTakeCaptureKind::midi &&
               item.midiKind == MidiInputKind::noteOn && item.pitch == 65;
    }));

    REQUIRE(live.disconnect_midi_source(0));
    REQUIRE(processBlock(live, left, right));
    CHECK(live.stats().midiActiveNotes == 0);
}

TEST_CASE("metronome click is monitor-only and lands on the exact beat sample") {
    Project project = makeLiveProject(1.0);
    Track* voice = findTrack(project, "live.voice");
    REQUIRE(voice != nullptr);
    voice->muted = true;

    LiveRuntime live;
    REQUIRE(live.publish_committed_snapshot(snapshot(std::move(project), "metro-r1")));
    CHECK(waitForActive(live, live.graph_status().request, "metro-r1"));
    REQUIRE(live.seek(23'936));
    CHECK(waitForActive(live, live.graph_status().request, "metro-r1"));
    CHECK(live.transport().timelineFrame == 23'936);
    REQUIRE(live.set_metronome_enabled(true));
    REQUIRE(live.play());

    std::array<float, kBlock> left{};
    std::array<float, kBlock> right{};
    REQUIRE(processBlock(live, left, right));
    CHECK(live.stats().metronomeClicks == 1);
    CHECK(std::all_of(left.begin(), left.begin() + 64,
                      [](float sample) { return sample == 0.0F; }));
    CHECK(std::any_of(left.begin() + 64, left.end(),
                      [](float sample) { return std::abs(sample) > 1.0e-6F; }));
    CHECK(live.transport().timelineFrame == 24'064);
}
TEST_CASE("accepted critical note-off is captured before its source watermark stop boundary") {
    LiveRuntime live;
    REQUIRE(live.publish_committed_snapshot(snapshot(makeLiveProject(1.0), "watermark-r1")));
    CHECK(waitForActive(live, live.graph_status().request, "watermark-r1"));
    REQUIRE(live.set_active_input_track("live.voice"));
    REQUIRE(live.begin_take(91));
    REQUIRE(live.submit_midi_input(
        midiInput(0, 0, 0, 1, MidiInputKind::noteOn, 3, 60, 100)));
    REQUIRE(live.submit_midi_input(
        midiInput(0, 0, kBlock, 2, MidiInputKind::watermark)));

    std::array<float, kBlock> left{};
    std::array<float, kBlock> right{};
    REQUIRE(processBlock(live, left, right));
    REQUIRE(live.end_take(91));
    REQUIRE(live.submit_midi_input(
        midiInput(0, 0, 120, 3, MidiInputKind::noteOff, 3, 60, 0)));
    REQUIRE(live.submit_midi_input(
        midiInput(0, 0, kBlock, 4, MidiInputKind::watermark)));
    REQUIRE(processBlock(live, left, right));

    std::vector<LiveTakeCaptureEvent> captured;
    LiveTakeCaptureEvent event;
    while (live.poll_take_capture(event)) captured.push_back(event);
    REQUIRE(captured.size() == 4);
    CHECK(captured[0].captureKind == LiveTakeCaptureKind::startBoundary);
    CHECK(captured[1].captureKind == LiveTakeCaptureKind::midi);
    CHECK(captured[1].midiKind == MidiInputKind::noteOn);
    CHECK(captured[2].captureKind == LiveTakeCaptureKind::midi);
    CHECK(captured[2].midiKind == MidiInputKind::noteOff);
    CHECK(captured[2].token == captured[1].token);
    CHECK(captured[2].monotonicFrame < captured[3].monotonicFrame);
    CHECK(captured[3].captureKind == LiveTakeCaptureKind::stopBoundary);
}

TEST_CASE("source terminal unblocks take and captures an ordered source-end marker") {
    LiveRuntime live;
    REQUIRE(live.publish_committed_snapshot(snapshot(makeLiveProject(1.0), "terminal-r1")));
    CHECK(waitForActive(live, live.graph_status().request, "terminal-r1"));
    REQUIRE(live.set_active_input_track("live.voice"));
    REQUIRE(live.begin_take(92));
    REQUIRE(live.submit_midi_input(
        midiInput(0, 0, 64, 1, MidiInputKind::watermark)));

    std::array<float, kBlock> left{};
    std::array<float, kBlock> right{};
    REQUIRE(processBlock(live, left, right));
    REQUIRE(live.end_take(92));
    MidiInputEvent terminated =
        midiInput(0, 0, 64, 2, MidiInputKind::sourceTerminated);
    terminated.terminationReason = MidiSourceTerminationReason::disconnected;
    REQUIRE(live.submit_midi_input(terminated));
    REQUIRE(processBlock(live, left, right));
    CHECK_FALSE(live.stats().takeCaptureActive);

    std::vector<LiveTakeCaptureEvent> captured;
    LiveTakeCaptureEvent event;
    while (live.poll_take_capture(event)) captured.push_back(event);
    REQUIRE(captured.size() == 3);
    CHECK(captured[0].captureKind == LiveTakeCaptureKind::startBoundary);
    CHECK(captured[1].captureKind == LiveTakeCaptureKind::sourceTerminal);
    CHECK(captured[1].sourceSlot == 0);
    CHECK(captured[1].terminationReason == MidiSourceTerminationReason::disconnected);
    CHECK(captured[2].captureKind == LiveTakeCaptureKind::stopBoundary);
    CHECK(captured[2].sourceTerminal);
    CHECK(captured[2].terminationReason == MidiSourceTerminationReason::disconnected);
    CHECK_FALSE(captured[2].partial);
}

TEST_CASE("capture loss is emitted before stop and marks the take partial with exact source range") {
    LiveRuntime live;
    REQUIRE(live.publish_committed_snapshot(snapshot(makeLiveProject(1.0), "gap-r1")));
    CHECK(waitForActive(live, live.graph_status().request, "gap-r1"));
    REQUIRE(live.set_active_input_track("live.voice"));
    REQUIRE(live.begin_take(93));
    REQUIRE(live.submit_midi_input(
        midiInput(0, 0, 16, 1, MidiInputKind::noteOn, 5, 60, 90)));
    MidiInputEvent loss = midiInput(0, 0, 48, 4, MidiInputKind::captureLoss);
    loss.lossStartFrame = 32;
    loss.lossEndFrame = 48;
    loss.lossFirstSequence = 2;
    loss.lossLastSequence = 3;
    loss.droppedEventCount = 2;
    loss.droppedEventCountExact = true;
    loss.lossReason = MidiCaptureLossReason::eventLimit;
    REQUIRE(live.submit_midi_input(loss));
    REQUIRE(live.submit_midi_input(
        midiInput(0, 0, kBlock, 5, MidiInputKind::watermark)));

    std::array<float, kBlock> left{};
    std::array<float, kBlock> right{};
    REQUIRE(processBlock(live, left, right));
    REQUIRE(live.end_take(93));
    REQUIRE(processBlock(live, left, right));
    CHECK_FALSE(live.stats().takeCaptureActive);

    std::vector<LiveTakeCaptureEvent> captured;
    LiveTakeCaptureEvent event;
    while (live.poll_take_capture(event)) captured.push_back(event);
    REQUIRE(captured.size() == 4);
    CHECK(captured[0].captureKind == LiveTakeCaptureKind::startBoundary);
    CHECK(captured[1].captureKind == LiveTakeCaptureKind::midi);
    CHECK(captured[2].captureKind == LiveTakeCaptureKind::overflow);
    CHECK(captured[2].partial);
    CHECK(captured[2].droppedEvents == 2);
    CHECK(captured[2].droppedEventsExact);
    CHECK(captured[2].lossStartFrame == 32);
    CHECK(captured[2].lossEndFrame == 48);
    CHECK(captured[2].lossFirstSequence == 2);
    CHECK(captured[2].lossLastSequence == 3);
    CHECK(captured[2].lossReason == MidiCaptureLossReason::eventLimit);
    CHECK(captured[3].captureKind == LiveTakeCaptureKind::stopBoundary);
    CHECK(captured[3].partial);
    CHECK(captured[3].droppedEvents == 2);
}

TEST_CASE("interrupted take finalizes without another callback, including pending begin and end") {
    {
        LiveRuntime live;
        REQUIRE(live.publish_committed_snapshot(snapshot(makeLiveProject(1.0), "finalize-r1")));
        CHECK(waitForActive(live, live.graph_status().request, "finalize-r1"));
        REQUIRE(live.set_active_input_track("live.voice"));
        REQUIRE(live.begin_take(94));
        REQUIRE(live.submit_midi_input(
            midiInput(0, 0, 0, 1, MidiInputKind::noteOn, 6, 60, 100)));
        REQUIRE(live.submit_midi_input(
            midiInput(0, 0, kBlock, 2, MidiInputKind::watermark)));

        std::array<float, kBlock> left{};
        std::array<float, kBlock> right{};
        REQUIRE(processBlock(live, left, right));
        const LiveTransportSnapshot last = live.transport();
        REQUIRE(live.end_take(94));
        REQUIRE(live.finalize_interrupted_take(94));
        CHECK_FALSE(live.stats().takeCaptureActive);
        CHECK(live.stats().midiActiveNotes == 0);
        CHECK(live.transport().monotonicFrame == last.monotonicFrame);

        std::vector<LiveTakeCaptureEvent> captured;
        LiveTakeCaptureEvent event;
        while (live.poll_take_capture(event)) captured.push_back(event);
        REQUIRE(captured.size() == 3);
        CHECK(captured[0].captureKind == LiveTakeCaptureKind::startBoundary);
        CHECK(captured[1].captureKind == LiveTakeCaptureKind::midi);
        CHECK(captured[1].midiKind == MidiInputKind::noteOn);
        CHECK(captured[2].captureKind == LiveTakeCaptureKind::stopBoundary);
        CHECK(captured[2].interrupted);
        CHECK(captured[2].partial);
        CHECK(captured[2].monotonicFrame == last.monotonicFrame);
        CHECK(captured[2].timelineFrame == last.timelineFrame);
        CHECK(captured[2].loopPass == last.loopPass);
        CHECK(std::none_of(captured.begin(), captured.end(), [](const auto& item) {
            return item.captureKind == LiveTakeCaptureKind::midi &&
                   item.midiKind == MidiInputKind::noteOff;
        }));
    }
    {
        LiveRuntime live;
        REQUIRE(live.publish_committed_snapshot(snapshot(makeLiveProject(1.0), "pending-r1")));
        CHECK(waitForActive(live, live.graph_status().request, "pending-r1"));
        REQUIRE(live.set_active_input_track("live.voice"));
        const LiveTransportSnapshot last = live.transport();
        REQUIRE(live.begin_take(95));
        REQUIRE(live.end_take(95));
        REQUIRE(live.finalize_interrupted_take(95));
        std::vector<LiveTakeCaptureEvent> captured;
        LiveTakeCaptureEvent event;
        while (live.poll_take_capture(event)) captured.push_back(event);
        REQUIRE(captured.size() == 2);
        CHECK(captured[0].captureKind == LiveTakeCaptureKind::startBoundary);
        CHECK(captured[1].captureKind == LiveTakeCaptureKind::stopBoundary);
        CHECK(captured[1].interrupted);
        CHECK(captured[1].partial);
        CHECK(captured[0].monotonicFrame == last.monotonicFrame);
        CHECK(captured[1].monotonicFrame == last.monotonicFrame);
    }
}

TEST_CASE("changing MIDI arm route does not panic arrangement notes on the new target") {
    Project project = makeLiveProject(1.0);
    Track* firstVoice = findTrack(project, "live.voice");
    REQUIRE(firstVoice != nullptr);
    firstVoice->muted = true;

    Track secondVoice;
    secondVoice.id = "live.voice2";
    secondVoice.name = "Second Voice";
    secondVoice.kind = TrackKind::instrument;
    secondVoice.order = 1;
    secondVoice.outputId = "live.master";
    secondVoice.deviceIds = {"route.synth", "route.env", "route.filter"};
    project.tracks.push_back(secondVoice);

    Device synth;
    synth.id = "route.synth";
    synth.kind = "synth";
    synth.seed = 234;
    synth.parameters = {{"level", 1.0}, {"unison", 1.0}, {"detune_cents", 0.0},
                        {"stereo_width", 0.0}, {"attack_ms", 0.0}, {"decay_ms", 0.0},
                        {"sustain", 1.0}, {"release_ms", 0.0}, {"sub_level", 0.0},
                        {"oscillator2_level", 0.0}, {"waveform", 4.0}};
    Device envelope;
    envelope.id = "route.env";
    envelope.kind = "envelope";
    envelope.parameters = {{"attack_ms", 2.0}, {"release_ms", 150.0}};
    Device filter;
    filter.id = "route.filter";
    filter.kind = "filter";
    filter.parameters = {{"cutoff", 12'000.0}, {"depth_octaves", 0.0}};
    project.devices.push_back(synth);
    project.devices.push_back(envelope);
    project.devices.push_back(filter);

    Pattern pattern;
    pattern.id = "route.pattern";
    pattern.name = "arrangement note";
    pattern.loopDuration = MusicalTime{8, 1};
    Note note;
    note.id = "route.note";
    note.pitch = 67;
    note.length = MusicalTime{8, 1};
    note.velocity = 1.0;
    pattern.notes.push_back(note);
    project.patterns.push_back(pattern);
    Clip clip;
    clip.id = "route.clip";
    clip.trackId = "live.voice2";
    clip.length = MusicalTime{8, 1};
    clip.patternId = "route.pattern";
    project.clips.push_back(clip);

    LiveRuntime live;
    REQUIRE(live.publish_committed_snapshot(snapshot(std::move(project), "route-r1")));
    CHECK(waitForActive(live, live.graph_status().request, "route-r1"));
    REQUIRE(live.set_active_input_track("live.voice"));
    REQUIRE(live.play());
    std::array<float, kBlock> left{};
    std::array<float, kBlock> right{};
    REQUIRE(processBlock(live, left, right));
    CHECK(std::any_of(left.begin(), left.end(),
                      [](float sample) { return std::abs(sample) > 1.0e-6F; }));

    REQUIRE(live.set_active_input_track("live.voice2"));
    REQUIRE(processBlock(live, left, right));
    CHECK(std::any_of(left.begin(), left.end(),
                      [](float sample) { return std::abs(sample) > 1.0e-6F; }));
    CHECK(live.stats().midiInputAppliedEvents == 0);
}
TEST_CASE("Live consumes main and monitor Engine faults and retains IDs across physical retirement") {
    auto samples = std::make_shared<std::vector<Stereo>>(
        16'384, Stereo{std::numeric_limits<float>::max(),
                       std::numeric_limits<float>::max()});
    std::array<Asset, 2> assets{};
    std::array<std::string, 2> rackIds{
        "fault.rack.a", "fault.rack.b"};
    for (std::size_t index = 0; index < assets.size(); ++index) {
        assets[index].id = index == 0 ? "fault.asset.a" : "fault.asset.b";
        assets[index].contentHash = index == 0 ? "fault-fixture-a" : "fault-fixture-b";
        assets[index].mediaType = "audio/wav";
        assets[index].uri = "memory:fault";
        assets[index].sampleRate = 48'000;
        assets[index].channels = 2;
        assets[index].frames = samples->size();
    }

    Project project;
    project.id = "fault.live.project";
    project.name = "Live DSP fault diagnosis";
    project.sampleRate = 48'000;
    project.tempoMap = {{MusicalTime{0, 1}, 120.0, {}}};
    Track master;
    master.id = "fault.master";
    master.kind = TrackKind::master;
    master.order = 100;
    Track drums;
    drums.id = "fault.drums";
    drums.kind = TrackKind::instrument;
    drums.order = 0;
    drums.outputId = master.id;
    drums.deviceIds = {rackIds[0], rackIds[1]};
    project.tracks = {master, drums};
    project.assets.assign(assets.begin(), assets.end());
    for (std::size_t index = 0; index < assets.size(); ++index) {
        Device rack;
        rack.id = rackIds[index];
        rack.kind = "drums";
        rack.assetIds = {assets[index].id};
        SamplePad pad;
        pad.id = index == 0 ? "fault.pad.a" : "fault.pad.b";
        pad.key = 60;
        pad.assetId = assets[index].id;
        pad.endFrame = samples->size();
        pad.rootKey = 60;
        pad.gain = 4.0;
        rack.pads.push_back(pad);
        project.devices.push_back(rack);
    }
    Pattern pattern;
    pattern.id = "fault.pattern";
    pattern.loopDuration = MusicalTime{8, 1};
    Note note;
    note.id = "fault.note";
    note.start = MusicalTime{0, 1};
    note.length = MusicalTime{8, 1};
    note.pitch = 60;
    note.velocity = 1.0;
    pattern.notes.push_back(note);
    project.patterns.push_back(pattern);
    Clip clip;
    clip.id = "fault.clip";
    clip.trackId = drums.id;
    clip.length = MusicalTime{8, 1};
    clip.patternId = pattern.id;
    project.clips.push_back(clip);

    const auto makeFaultSnapshot = [&](const Project& source, std::string revision) {
        LiveCommittedSnapshot committed = snapshot(source, std::move(revision));
        committed.compileOptions.engine.faultEventCapacity = 1;
        for (const Asset& asset : assets)
            committed.compileOptions.assets.push_back(AudioAssetView{
                asset.id, samples->data(), samples->size(), 48'000});
        committed.compileOptions.assetOwner = samples;
        return committed;
    };
    const auto waitForFault = [](LiveRuntime& live) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        LiveFaultDiagnostics diagnostics;
        do {
            diagnostics = live.fault_diagnostics();
            if (diagnostics.total != 0) return diagnostics;
            std::this_thread::yield();
        } while (std::chrono::steady_clock::now() < deadline);
        return diagnostics;
    };
    struct ConcurrentReadResult {
        bool inputReady{true};
        bool processed{true};
        bool ordered{true};
        bool readDuringProcessing{};
        std::uint64_t readCount{};
    };
    const auto exerciseConcurrentReads = [](LiveRuntime& live, bool sendMidi) {
        ConcurrentReadResult result;
        if (sendMidi) {
            if (!live.set_active_input_track("fault.drums") ||
                !live.submit_midi_input(midiInput(
                    0, 0, 0, 1, MidiInputKind::noteOn, 0, 60, 127)) ||
                !live.submit_midi_input(midiInput(
                    0, 0, kBlock, 2, MidiInputKind::watermark)))
                result.inputReady = false;
        } else if (!live.play()) {
            result.inputReady = false;
        }
        std::atomic<bool> finished{};
        std::atomic<bool> processing{};
        std::atomic<bool> readerReady{};
        std::atomic<bool> readDuringProcessing{};
        std::atomic<bool> ordered{true};
        std::atomic<std::uint64_t> reads{};
        std::thread reader([&] {
            std::uint64_t previousTotal = 0;
            const auto observe = [&] {
                const LiveFaultDiagnostics diagnostics = live.fault_diagnostics();
                if (diagnostics.total < previousTotal ||
                    (diagnostics.total != 0 && diagnostics.recent.empty() &&
                     diagnostics.diagnosticDrops == 0) ||
                    (!diagnostics.recent.empty() &&
                     diagnostics.recent.back().sequence > diagnostics.total))
                    ordered.store(false, std::memory_order_relaxed);
                previousTotal = diagnostics.total;
                reads.fetch_add(1, std::memory_order_relaxed);
                if (processing.load(std::memory_order_acquire))
                    readDuringProcessing.store(true, std::memory_order_release);
            };
            observe();
            readerReady.store(true, std::memory_order_release);
            while (!finished.load(std::memory_order_acquire)) {
                observe();
            }
        });
        while (!readerReady.load(std::memory_order_acquire))
            std::this_thread::yield();
        std::array<float, kBlock> left{};
        std::array<float, kBlock> right{};
        if (!processBlock(live, left, right)) result.processed = false;
        processing.store(true, std::memory_order_release);
        const auto readDeadline = std::chrono::steady_clock::now() +
            std::chrono::seconds(2);
        while (!readDuringProcessing.load(std::memory_order_acquire) &&
               std::chrono::steady_clock::now() < readDeadline) {
            if (!processBlock(live, left, right)) result.processed = false;
            std::this_thread::yield();
        }
        result.readDuringProcessing =
            readDuringProcessing.load(std::memory_order_acquire);
        for (int block = 0; block < 16; ++block) {
            if (!processBlock(live, left, right)) result.processed = false;
            std::this_thread::yield();
        }
        processing.store(false, std::memory_order_release);
        finished.store(true, std::memory_order_release);
        reader.join();
        result.ordered = ordered.load(std::memory_order_relaxed);
        result.readCount = reads.load(std::memory_order_relaxed);
        return result;
    };

    LiveRuntime live;
    REQUIRE(live.publish_committed_snapshot(makeFaultSnapshot(project, "fault-main-r1")));
    const std::uint64_t firstRequest = live.graph_status().request;
    REQUIRE(waitForActive(live, firstRequest, "fault-main-r1"));
    const std::uint64_t firstAdoptions = live.stats().graphAdoptions;
    const ConcurrentReadResult mainReadResult = exerciseConcurrentReads(live, false);
    CHECK(mainReadResult.inputReady);
    CHECK(mainReadResult.processed);
    CHECK(mainReadResult.ordered);
    CHECK(mainReadResult.readCount >= 2);
    CHECK(mainReadResult.readDuringProcessing);
    const LiveFaultDiagnostics mainFaults = waitForFault(live);
    REQUIRE_FALSE(mainFaults.recent.empty());
    CHECK(std::any_of(mainFaults.recent.begin(), mainFaults.recent.end(),
        [](const LiveFaultRecord& fault) {
            return (fault.deviceId == "fault.rack.a" || fault.deviceId == "fault.rack.b") &&
                   fault.code == 2 && !fault.monitor;
        }));
    CHECK(mainFaults.mainQueueOverflows > 0);

    REQUIRE(live.stop(false));
    std::array<float, kBlock> left{};
    std::array<float, kBlock> right{};
    REQUIRE(processBlock(live, left, right));
    Project changedProject = project;
    changedProject.id = "fault.live.project.structural";
    Device gain;
    gain.id = "fault.structural.gain";
    gain.kind = "gain";
    gain.parameters = {{"gain_db", 0.0}};
    changedProject.devices.push_back(gain);
    changedProject.tracks[1].deviceIds.push_back(gain.id);
    REQUIRE(live.publish_committed_snapshot(
        makeFaultSnapshot(changedProject, "fault-main-r2")));
    const std::uint64_t secondRequest = live.graph_status().request;
    REQUIRE(waitForActive(live, secondRequest, "fault-main-r2"));
    CHECK(live.graph_status().activeRequest == secondRequest);
    CHECK(live.stats().graphAdoptions > firstAdoptions);
    const LiveFaultDiagnostics retiredGraphFaults = live.fault_diagnostics();
    CHECK(std::any_of(retiredGraphFaults.recent.begin(), retiredGraphFaults.recent.end(),
        [firstRequest](const LiveFaultRecord& fault) {
            return (fault.deviceId == "fault.rack.a" || fault.deviceId == "fault.rack.b") &&
                   fault.graphRequest == firstRequest;
        }));

    LiveRuntime monitor;
    REQUIRE(monitor.publish_committed_snapshot(
        makeFaultSnapshot(project, "fault-monitor-r1")));
    REQUIRE(waitForActive(monitor, monitor.graph_status().request, "fault-monitor-r1"));
    const ConcurrentReadResult monitorReadResult = exerciseConcurrentReads(monitor, true);
    CHECK(monitorReadResult.inputReady);
    CHECK(monitorReadResult.processed);
    CHECK(monitorReadResult.ordered);
    CHECK(monitorReadResult.readCount >= 2);
    CHECK(monitorReadResult.readDuringProcessing);
    const LiveFaultDiagnostics monitorFaults = waitForFault(monitor);
    REQUIRE_FALSE(monitorFaults.recent.empty());
    CHECK(std::any_of(monitorFaults.recent.begin(), monitorFaults.recent.end(),
        [](const LiveFaultRecord& fault) {
            return (fault.deviceId == "fault.rack.a" || fault.deviceId == "fault.rack.b") &&
                   fault.code == 2 && fault.monitor;
        }));
    CHECK(monitorFaults.monitorQueueOverflows > 0);
}

TEST_CASE("Live recovers from a full delayed MIDI event ring without failing audio") {
    Project project = makeLiveProject(1.0);
    project.clips.clear();
    project.patterns.clear();
    project.modulations.clear();
    Track* voice = findTrack(project, "live.voice");
    REQUIRE(voice != nullptr);
    std::vector<std::string> latencyDeviceIds;
    latencyDeviceIds.reserve(4);
    for (std::uint32_t index = 0; index < 4; ++index) {
        Device limiter;
        limiter.id = "live.pdc.limiter." + std::to_string(index);
        limiter.kind = "limiter";
        limiter.parameters = {{"ceiling_db", -6.0}, {"lookahead_frames", 2048.0}};
        latencyDeviceIds.push_back(limiter.id);
        project.devices.push_back(std::move(limiter));
    }
    voice->deviceIds.insert(voice->deviceIds.begin(), latencyDeviceIds.begin(),
                            latencyDeviceIds.end());

    LiveCommittedSnapshot committed = snapshot(std::move(project), "live-pdc-ring-overflow");
    committed.compileOptions.engine.performanceEventCapacity = 512;
    LiveRuntime live;
    REQUIRE(live.publish_committed_snapshot(std::move(committed)));
    REQUIRE(waitForActive(live, live.graph_status().request, "live-pdc-ring-overflow"));
    REQUIRE(live.set_active_input_track("live.voice"));
    REQUIRE(live.play());
    std::array<float, 1> left{};
    std::array<float, 1> right{};
    REQUIRE(live.process(left.data(), right.data(), 1, 48'000));

    const std::uint64_t initialFailures = live.stats().renderFailures;
    std::uint64_t sequence = 1;
    const auto firstCycle = static_cast<std::uint32_t>(
        live.transport().monotonicFrame);
    REQUIRE(live.submit_midi_input(midiInput(0, firstCycle, 0, sequence++,
        MidiInputKind::noteOn, 0, 60, 100)));
    for (std::uint32_t event = 0; event < 511; ++event)
        REQUIRE(live.submit_midi_input(midiInput(0, firstCycle, 0, sequence++,
            MidiInputKind::controlChange, 0, 74,
            static_cast<std::uint8_t>(event % 128U))));
    REQUIRE(live.process(left.data(), right.data(), 1, 48'000));
    REQUIRE(live.stats().midiActiveNotes == 1);

    for (std::uint32_t frameIndex = 1; frameIndex < 128; ++frameIndex) {
        const auto cycleStart = static_cast<std::uint32_t>(
            live.transport().monotonicFrame);
        for (std::uint32_t event = 0; event < 512; ++event)
            REQUIRE(live.submit_midi_input(midiInput(0, cycleStart, 0, sequence++,
                MidiInputKind::controlChange, 0, 74,
                static_cast<std::uint8_t>((event + frameIndex) % 128U))));
        REQUIRE(live.process(left.data(), right.data(), 1, 48'000));
    }
    CHECK(live.stats().midiInputDroppedEvents == 0);

    const auto overflowCycle = static_cast<std::uint32_t>(
        live.transport().monotonicFrame);
    for (std::uint32_t event = 0; event < 512; ++event)
        REQUIRE(live.submit_midi_input(midiInput(0, overflowCycle, 0, sequence++,
            MidiInputKind::controlChange, 0, 74,
            static_cast<std::uint8_t>(event % 128U))));
    REQUIRE(live.process(left.data(), right.data(), 1, 48'000));
    CHECK(live.stats().midiInputDroppedEvents >= 512);
    CHECK(live.stats().midiActiveNotes == 0);
    CHECK(live.stats().renderFailures == initialFailures);
    REQUIRE(live.process(left.data(), right.data(), 1, 48'000));
    CHECK(live.stats().renderFailures == initialFailures);
}
