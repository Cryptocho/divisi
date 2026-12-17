#include <divisi/engine.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

namespace {
using namespace divisi;

// Two different MIDI phases on ONE track. With the two very quiet voices
// neither limiter should change gain, so D=0 is an exact PCM/payload oracle.
Project layered(bool delayed) {
    Project project;
    project.id = "kernel.project";
    project.tempoMap = {{{0, 1}, 120.0, {}}};
    Track master, voice;
    master.id = "kernel.master";
    master.kind = TrackKind::master;
    master.deviceIds = {"final"};
    voice.id = "kernel.voice";
    voice.outputId = master.id;
    voice.deviceIds = {"early", "between", "late"};
    project.tracks = {voice, master};
    for (const auto* name : {"early", "late"}) {
        Device synth;
        synth.id = name;
        synth.kind = "synth";
        synth.seed = 1234;
        synth.parameters = {{"level", 0.04}, {"attack_ms", 0.0}, {"release_ms", 0.0}};
        project.devices.push_back(synth);
    }
    Device limiter;
    limiter.kind = "limiter";
    limiter.id = "between";
    limiter.parameters = {{"lookahead_frames", delayed ? 37.0 : 0.0}, {"ceiling_db", 0.0}};
    project.devices.push_back(limiter);
    limiter.id = "final";
    limiter.parameters["lookahead_frames"] = delayed ? 11.0 : 0.0;
    project.devices.push_back(limiter);
    Pattern pattern;
    pattern.id = "kernel.pattern";
    pattern.loopDuration = {1, 1};
    Note note;
    note.id = "kernel.note";
    note.start = {2, 24000};
    note.length = {77, 24000};
    note.pitchExpression = {{{0, 1}, 0.0, {}}, {{20, 24000}, 21.0, {}}};
    pattern.notes.push_back(note);
    pattern.midiControls = {{"bend", {10, 24000}, MidiControlKind::pitchBend, 0, 0, 14200},
                            {"volume", {13, 24000}, MidiControlKind::controlChange, 0, 7, 67}};
    project.patterns.push_back(pattern);
    Clip clip;
    clip.id = "kernel.clip";
    clip.patternId = pattern.id;
    clip.trackId = voice.id;
    clip.length = {1, 1};
    project.clips.push_back(clip);
    return project;
}

Project maxLatencyPerformance() {
    Project project;
    project.id = "kernel.max-latency";
    project.tempoMap = {{{0, 1}, 120.0, {}}};
    Track voice, master;
    voice.id = "max.voice";
    voice.outputId = "max.master";
    master.id = "max.master";
    master.kind = TrackKind::master;
    for (unsigned i = 0; i < 4; ++i) {
        Device limiter;
        limiter.id = "max.delay" + std::to_string(i);
        limiter.kind = "limiter";
        limiter.parameters = {{"lookahead_frames", 2048.0}, {"ceiling_db", 0.0}};
        voice.deviceIds.push_back(limiter.id);
        project.devices.push_back(std::move(limiter));
    }
    Device synth;
    synth.id = "max.synth";
    synth.kind = "synth";
    synth.seed = 1234;
    synth.parameters = {{"level", 0.04}, {"attack_ms", 0.0}, {"release_ms", 0.0}};
    voice.deviceIds.push_back(synth.id);
    project.devices.push_back(std::move(synth));
    project.tracks = {voice, master};
    return project;
}

constexpr std::array<std::string_view, 2> sources{"early/voice/0/out", "late/voice/0/out"};
} // namespace

