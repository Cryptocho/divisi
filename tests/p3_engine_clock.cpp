#include <divisi/engine.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cmath>
#include <span>
#include <utility>

namespace {
using namespace divisi;

[[nodiscard]] Device testSynth() {
    Device device;
    device.id = "clock.synth";
    device.kind = "synth";
    device.seed = 12345;
    device.parameters = {{"level", 1.0}, {"unison", 1.0}, {"detune_cents", 0.0},
                         {"stereo_width", 0.0}, {"attack_ms", 0.0}, {"decay_ms", 0.0},
                         {"sustain", 1.0}, {"release_ms", 0.0}, {"sub_level", 0.0},
                         {"oscillator2_level", 0.0}, {"waveform", 4.0}};
    return device;
}

[[nodiscard]] Project instrumentProject(std::vector<Note> notes,
                                         std::vector<TempoPoint> tempoMap = {
                                             {MusicalTime{0, 1}, 120.0, {}}}) {
    Project project;
    project.id = "p3.engine.clock";
    project.name = "P3 Engine clock fixture";
    project.sampleRate = 48'000;
    project.tempoMap = std::move(tempoMap);
    Track master;
    master.id = "clock.master";
    master.kind = TrackKind::master;
    master.order = 100;
    Track voice;
    voice.id = "clock.voice";
    voice.kind = TrackKind::instrument;
    voice.order = 0;
    voice.outputId = master.id;
    voice.deviceIds = {"clock.synth"};
    project.tracks = {master, voice};
    project.devices.push_back(testSynth());
    Pattern pattern;
    pattern.id = "clock.pattern";
    pattern.loopDuration = MusicalTime{32, 1};
    pattern.notes = std::move(notes);
    project.patterns.push_back(std::move(pattern));
    Clip clip;
    clip.id = "clock.clip";
    clip.trackId = voice.id;
    clip.length = MusicalTime{32, 1};
    clip.patternId = "clock.pattern";
    project.clips.push_back(std::move(clip));
    return project;
}

[[nodiscard]] Note note(std::string id, MusicalTime start, MusicalTime length) {
    Note value;
    value.id = std::move(id);
    value.start = start;
    value.length = length;
    value.pitch = 60;
    return value;
}

[[nodiscard]] std::vector<Stereo> render(Engine& engine, std::uint64_t frames,
                                          std::uint32_t blockFrames) {
    std::vector<Stereo> result(static_cast<std::size_t>(frames));
    std::vector<float> left(blockFrames), right(blockFrames);
    std::uint64_t written = 0;
    while (written < frames) {
        const auto count = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(blockFrames, frames - written));
        REQUIRE(engine.render(left.data(), right.data(), count));
        for (std::uint32_t i = 0; i < count; ++i)
            result[static_cast<std::size_t>(written + i)] = {left[i], right[i]};
        written += count;
    }
    return result;
}