TEST_CASE("P3 PDC kernel: an instrument beyond an intrinsic delay consumes the original track event phase") {
    EngineCompileOptions options;
    options.probeSources = sources;
    auto reference = Engine::compile(layered(false), {}, options);
    auto engine = Engine::compile(layered(true), {}, options);
    REQUIRE(reference);
    REQUIRE(engine);
    REQUIRE(engine->latency_frames() == 48);
    CHECK(engine->tap_latency(engine->find_tap("early")) == 0);
    CHECK(engine->tap_latency(engine->find_tap("late")) == 37);
    for (const auto name : sources) {
        REQUIRE(reference->subscribe_probe(reference->find_probe(name)));
        REQUIRE(engine->subscribe_probe(engine->find_probe(name)));
    }
    std::array<float, 512> left{}, right{}, expected{}, spare{};
    REQUIRE(reference->render(expected.data(), spare.data(), 112));
    REQUIRE(engine->render(left.data(), right.data(), 112));
    for (unsigned i = 0; i < 112; ++i) CHECK(left[i] == expected[i]);
    for (const auto name : sources) {
        const auto actual = engine->probe_buffer(engine->find_probe(name));
        const auto original = reference->probe_buffer(reference->find_probe(name));
        REQUIRE(actual.samples.size() == 112);
        REQUIRE(original.samples.size() == 112);
        CHECK_FALSE(actual.samples[1].active);
        CHECK(actual.samples[2].active);
        for (unsigned i = 0; i < 112; ++i) {
            CHECK(actual.samples[i].voiceToken == original.samples[i].voiceToken);
            CHECK(actual.samples[i].stereo.l == original.samples[i].stereo.l);
        }
    }
    REQUIRE(engine->seek(9));
    REQUIRE(engine->set_loop({9, 14, LoopMode::restartFromPreRoll}));
    REQUIRE(engine->render(left.data(), right.data(), 503));
    for (unsigned i = 0; i < 503; ++i) CHECK(left[i] == expected[9 + i % 5]);
    CHECK(engine->frame_position() == 12);
    CHECK(engine->monotonic_frame_position() == 615);
}

TEST_CASE("P3 PDC kernel: live events reach both phases once; draining uses audible frames") {
    EngineCompileOptions options;
    options.probeSources = sources;
    options.monitorOnly = true;
    auto monitor = Engine::compile(layered(true), {}, options);
    REQUIRE(monitor);
    for (const auto name : sources) REQUIRE(monitor->subscribe_probe(monitor->find_probe(name)));
    PerformanceEvent on;
    on.track = monitor->find_track("kernel.voice");
    on.token = 111;
    on.pitch = 50;
    on.velocity = 0.5F;
    on.frameOffset = 3;
    std::array<float, 100> left{}, right{};
    REQUIRE(monitor->render_monitor(left.data(), right.data(), 4, {&on, 1}));
    REQUIRE(monitor->render_monitor(left.data(), right.data(), 60));
    for (const auto name : sources) {
        const auto view = monitor->probe_buffer(monitor->find_probe(name));
        REQUIRE(view.samples.size() == 60);
        for (unsigned i = 0; i < 47; ++i) CHECK_FALSE(view.samples[i].active);
        CHECK(view.samples[47].voiceToken == (on.token | (1ULL << 63)));
    }
    CHECK(monitor->frame_position() == 0);
    auto engine = Engine::compile(layered(true));
    REQUIRE(engine);
    const auto parameter = engine->find_parameter("late", "level");
    REQUIRE(engine->enqueue_parameter(parameter, 50, 0.1));
    REQUIRE(engine->render(left.data(), right.data(), 50));
    CHECK(engine->parameter_target(parameter) == doctest::Approx(0.04));
    REQUIRE(engine->render(left.data(), right.data(), 1));
    CHECK(engine->parameter_target(parameter) == doctest::Approx(0.1));
    engine->stop(true);
    REQUIRE(engine->render_monitor(left.data(), right.data(), 47));
    CHECK(engine->frame_position() == 98);
    REQUIRE(engine->render_monitor(left.data(), right.data(), 9));
    CHECK(engine->frame_position() == 99);
    REQUIRE(engine->prepare_playback(8, 12));
    REQUIRE(engine->render(left.data(), right.data(), 4));
    engine->stop(true);
    REQUIRE(engine->render_monitor(left.data(), right.data(), 9));
    CHECK(engine->frame_position() == 12);
}

TEST_CASE("P3 PDC kernel: structural latency and bounded reservation failures never mutate a running graph") {
    auto project = layered(true);
    auto running = Engine::compile(project);
    REQUIRE(running);
    const auto structural = running->find_parameter("between", "lookahead_frames");
    REQUIRE(structural);
    CHECK_FALSE(running->enqueue_parameter(structural, 0, 1.0));
    CHECK_FALSE(running->enqueue_base_parameter(structural, 0, 1.0));
    CHECK_FALSE(running->enqueue_release_override(structural, 0));
    CHECK_FALSE(running->prepare_live_performance_state_transfer_from(running->performance_state_metadata()));

    std::string error;
    EngineConfig excessive;
    excessive.performanceEventCapacity = 65536;
    // Full-capacity history at 37-frame skew still exceeds the 64 MiB graph
    // budget even though the runtime ring is bounded.
    CHECK_FALSE(Engine::compile(project, excessive, {}, &error));
    CHECK(error.find("history budget") != std::string::npos);
    for (unsigned i = 0; i < 4; ++i) {
        Device extra;
        extra.id = "extra" + std::to_string(i);
        extra.kind = "limiter";
        extra.parameters["lookahead_frames"] = 2048;
        project.devices.push_back(extra);
        project.tracks.back().deviceIds.push_back(extra.id);
    }
    CHECK_FALSE(Engine::compile(project, {}, {}, &error));
    CHECK(error.find("8192 frames") != std::string::npos);
    CHECK(running->latency_frames() == 48);
    CHECK(running->parameter_target(structural) == 37.0);
    std::array<float, 96> left{}, right{};
    REQUIRE(running->render(left.data(), right.data(), 96));
    CHECK(running->frame_position() == 96);
}

TEST_CASE("P3 PDC kernel: 8192-frame performance skew fits default and Live-sized histories exactly") {
    const auto project = maxLatencyPerformance();
    EngineCompileOptions monitor;
    monitor.monitorOnly = true;
    auto delayedDefault = Engine::compile(project, {}, monitor);
    REQUIRE(delayedDefault);
    CHECK(delayedDefault->latency_frames() == 8192);

    EngineConfig liveConfig;
    liveConfig.performanceEventCapacity = 512;
    liveConfig.maxFrames = 64;
    auto delayed = Engine::compile(project, liveConfig, monitor);
    REQUIRE(delayed);
    CHECK(delayed->latency_frames() == 8192);

    EngineConfig oneFrameConfig = liveConfig;
    oneFrameConfig.maxFrames = 1;
    auto delayedOneFrame = Engine::compile(project, oneFrameConfig, monitor);
    REQUIRE(delayedOneFrame);
    CHECK(delayedOneFrame->latency_frames() == 8192);

    auto noDelayProject = project;
    for (auto& device : noDelayProject.devices)
        if (device.parameters.contains("lookahead_frames"))
            device.parameters["lookahead_frames"] = 0.0;
    auto reference = Engine::compile(noDelayProject, {}, monitor);
    REQUIRE(reference);

    PerformanceEvent referenceOn;
    referenceOn.track = reference->find_track("max.voice");
    referenceOn.token = 101;
    referenceOn.pitch = 60;
    referenceOn.velocity = 0.5F;
    referenceOn.frameOffset = 7;
    PerformanceEvent delayedOn = referenceOn;
    delayedOn.track = delayed->find_track("max.voice");

    std::array<float, 64> referenceLeft{}, referenceRight{};
    REQUIRE(reference->render_monitor(referenceLeft.data(), referenceRight.data(),
                                      static_cast<std::uint32_t>(referenceLeft.size()),
                                      {&referenceOn, 1}));
    std::vector<float> delayedLeft(8192 + referenceLeft.size());
    std::vector<float> delayedRight(delayedLeft.size());
    std::uint32_t offset = 0;
    while (offset < delayedLeft.size()) {
        const auto count = std::min<std::uint32_t>(liveConfig.maxFrames,
            static_cast<std::uint32_t>(delayedLeft.size() - offset));
        const bool rendered = offset == 0
            ? delayed->render_monitor(delayedLeft.data() + offset, delayedRight.data() + offset,
                                      count, {&delayedOn, 1})
            : delayed->render_monitor(delayedLeft.data() + offset, delayedRight.data() + offset,
                                      count);
        REQUIRE(rendered);
        offset += count;
    }
    for (std::size_t i = 0; i < referenceLeft.size(); ++i) {
        CHECK(delayedLeft[8192 + i] == referenceLeft[i]);
        CHECK(delayedRight[8192 + i] == referenceRight[i]);
    }
}