[[nodiscard]] Project absoluteAudioProject(std::uint64_t anchor, std::uint64_t duration) {
    Project project;
    project.id = "p3.engine.absolute-audio";
    project.name = "Absolute audio frame fixture";
    project.sampleRate = 48'000;
    project.tempoMap = {{MusicalTime{0, 1}, 120.0, {}}};
    Track master;
    master.id = "audio.master";
    master.kind = TrackKind::master;
    master.order = 100;
    Track audio;
    audio.id = "audio.track";
    audio.kind = TrackKind::audio;
    audio.outputId = master.id;
    project.tracks = {master, audio};
    project.assets.push_back({"audio.source", "hash", "audio/pcm", "fixture.wav",
                              44'100, 2, 16, {}});
    Clip clip;
    clip.id = "audio.absolute";
    clip.trackId = audio.id;
    clip.timebase = ClipTimebase::absolute;
    clip.assetId = "audio.source";
    clip.sourceStartFrame = 0;
    clip.sourceEndFrame = 16;
    clip.absoluteFrameAnchor = anchor;
    clip.absoluteDurationFrames = duration;
    project.clips.push_back(clip);
    return project;
}

} // namespace

TEST_CASE("P3 Engine routes musical scheduling and frame_at through the global clock") {
    Project project = instrumentProject(
        {note("cross-tempo", MusicalTime{7, 2}, MusicalTime{4, 1})},
        {{MusicalTime{0, 1}, 120.0, {}},
         {MusicalTime{4, 1}, 90.0, {}},
         {MusicalTime{7, 1}, 150.0, {}}});
    project.patterns.front().midiControls = {
        {"cc.at-four", MusicalTime{4, 1}, MidiControlKind::controlChange, 0, 74, 99, {}},
        {"bend.at-seven", MusicalTime{7, 1}, MidiControlKind::pitchBend, 0, 0, 9000, {}}};
    auto engine = Engine::compile(project);
    REQUIRE(engine);

    CHECK(engine->frame_at(MusicalTime{3, 1}) == 72'000);
    CHECK(engine->frame_at(MusicalTime{7, 2}) == 84'000);
    CHECK(engine->frame_at(MusicalTime{4, 1}) == 96'000);
    CHECK(engine->frame_at(MusicalTime{5, 1}) == 128'000);
    CHECK(engine->frame_at(MusicalTime{7, 1}) == 192'000);
    CHECK(engine->frame_at(MusicalTime{15, 2}) == 201'600);

    const auto schedule = engine->schedule();
    REQUIRE(schedule.notes.size() == 1);
    CHECK(schedule.notes[0].startFrame == 84'000);
    CHECK(schedule.notes[0].endFrame == 201'600);
    REQUIRE(schedule.midiControls.size() == 2);
    CHECK(schedule.midiControls[0].frame == 96'000);
    CHECK(schedule.midiControls[1].frame == 192'000);

    const auto legacyFixed = Engine::compile(instrumentProject({}));
    REQUIRE(legacyFixed);
    CHECK(legacyFixed->frame_at(MusicalTime{32, 1}) == 768'000);
}

TEST_CASE("live control batches merge stably across pending ring wrap") {
    Project project = instrumentProject({});
    Device filter;
    filter.id = "clock.filter";
    filter.kind = "filter";
    filter.parameters = {{"cutoff", 12'000.0}};
    project.tracks[1].deviceIds.push_back(filter.id);
    project.devices.push_back(filter);

    EngineConfig config;
    config.maxFrames = 32;
    config.controlEventCapacity = 8;
    auto engine = Engine::compile(project, config);
    REQUIRE(engine);
    const ParameterHandle cutoff = engine->find_parameter(filter.id, "cutoff");
    REQUIRE(cutoff);

    for (std::uint32_t index = 0; index < config.controlEventCapacity; ++index) {
        const std::uint64_t frame = config.controlEventCapacity - index;
        REQUIRE(engine->enqueue_parameter(cutoff, frame, 1'000.0 + frame));
    }
    (void)render(*engine, 2, config.maxFrames);
    CHECK(engine->parameter_target(cutoff) == doctest::Approx(1'001.0));

    // The earlier batch has one consumed entry and seven pending. This newer,
    // overlapping batch forces a wrapped merge; same-frame FIFO must still win.
    for (std::uint32_t index = 0; index < config.controlEventCapacity; ++index) {
        const std::uint64_t frame = 13U - index;
        REQUIRE(engine->enqueue_parameter(cutoff, frame, 10'000.0 + frame));
    }
    (void)render(*engine, 1, config.maxFrames);
    CHECK(engine->parameter_target(cutoff) == doctest::Approx(1'002.0));
    (void)render(*engine, 3, config.maxFrames);
    CHECK(engine->parameter_target(cutoff) == doctest::Approx(1'005.0));
    (void)render(*engine, 1, config.maxFrames);
    CHECK(engine->parameter_target(cutoff) == doctest::Approx(10'006.0));
    (void)render(*engine, 7, config.maxFrames);
    CHECK(engine->parameter_target(cutoff) == doctest::Approx(10'013.0));
}

TEST_CASE("P3 Engine keeps quarter precision and applies tempo knots on their exact frame") {
    Project project = instrumentProject(
        {note("pre-knot", MusicalTime{29'999, 30'000}, MusicalTime{1, 1'000}),
         note("at-knot", MusicalTime{1, 1}, MusicalTime{1, 1'000}),
         note("post-knot", MusicalTime{30'001, 30'000}, MusicalTime{1, 1'000})},
        {{MusicalTime{0, 1}, 127.0, {}}, {MusicalTime{1, 1}, 137.0, {}}});
    const auto engine = Engine::compile(project);
    REQUIRE(engine);
    CHECK(engine->frame_at(MusicalTime{1, 3}) == 7'559);
    const auto schedule = engine->schedule();
    REQUIRE(schedule.notes.size() == 3);
    CHECK(schedule.notes[0].startFrame == 22'676);
    CHECK(schedule.notes[1].startFrame == 22'677);
    CHECK(schedule.notes[2].startFrame == 22'678);

    const auto fixed = Engine::compile(
        instrumentProject({note("third-beat", MusicalTime{1, 3}, MusicalTime{1, 4})},
                          {{MusicalTime{0, 1}, 127.0, {}}}));
    REQUIRE(fixed);
    REQUIRE(fixed->schedule().notes.size() == 1);
    CHECK(fixed->schedule().notes[0].startFrame == 7'559);
    CHECK(fixed->schedule().notes[0].endFrame == 13'228);
}

TEST_CASE("absolute MIDI clip anchors and source offsets ignore stale musical clip fields") {
    Project project = instrumentProject({note("offset-note", MusicalTime{1, 2}, MusicalTime{1, 2})},
        {{MusicalTime{0, 1}, 120.0, {}}, {MusicalTime{4, 1}, 90.0, {}}});
    project.patterns.front().loopDuration = MusicalTime{4, 1};
    project.patterns.front().notes.front().pitchExpression = {
        {MusicalTime{0, 1}, 0.0, {}}, {MusicalTime{1, 4}, 200.0, {}}};
    project.patterns.front().midiControls = {
        {"cc.source-offset", MusicalTime{1, 2}, MidiControlKind::controlChange, 0, 1, 64, {}}};
    Clip& clip = project.clips.front();
    clip.start = MusicalTime{100, 1}; // deliberately stale, unrelated to absolute anchor
    clip.length = MusicalTime{1, 1};
    clip.timebase = ClipTimebase::absolute;
    clip.absoluteFrameAnchor = 48'000; // QN 2 at 120 BPM
    clip.absoluteDurationFrames = 48'000; // through the QN 4 tempo boundary
    clip.sourceOffset = MusicalTime{1, 4};

    auto engine = Engine::compile(project);
    REQUIRE(engine);
    const auto schedule = engine->schedule();
    REQUIRE(schedule.notes.size() == 1);
    CHECK(schedule.notes[0].startFrame == 54'000); // QN 2 + (1/2 - 1/4)
    CHECK(schedule.notes[0].endFrame == 66'000);
    CHECK(static_cast<double>(schedule.notes[0].startQuarter) == doctest::Approx(2.25));
    REQUIRE(schedule.midiControls.size() == 1);
    CHECK(schedule.midiControls[0].frame == 54'000);
    CHECK(static_cast<double>(schedule.midiControls[0].quarter) == doctest::Approx(2.25));

    Project musical = project;
    musical.clips.front().timebase = ClipTimebase::musical;
    musical.clips.front().start = MusicalTime{2, 1};
    musical.clips.front().length = MusicalTime{2, 1};
    auto musicalEngine = Engine::compile(musical);
    REQUIRE(musicalEngine);
    const auto absoluteAudio = render(*engine, 67'000, 128);
    const auto musicalAudio = render(*musicalEngine, 67'000, 128);
    REQUIRE(absoluteAudio.size() == musicalAudio.size());
    for (std::size_t i = 0; i < absoluteAudio.size(); ++i) {
        CHECK(absoluteAudio[i].l == musicalAudio[i].l);
        CHECK(absoluteAudio[i].r == musicalAudio[i].r);
    }

}

TEST_CASE("absolute audio windows rescale their endpoints independently at the engine rate") {
    // Keep the decoded source alive for the full compiled Engine lifetime: Engine stores a view.
    std::array<Stereo, 16> source{};
    source.fill({0.25F, -0.25F});
    const AudioAssetView view{"audio.source", source.data(), source.size(), 44'100};
    const Project project = absoluteAudioProject(96'006, 6);

    for (const std::uint32_t rate : {48'000U, 44'100U}) {
        EngineConfig config;
        config.sampleRate = rate;
        config.maxFrames = 256;
        EngineCompileOptions options;
        options.assets = std::span<const AudioAssetView>(&view, 1);
        std::string error;
        auto engine = Engine::compile(project, config, options, &error);
        REQUIRE_MESSAGE(engine != nullptr, error);
        CHECK(engine->sample_rate() == rate);
        const std::uint64_t expectedStart = rate == 48'000U ? 96'006U : 88'206U;
        const std::uint64_t expectedEnd = rate == 48'000U ? 96'012U : 88'211U;
        const auto output = render(*engine, expectedEnd + 1U, config.maxFrames);
        CHECK(output[static_cast<std::size_t>(expectedStart - 1U)].l == 0.0F);
        for (std::uint64_t frame = expectedStart; frame < expectedEnd; ++frame)
            CHECK(output[static_cast<std::size_t>(frame)].l == doctest::Approx(0.25F));
        CHECK(output[static_cast<std::size_t>(expectedEnd)].l == 0.0F);
    }

    EngineConfig fractionalRate;
    fractionalRate.sampleRate = 48'000.5;
    std::string error;
    CHECK(Engine::compile(instrumentProject({}), fractionalRate, {}, &error) == nullptr);
    CHECK(error.find("integer") != std::string::npos);
}

TEST_CASE("same-frame performance events honor sequence then arrival order in normal and PDC engines") {
    for (const bool withPdc : {false, true}) {
        Project project = instrumentProject({});
        if (withPdc) {
            project.tracks[1].deviceIds.push_back("clock.limiter");
            Device limiter;
            limiter.id = "clock.limiter";
            limiter.kind = "limiter";
            limiter.parameters = {{"lookahead_frames", 16.0}};
            project.devices.push_back(std::move(limiter));
        }
        EngineConfig config;
        config.maxFrames = 128;
        config.performanceEventCapacity = 16;
        auto engine = Engine::compile(project, config);
        REQUIRE(engine);
        if (withPdc) CHECK(engine->latency_frames() > 0);
        const TrackHandle track = engine->find_track("clock.voice");
        REQUIRE(track);

        const auto makeEvent = [track](PerformanceEventKind kind, std::uint64_t token,
                                       std::uint64_t sequence, std::uint8_t pitch = 60,
                                       float control = 0.0F) {
            PerformanceEvent event;
            event.track = track;
            event.token = token;
            event.sequence = sequence;
            event.kind = kind;
            event.channel = 0;
            event.pitch = pitch;
            event.velocity = 0.9F;
            event.controlValue = control;
            return event;
        };
        std::array<float, 128> left{}, right{};
        const auto renderAndCheck = [&](std::span<const PerformanceEvent> events,
                                        bool expectedLive) {
            REQUIRE(engine->render(left.data(), right.data(), 128, events));
            CHECK(engine->has_live_performance_for_track(track) == expectedLive);
        };
        const auto checkCase = [&](std::span<const PerformanceEvent> events,
                                   bool expectedLive) {
            renderAndCheck(events, expectedLive);
            const PerformanceEvent panic = makeEvent(
                PerformanceEventKind::allNotesOff, 0, 1000);
            renderAndCheck(std::span<const PerformanceEvent>(&panic, 1), false);
        };

        // The batch is unsorted in memory; ascending sequence still pairs the
        // note-on with its note-off instead of allowing kind priority to hang it.
        const std::array<PerformanceEvent, 2> unsortedPair{{
            makeEvent(PerformanceEventKind::noteOff, 101, 2),
            makeEvent(PerformanceEventKind::noteOn, 101, 1),
        }};
        checkCase(unsortedPair, false);

        // When sequence values tie, the original span order is the deterministic
        // tie-break: on/off closes, while off/on leaves the later note active.
        const std::array<PerformanceEvent, 2> tiedOnOff{{
            makeEvent(PerformanceEventKind::noteOn, 102, 3),
            makeEvent(PerformanceEventKind::noteOff, 102, 3),
        }};
        checkCase(tiedOnOff, false);
        const std::array<PerformanceEvent, 2> tiedOffOn{{
            makeEvent(PerformanceEventKind::noteOff, 103, 4),
            makeEvent(PerformanceEventKind::noteOn, 103, 4),
        }};
        checkCase(tiedOffOn, true);

        const std::array<PerformanceEvent, 4> sameTokenRetrigger{{
            makeEvent(PerformanceEventKind::noteOn, 104, 5),
            makeEvent(PerformanceEventKind::noteOff, 104, 6),
            makeEvent(PerformanceEventKind::noteOn, 104, 7),
            makeEvent(PerformanceEventKind::noteOff, 104, 8),
        }};
        checkCase(sameTokenRetrigger, false);
        const std::array<PerformanceEvent, 4> sameKeyRetrigger{{
            makeEvent(PerformanceEventKind::noteOn, 105, 9, 60),
            makeEvent(PerformanceEventKind::noteOff, 105, 10, 60),
            makeEvent(PerformanceEventKind::noteOn, 106, 11, 60),
            makeEvent(PerformanceEventKind::noteOff, 106, 12, 60),
        }};
        checkCase(sameKeyRetrigger, false);

        const std::array<PerformanceEvent, 4> sustainAndNote{{
            makeEvent(PerformanceEventKind::sustain, 0, 13, 0, 1.0F),
            makeEvent(PerformanceEventKind::noteOn, 107, 14),
            makeEvent(PerformanceEventKind::noteOff, 107, 15),
            makeEvent(PerformanceEventKind::sustain, 0, 16, 0, 0.0F),
        }};
        checkCase(sustainAndNote, false);
        const std::array<PerformanceEvent, 2> noteThenPanic{{
            makeEvent(PerformanceEventKind::noteOn, 108, 17),
            makeEvent(PerformanceEventKind::allNotesOff, 0, 18),
        }};
        checkCase(noteThenPanic, false);
    }
}

TEST_CASE("clock boundary loop replay stays exact across short wraps and sub-block sizes") {
    Project project = instrumentProject(
        {note("crossing-loop-note", MusicalTime{0, 1}, MusicalTime{8, 1})},
        {{MusicalTime{0, 1}, 120.0, {}}, {MusicalTime{4, 1}, 90.0, {}}});
    project.patterns.front().midiControls = {
        {"pitchbend.chased", MusicalTime{3, 1}, MidiControlKind::pitchBend, 0, 0, 9'000, {}},
        {"pitchbend.boundary", MusicalTime{4, 1}, MidiControlKind::pitchBend, 0, 0, 11'000, {}}};
    EngineConfig config;
    config.maxFrames = 256;
    auto engine = Engine::compile(project, config);
    REQUIRE(engine);
    REQUIRE(engine->schedule().midiControls.size() == 2);
    CHECK(engine->schedule().midiControls[0].frame == 72'000);
    CHECK(engine->schedule().midiControls[1].frame == 96'000);
    constexpr std::uint64_t loopStart = 95'976;
    constexpr std::uint64_t loopEnd = 96'032;
    constexpr std::uint64_t loopLength = loopEnd - loopStart;
    REQUIRE(engine->seek(loopStart));
    REQUIRE(engine->set_loop({loopStart, loopEnd, LoopMode::restartFromPreRoll}));

    const auto firstCycle = render(*engine, loopLength, 64);
    float peak = 0.0F;
    for (const Stereo sample : firstCycle)
        peak = std::max(peak, std::max(std::abs(sample.l), std::abs(sample.r)));
    CHECK(peak > 1.0e-8F);
    CHECK(engine->frame_position() == loopStart);
    CHECK(engine->monotonic_frame_position() == loopLength);

    std::array<float, 256> left{}, right{};
    constexpr std::array<std::uint32_t, 3> blocks{64, 128, 256};
    std::uint64_t written = 0;
    std::size_t blockIndex = 0;
    const std::uint64_t remaining = 100U * loopLength;
    while (written < remaining) {
        const std::uint32_t count = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(blocks[blockIndex++ % blocks.size()], remaining - written));
        REQUIRE(engine->render(left.data(), right.data(), count));
        for (std::uint32_t i = 0; i < count; ++i) {
            const Stereo expected = firstCycle[static_cast<std::size_t>((written + i) % loopLength)];
            CHECK(left[i] == expected.l);
            CHECK(right[i] == expected.r);
        }
        written += count;
        CHECK(engine->frame_position() == loopStart + written % loopLength);
        CHECK(engine->monotonic_frame_position() == loopLength + written);
    }
}