TEST_CASE("P3 PDC kernel: saturated delayed performance history rejects intact and drains") {
    EngineConfig config;
    config.maxFrames = 64;
    config.performanceEventCapacity = 2;
    auto engine = Engine::compile(maxLatencyPerformance(), config);
    REQUIRE(engine);
    PerformanceEvent events[2];
    for (std::size_t i = 0; i < 2; ++i) {
        events[i].track = engine->find_track("max.voice");
        events[i].kind = PerformanceEventKind::noteOn;
        events[i].pitch = static_cast<std::uint8_t>(60 + i);
        events[i].velocity = 0.5F;
    }
    CHECK(engine->has_performance_event_space(events));
    std::array<float, 64> left{}, right{};
    PerformanceEvent invalid;
    invalid.track.value = std::numeric_limits<std::uint32_t>::max() - 1;
    invalid.token = 1;
    invalid.pitch = 60;
    invalid.velocity = 0.5F;
    CHECK_FALSE(engine->has_performance_event_space({&invalid, 1}));
    left[0] = 123.0F;
    right[0] = -456.0F;
    CHECK_FALSE(engine->render(left.data(), right.data(), 1, {&invalid, 1}));
    CHECK(left[0] == 123.0F);
    CHECK(right[0] == -456.0F);
    CHECK(engine->frame_position() == 0);

    constexpr std::uint32_t admittedTicks = 128; // bounded history permits 128 full batches
    for (std::uint32_t tick = 0; tick < admittedTicks; ++tick) {
        events[0].token = 2ULL * tick + 1;
        events[1].token = 2ULL * tick + 2;
        REQUIRE(engine->render(left.data(), right.data(), 1, events));
    }
    CHECK_FALSE(engine->has_performance_event_space(events));

    const auto frame = engine->frame_position();
    const auto monotonic = engine->monotonic_frame_position();
    left[0] = 123.0F;
    right[0] = -456.0F;
    CHECK_FALSE(engine->render(left.data(), right.data(), 1, events));
    CHECK(left[0] == 123.0F);
    CHECK(right[0] == -456.0F);
    CHECK(engine->frame_position() == frame);
    CHECK(engine->monotonic_frame_position() == monotonic);

    // Empty calls are not blocked by a full event ring and advance far enough
    // for delayed readers to consume the queued events.
    REQUIRE(engine->render(left.data(), right.data(), 1));
    CHECK_FALSE(engine->has_performance_event_space(events));
    std::uint32_t drained = 1;
    while (drained < 8193) {
        const auto count = std::min<std::uint32_t>(64, 8193 - drained);
        REQUIRE(engine->render(left.data(), right.data(), count));
        drained += count;
    }
    CHECK(engine->has_performance_event_space(events));
    CHECK(engine->has_live_performance_for_track(events[0].track));
    REQUIRE(engine->render(left.data(), right.data(), 1, events));
    std::uint32_t retryDrain = 0;
    while (retryDrain < 8192) {
        const auto count = std::min<std::uint32_t>(64, 8192 - retryDrain);
        REQUIRE(engine->render(left.data(), right.data(), count));
        retryDrain += count;
    }
    CHECK(engine->has_live_performance_for_track(events[0].track));
    PerformanceEvent allOff;
    allOff.track = events[0].track;
    allOff.kind = PerformanceEventKind::allNotesOff;
    REQUIRE(engine->render(left.data(), right.data(), 1, {&allOff, 1}));
    retryDrain = 0;
    while (retryDrain < 8192) {
        const auto count = std::min<std::uint32_t>(64, 8192 - retryDrain);
        REQUIRE(engine->render(left.data(), right.data(), count));
        retryDrain += count;
    }
    CHECK_FALSE(engine->has_live_performance_for_track(events[0].track));
}

TEST_CASE("P3 PDC kernel: public master alias never steals a real track's routing history") {
    Project p;
    p.id = "kernel.alias";
    Track out, ordinary, parallel;
    out.kind = TrackKind::master;
    out.id = "out";
    ordinary.id = "master";
    ordinary.kind = TrackKind::audio;
    ordinary.outputId = out.id;
    parallel.id = "parallel";
    parallel.outputId = out.id;
    parallel.deviceIds = {"delay1"};
    p.tracks = {ordinary, parallel, out};
    Device limiter;
    limiter.kind = "limiter";
    limiter.id = "delay1";
    limiter.parameters["lookahead_frames"] = 1;
    p.devices = {limiter};
    p.assets.push_back({"pcm", "test-hash", "audio/wav", "memory:test", 48000, 2, 3, {}});
    Clip clip;
    clip.id = "kernel.alias.clip";
    clip.assetId = "pcm";
    clip.trackId = ordinary.id;
    clip.sourceEndFrame = 3;
    p.clips = {clip};
    constexpr std::array<Stereo, 3> pcm{{{0.25F, -0.125F}, {}, {}}};
    const AudioAssetView asset{"pcm", pcm.data(), pcm.size(), 48000};
    EngineCompileOptions options;
    options.assets = {&asset, 1};
    auto engine = Engine::compile(p, {}, options);
    REQUIRE(engine);
    const auto alias = engine->find_tap("master");
    const auto post = engine->find_tap("master/post");
    REQUIRE(alias);
    REQUIRE(post);
    CHECK(alias.value == engine->find_tap("out").value);
    CHECK(engine->tap_latency(alias) == 1);
    CHECK(engine->tap_latency(post) == 0);
    std::array<float, 3> left{}, right{};
    REQUIRE(engine->render(left.data(), right.data(), 3));
    CHECK(left[0] == pcm[0].l);
    CHECK(right[0] == pcm[0].r);
    CHECK(engine->tap_buffer(post)[0].l == pcm[0].l);
    engine->stop(false);
    CHECK(engine->tap_buffer(post).empty());
    REQUIRE(engine->render_monitor(left.data(), right.data(), 1));
    CHECK(engine->tap_buffer(post)[0].l == 0.0F);
}

TEST_CASE("P3 PDC kernel: loop changes retain queued and pending controls or reject live rollback") {
    auto engine = Engine::compile(layered(true));
    REQUIRE(engine);
    const auto ceiling = engine->find_parameter("between", "ceiling_db");
    REQUIRE(engine->enqueue_parameter(ceiling, 100, -12));
    REQUIRE(engine->set_loop({0, 5}));
    std::array<float, 128> left{}, right{};
    REQUIRE(engine->render(left.data(), right.data(), 7)); // now in pendingControls
    REQUIRE(engine->clear_loop());
    REQUIRE(engine->render(left.data(), right.data(), 93));
    CHECK(engine->parameter_target(ceiling) == 0);
    REQUIRE(engine->render(left.data(), right.data(), 1));
    CHECK(engine->parameter_target(ceiling) == -12);
    CHECK_FALSE(engine->set_loop({0, 5})); // already applied, cannot reconstruct
    CHECK(engine->frame_position() == 96);
    REQUIRE(engine->reset());
    REQUIRE(engine->set_loop({0, 5}));
    PerformanceEvent on;
    on.track = engine->find_track("kernel.voice");
    on.token = 17;
    on.velocity = 0.8F;
    REQUIRE(engine->render(left.data(), right.data(), 1, {&on, 1}));
    CHECK_FALSE(engine->clear_loop()); // later MIDI phase still in flight
    REQUIRE(engine->render(left.data(), right.data(), 48));
    CHECK(engine->frame_position() == 4);
    CHECK(engine->has_live_performance_for_track(on.track));
}

TEST_CASE("P3 PDC kernel: retained checkpoint storage stays charged and late probe subscription is exact") {
    auto project = layered(true);
    project.devices.back().parameters["lookahead_frames"] = 0; // late synth arrives exactly at L
    Device delay;
    delay.id = "echo";
    delay.kind = "delay";
    project.devices.push_back(delay);
    project.tracks.back().deviceIds.push_back(delay.id);
    EngineCompileOptions options;
    options.probeSources = sources;
    auto engine = Engine::compile(project, {}, options);
    REQUIRE(engine);
    const auto reserved = [] { return Engine::process_graph_lifecycle_snapshot().reservedPdcHistoryBytes; };
    const auto before = reserved();
    REQUIRE(engine->set_loop({0, 200}));
    CHECK(reserved() >= before + 48000 * 8 * sizeof(Stereo));
    REQUIRE(engine->clear_loop());
    CHECK(reserved() == before);
    std::array<float, 64> left{}, right{};
    REQUIRE(engine->render(left.data(), right.data(), 13));
    for (const auto id : sources) {
        const auto handle = engine->find_probe(id);
        CHECK(engine->probe_buffer(handle).samples.empty());
        REQUIRE(engine->subscribe_probe(handle));
    }
    REQUIRE(engine->render(left.data(), right.data(), 1));
    for (const auto id : sources) {
        auto block = engine->probe_buffer(engine->find_probe(id));
        REQUIRE(block.samples.size() == 1);
        CHECK(block.samples[0].timelineFrame == 13);
        CHECK(block.samples[0].active);
        const auto tap = engine->find_tap(id.substr(0, id.find('/')));
        CHECK(block.samples[0].stereo.l == engine->tap_buffer(tap)[0].l);
    }
}
