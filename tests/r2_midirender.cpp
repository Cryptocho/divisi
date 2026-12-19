#include <divisi/engine.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <memory>
#include <span>
#include <utility>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {
using namespace divisi;

constexpr std::uint64_t kLiveTokenBit = 1ULL << 63U;
constexpr std::array<std::string_view, 4> kFrequencyProbeIds{
    "r2.synth/voice/0/frequency-hz",
    "r2.synth/voice/1/frequency-hz",
    "r2.synth/voice/2/frequency-hz",
    "r2.synth/voice/3/frequency-hz",
};

[[nodiscard]] Note makeNote(std::string id, std::uint8_t pitch, std::uint8_t channel = 0) {
    Note note;
    note.id = std::move(id);
    note.start = MusicalTime{0, 1};
    note.length = MusicalTime{8, 1};
    note.pitch = pitch;
    note.velocity = 1.0;
    note.channel = channel;
    return note;
}

[[nodiscard]] MidiControlPoint makeControl(std::string id, MusicalTime at,
                                           MidiControlKind kind, std::uint8_t channel,
                                           std::uint8_t controller, std::uint16_t value) {
    MidiControlPoint point;
    point.id = std::move(id);
    point.at = at;
    point.kind = kind;
    point.channel = channel;
    point.controller = controller;
    point.value = value;
    return point;
}

[[nodiscard]] Device makeSynthDevice(std::string id) {
    Device synth;
    synth.id = std::move(id);
    synth.kind = "synth";
    synth.seed = 12345;
    synth.parameters = {{"level", 1.0}, {"unison", 1.0}, {"detune_cents", 0.0},
                        {"stereo_width", 0.0}, {"attack_ms", 0.0}, {"decay_ms", 0.0},
                        {"sustain", 1.0}, {"release_ms", 0.0}, {"sub_level", 0.0},
                        {"oscillator2_level", 0.0}, {"waveform", 4.0},
                        {"pitch_bend_range", 2.0}};
    return synth;
}

[[nodiscard]] Project makeProject(std::vector<Note> notes,
                                  std::vector<MidiControlPoint> controls = {}) {
    Project project;
    project.id = "r2.midirender.project";
    project.name = "MIDI render test";
    project.sampleRate = 48'000;
    project.tempoMap = {{MusicalTime{0, 1}, 120.0, {}}};

    Track master;
    master.id = "r2.master";
    master.name = "Master";
    master.kind = TrackKind::master;
    master.order = 100;

    Track instrument;
    instrument.id = "r2.voice";
    instrument.name = "Voice";
    instrument.kind = TrackKind::instrument;
    instrument.order = 0;
    instrument.outputId = master.id;
    instrument.deviceIds = {"r2.synth"};
    project.tracks = {master, instrument};

    project.devices.push_back(makeSynthDevice("r2.synth"));

    Pattern pattern;
    pattern.id = "r2.pattern";
    pattern.name = "MIDI controls";
    pattern.loopDuration = MusicalTime{8, 1};
    pattern.notes = std::move(notes);
    pattern.midiControls = std::move(controls);
    project.patterns.push_back(std::move(pattern));

    Clip clip;
    clip.id = "r2.clip";
    clip.trackId = instrument.id;
    clip.start = MusicalTime{0, 1};
    clip.length = MusicalTime{8, 1};
    clip.patternId = "r2.pattern";
    project.clips.push_back(std::move(clip));
    return project;
}

[[nodiscard]] std::unique_ptr<Engine> compileProject(const Project& project,
                                                     std::string& error,
                                                     bool includeFrequencyProbes = true,
                                                     std::uint32_t maxFrames = 512) {
    EngineConfig config;
    config.maxFrames = maxFrames;
    EngineCompileOptions options;
    if (includeFrequencyProbes) options.probeSources = kFrequencyProbeIds;
    return Engine::compile(project, config, options, &error);
}

[[nodiscard]] std::array<ProbeHandle, kFrequencyProbeIds.size()>
subscribeFrequencyProbes(Engine& engine) {
    std::array<ProbeHandle, kFrequencyProbeIds.size()> handles{};
    for (std::size_t index = 0; index < handles.size(); ++index) {
        handles[index] = engine.find_probe(kFrequencyProbeIds[index]);
        if (handles[index]) (void)engine.subscribe_probe(handles[index]);
    }
    return handles;
}

[[nodiscard]] std::optional<ProbeSample> lastVoice(const Engine& engine,
                                                   const std::array<ProbeHandle, kFrequencyProbeIds.size()>& handles,
                                                   std::uint8_t channel,
                                                   bool performanceSource,
                                                   std::optional<std::uint8_t> pitch = std::nullopt) {
    for (const ProbeHandle handle : handles) {
        const ProbeBlockView block = engine.probe_buffer(handle);
        if (block.samples.empty()) continue;
        const ProbeSample sample = block.samples.back();
        if (!sample.active || sample.channel != channel ||
            (pitch && sample.pitch != *pitch)) continue;
        if (((sample.voiceToken & kLiveTokenBit) != 0) != performanceSource) continue;
        return sample;
    }
    return std::nullopt;
}

[[nodiscard]] double expectedHz(std::uint8_t pitch, double bendSemitones = 0.0) {
    return 440.0 * std::exp2((static_cast<double>(pitch) - 69.0 + bendSemitones) / 12.0);
}

template <std::size_t N>
[[nodiscard]] double rms(const std::array<float, N>& left,
                         const std::array<float, N>& right) {
    double sum = 0.0;
    for (std::size_t index = 0; index < left.size(); ++index)
        sum += static_cast<double>(left[index]) * left[index] +
               static_cast<double>(right[index]) * right[index];
    return std::sqrt(sum / static_cast<double>(left.size() * 2U));
}

template <std::size_t N>
[[nodiscard]] double rmsRange(const std::array<float, N>& left,
                              const std::array<float, N>& right,
                              std::size_t begin, std::size_t end) {
    if (begin >= end || end > N) return 0.0;
    double sum = 0.0;
    for (std::size_t index = begin; index < end; ++index)
        sum += static_cast<double>(left[index]) * left[index] +
               static_cast<double>(right[index]) * right[index];
    return std::sqrt(sum / static_cast<double>((end - begin) * 2U));
}

template <std::size_t N>
[[nodiscard]] double estimateFrequency(const std::array<float, N>& samples,
                                       double sampleRate) {
    std::size_t firstCrossing = N;
    std::size_t lastCrossing = N;
    std::size_t crossingCount = 0;
    for (std::size_t index = 1; index < N; ++index) {
        if (samples[index - 1] > 0.0F || samples[index] <= 0.0F) continue;
        if (firstCrossing == N) firstCrossing = index;
        lastCrossing = index;
        ++crossingCount;
    }
    if (crossingCount < 2 || lastCrossing <= firstCrossing) return 0.0;
    return static_cast<double>(crossingCount - 1U) * sampleRate /
        static_cast<double>(lastCrossing - firstCrossing);
}

} // namespace

TEST_CASE("MIDI pitch bend is channel- and source-specific with a two-semitone range") {
    Project project = makeProject({makeNote("r2.arranged", 69)},
        {makeControl("r2.arranged.bend", MusicalTime{0, 1}, MidiControlKind::pitchBend,
                     0, 0, 16383)});
    std::string error;
    auto engine = compileProject(project, error);
    REQUIRE(engine);
    const auto probes = subscribeFrequencyProbes(*engine);
    for (const ProbeHandle probe : probes) REQUIRE(probe);
    const TrackHandle track = engine->find_track("r2.voice");
    REQUIRE(track);

    std::array<float, 256> left{}, right{};
    const std::array<PerformanceEvent, 3> start{{
        {0, track, 0, 0, PerformanceEventKind::pitchBend, 1, 0, 0.0F, 0.0F, 0, 16383},
        {0, track, 11, 1, PerformanceEventKind::noteOn, 0, 69, 1.0F, 0.0F, 0, 0},
        {0, track, 12, 2, PerformanceEventKind::noteOn, 1, 69, 1.0F, 0.0F, 0, 0},
    }};
    REQUIRE(engine->render(left.data(), right.data(), 256, start));
    const auto arranged = lastVoice(*engine, probes, 0, false);
    const auto liveChannel0 = lastVoice(*engine, probes, 0, true);
    const auto liveChannel1 = lastVoice(*engine, probes, 1, true);
    REQUIRE(arranged);
    REQUIRE(liveChannel0);
    REQUIRE(liveChannel1);
    CHECK(arranged->pitch == 69);
    CHECK(liveChannel0->pitch == 69);
    CHECK(liveChannel1->pitch == 69);
    CHECK(arranged->value == doctest::Approx(expectedHz(69, 2.0)).epsilon(0.01));
    CHECK(liveChannel0->value == doctest::Approx(expectedHz(69)).epsilon(0.01));
    CHECK(liveChannel1->value == doctest::Approx(expectedHz(69, 2.0)).epsilon(0.01));
    CHECK(rms(left, right) > 1.0e-5);

    const PerformanceEvent negativeBend{
        0, track, 0, 3, PerformanceEventKind::pitchBend, 1, 0, 0.0F, 0.0F, 0, 0};
    REQUIRE(engine->render(left.data(), right.data(), 256,
                           std::span<const PerformanceEvent>(&negativeBend, 1)));
    const auto arrangementAfterNegative = lastVoice(*engine, probes, 0, false);
    const auto channel0AfterNegative = lastVoice(*engine, probes, 0, true);
    const auto channel1AfterNegative = lastVoice(*engine, probes, 1, true);
    REQUIRE(arrangementAfterNegative);
    REQUIRE(channel0AfterNegative);
    REQUIRE(channel1AfterNegative);
    CHECK(arrangementAfterNegative->value == doctest::Approx(expectedHz(69, 2.0)).epsilon(0.01));
    CHECK(channel0AfterNegative->value == doctest::Approx(expectedHz(69)).epsilon(0.01));
    CHECK(channel1AfterNegative->value == doctest::Approx(expectedHz(69, -2.0)).epsilon(0.01));

    const PerformanceEvent positiveBend{
        0, track, 0, 4, PerformanceEventKind::pitchBend, 1, 0, 0.0F, 0.0F, 0, 16383};
    REQUIRE(engine->render(left.data(), right.data(), 256,
                           std::span<const PerformanceEvent>(&positiveBend, 1)));
    const auto channel1AfterPositive = lastVoice(*engine, probes, 1, true);
    REQUIRE(channel1AfterPositive);
    CHECK(channel1AfterPositive->value == doctest::Approx(expectedHz(69, 2.0)).epsilon(0.01));
}

TEST_CASE("same-sample CC volume, CC121 reset, sustain, and corrupted live controls") {
    Project project = makeProject({});
    std::string error;
    auto engine = compileProject(project, error);
    REQUIRE(engine);
    const auto probes = subscribeFrequencyProbes(*engine);
    for (const ProbeHandle probe : probes) REQUIRE(probe);
    const TrackHandle track = engine->find_track("r2.voice");
    REQUIRE(track);

    std::array<float, 256> left{}, right{};
    const std::array<PerformanceEvent, 2> mutedStart{{
        {0, track, 0, 0, PerformanceEventKind::controlChange, 3, 0, 0.0F, 0.0F, 7, 0},
        {0, track, 41, 1, PerformanceEventKind::noteOn, 3, 60, 1.0F, 0.0F, 0, 0},
    }};
    REQUIRE(engine->render(left.data(), right.data(), 256, mutedStart));
    CHECK(rms(left, right) < 1.0e-12);
    CHECK(lastVoice(*engine, probes, 3, true).has_value());

    const PerformanceEvent resetControllers{
        0, track, 0, 2, PerformanceEventKind::controlChange, 3, 0, 0.0F, 0.0F, 121, 0};
    REQUIRE(engine->render(left.data(), right.data(), 256,
                           std::span<const PerformanceEvent>(&resetControllers, 1)));
    CHECK(lastVoice(*engine, probes, 3, true).has_value()); // CC121 resets controls, not notes.
    CHECK(rms(left, right) > 1.0e-5);

    const std::uint64_t timelineBeforeInvalid = engine->frame_position();
    const std::uint64_t monotonicBeforeInvalid = engine->monotonic_frame_position();
    const PerformanceEvent invalidCc{
        0, track, 0, 3, PerformanceEventKind::controlChange, 3, 0, 0.0F, 0.0F, 7, 128};
    CHECK_FALSE(engine->render(left.data(), right.data(), 256,
                               std::span<const PerformanceEvent>(&invalidCc, 1)));
    CHECK(engine->frame_position() == timelineBeforeInvalid);
    CHECK(engine->monotonic_frame_position() == monotonicBeforeInvalid);
    const PerformanceEvent invalidBend{
        0, track, 0, 4, PerformanceEventKind::pitchBend, 3, 0, 0.0F, 0.0F, 0, 16384};
    CHECK_FALSE(engine->render(left.data(), right.data(), 256,
                               std::span<const PerformanceEvent>(&invalidBend, 1)));
    CHECK(engine->frame_position() == timelineBeforeInvalid);
    const PerformanceEvent releaseFirstNote{
        0, track, 41, 5, PerformanceEventKind::noteOff, 3, 60, 0.0F, 0.0F, 0, 0};
    REQUIRE(engine->render(left.data(), right.data(), 256,
                           std::span<const PerformanceEvent>(&releaseFirstNote, 1)));
    CHECK(rms(left, right) < 1.0e-8);


    const PerformanceEvent pedalDown{
        0, track, 0, 6, PerformanceEventKind::sustain, 2, 0, 0.0F, 1.0F, 0, 0};
    const PerformanceEvent sustainedNote{
        0, track, 52, 7, PerformanceEventKind::noteOn, 2, 67, 1.0F, 0.0F, 0, 0};
    const std::array<PerformanceEvent, 2> pedalStart{{pedalDown, sustainedNote}};
    REQUIRE(engine->render(left.data(), right.data(), 256, pedalStart));
    const PerformanceEvent noteOff{
        0, track, 52, 8, PerformanceEventKind::noteOff, 2, 67, 0.0F, 0.0F, 0, 0};
    REQUIRE(engine->render(left.data(), right.data(), 256,
                           std::span<const PerformanceEvent>(&noteOff, 1)));
    CHECK(lastVoice(*engine, probes, 2, true).has_value());
    CHECK(rms(left, right) > 1.0e-5);

    const PerformanceEvent pedalUp{
        0, track, 0, 9, PerformanceEventKind::sustain, 2, 0, 0.0F, 0.0F, 0, 0};
    REQUIRE(engine->render(left.data(), right.data(), 256,
                           std::span<const PerformanceEvent>(&pedalUp, 1)));
    CHECK(rms(left, right) < 1.0e-8);
}

TEST_CASE("arrangement controls keep canonical same-time order and expand clip offsets") {
    const std::vector<MidiControlPoint> orderedControls{
        makeControl("r2.cc", MusicalTime{0, 1}, MidiControlKind::controlChange, 0, 7, 32),
        makeControl("r2.bend", MusicalTime{0, 1}, MidiControlKind::pitchBend, 0, 0, 16383),
        makeControl("r2.reset", MusicalTime{0, 1}, MidiControlKind::controlChange, 0, 121, 0),
        makeControl("r2.center", MusicalTime{0, 1}, MidiControlKind::pitchBend, 0, 0, 8192),
    };
    const Note note = makeNote("r2.order.note", 69);
    Project controlledProject = makeProject({note}, orderedControls);
    Project baselineProject = makeProject({note});
    std::string error;
    auto controlled = compileProject(controlledProject, error);
    REQUIRE(controlled);
    auto baseline = compileProject(baselineProject, error);
    REQUIRE(baseline);
    const EngineScheduleView schedule = controlled->schedule();
    REQUIRE(schedule.midiControls.size() == orderedControls.size());
    for (std::size_t index = 0; index < orderedControls.size(); ++index) {
        CHECK(schedule.midiControls[index].frame == 0);
        CHECK(schedule.midiControls[index].kind == orderedControls[index].kind);
        CHECK(schedule.midiControls[index].channel == orderedControls[index].channel);
        CHECK(schedule.midiControls[index].controller == orderedControls[index].controller);
        CHECK(schedule.midiControls[index].value == orderedControls[index].value);
    }

    std::array<float, 256> controlledLeft{}, controlledRight{}, baselineLeft{}, baselineRight{};
    REQUIRE(controlled->render(controlledLeft.data(), controlledRight.data(), 256));
    REQUIRE(baseline->render(baselineLeft.data(), baselineRight.data(), 256));
    for (std::size_t index = 0; index < controlledLeft.size(); ++index) {
        CHECK(controlledLeft[index] == doctest::Approx(baselineLeft[index]).epsilon(1.0e-7));
        CHECK(controlledRight[index] == doctest::Approx(baselineRight[index]).epsilon(1.0e-7));
    }

    Project offsetProject = makeProject({},
        {makeControl("r2.offset.cc", MusicalTime{0, 1}, MidiControlKind::controlChange,
                     5, 11, 96)});
    offsetProject.patterns.front().loopDuration = MusicalTime{4, 1};
    Clip& clip = offsetProject.clips.front();
    clip.start = MusicalTime{4, 1};
    clip.length = MusicalTime{8, 1};
    clip.sourceOffset = MusicalTime{2, 1};
    clip.loop = true;
    auto offsetEngine = compileProject(offsetProject, error);
    REQUIRE(offsetEngine);
    const auto expanded = offsetEngine->schedule().midiControls;
    REQUIRE(expanded.size() == 3); // source-offset chase, then two repetitions
    CHECK(expanded[0].frame == offsetEngine->frame_at(MusicalTime{4, 1}));
    CHECK(expanded[1].frame == offsetEngine->frame_at(MusicalTime{6, 1}));
    CHECK(expanded[2].frame == offsetEngine->frame_at(MusicalTime{10, 1}));
    CHECK(std::abs(static_cast<double>(expanded[0].quarter) - 4.0) < 1.0e-9);
    CHECK(std::abs(static_cast<double>(expanded[1].quarter) - 6.0) < 1.0e-9);
    CHECK(std::abs(static_cast<double>(expanded[2].quarter) - 10.0) < 1.0e-9);

    Project clippedCommandsProject = makeProject({}, {
        makeControl("r2.offset.all-notes-off", MusicalTime{0, 1},
                    MidiControlKind::controlChange, 0, 123, 0),
        makeControl("r2.offset.all-sound-off", MusicalTime{0, 1},
                    MidiControlKind::controlChange, 0, 120, 0),
    });
    clippedCommandsProject.clips.front().length = MusicalTime{6, 1};
    clippedCommandsProject.clips.front().sourceOffset = MusicalTime{2, 1};
    auto clippedCommandsEngine = compileProject(clippedCommandsProject, error);
    REQUIRE_MESSAGE(clippedCommandsEngine != nullptr, error);
    CHECK(clippedCommandsEngine->schedule().midiControls.empty());
}

TEST_CASE("clip crop does not chase CC64 after an earlier CC120 or CC123") {
    for (const std::uint8_t resetController : {std::uint8_t{120}, std::uint8_t{123}}) {
        Note note = makeNote("r2.crop.pedal.note", 69);
        note.start = MusicalTime{3, 1};
        note.length = MusicalTime{1, 4};
        Project project = makeProject({note}, {
            makeControl("r2.crop.pedal.down", MusicalTime{0, 1},
                        MidiControlKind::controlChange, 0, 64, 127),
            makeControl("r2.crop.pedal.reset", MusicalTime{1, 1},
                        MidiControlKind::controlChange, 0, resetController, 0),
        });
        project.patterns.front().loopDuration = MusicalTime{4, 1};
        project.clips.front().length = MusicalTime{2, 1};
        project.clips.front().sourceOffset = MusicalTime{2, 1};
        std::string error;
        auto engine = compileProject(project, error, false, 512);
        REQUIRE_MESSAGE(engine != nullptr, error);
        CHECK(engine->schedule().midiControls.empty());

        std::array<float, 512> left{}, right{};
        while (engine->frame_position() < 24'576U) {
            const auto amount = static_cast<std::uint32_t>(std::min<std::uint64_t>(
                left.size(), 24'576U - engine->frame_position()));
            REQUIRE(engine->render(left.data(), right.data(), amount));
        }
        CHECK(rms(left, right) > 1.0e-5);
        while (engine->frame_position() < 32'768U) {
            const auto amount = static_cast<std::uint32_t>(std::min<std::uint64_t>(
                left.size(), 32'768U - engine->frame_position()));
            REQUIRE(engine->render(left.data(), right.data(), amount));
        }
        CHECK(rms(left, right) < 1.0e-12);
    }
}

TEST_CASE("scheduled sustain, controller reset, and all-notes-off are source scoped") {
    Note first = makeNote("r2.scheduled.sustain", 69, 0);
    first.length = MusicalTime{1, 1};
    Note second = makeNote("r2.scheduled.all-off", 72, 1);
    second.start = MusicalTime{2, 1};
    second.length = MusicalTime{2, 1};
    Project project = makeProject({first, second}, {
        makeControl("r2.scheduled.pedal0", MusicalTime{0, 1},
                    MidiControlKind::controlChange, 0, 64, 127),
        makeControl("r2.scheduled.reset0", MusicalTime{2, 1},
                    MidiControlKind::controlChange, 0, 121, 0),
        makeControl("r2.scheduled.pedal1", MusicalTime{2, 1},
                    MidiControlKind::controlChange, 1, 64, 127),
        makeControl("r2.scheduled.all-off1", MusicalTime{3, 1},
                    MidiControlKind::controlChange, 1, 123, 0),
    });
    std::string error;
    auto engine = compileProject(project, error, true, 512);
    REQUIRE_MESSAGE(engine != nullptr, error);
    const auto probes = subscribeFrequencyProbes(*engine);
    for (const ProbeHandle probe : probes) REQUIRE(probe);
    const TrackHandle track = engine->find_track("r2.voice");
    REQUIRE(track);
    std::array<float, 512> left{}, right{};
    REQUIRE(engine->seek(24'001));
    REQUIRE(engine->render(left.data(), right.data(), 1));
    CHECK(lastVoice(*engine, probes, 0, false, 69).has_value());

    const std::array<PerformanceEvent, 2> liveStart{{
        {0, track, 701, 1, PerformanceEventKind::controlChange, 1, 0,
         0.0F, 0.0F, 64, 127},
        {0, track, 701, 2, PerformanceEventKind::noteOn, 1, 67,
         1.0F, 0.0F, 0, 0},
    }};
    REQUIRE(engine->render(left.data(), right.data(), 1, liveStart));
    const PerformanceEvent liveOff{
        0, track, 701, 3, PerformanceEventKind::noteOff, 1, 67, 0.0F, 0.0F, 0, 0};
    REQUIRE(engine->render(left.data(), right.data(), 1,
                           std::span<const PerformanceEvent>(&liveOff, 1)));
    const auto advanceTo = [&](std::uint64_t target) {
        while (engine->frame_position() < target) {
            const auto amount = static_cast<std::uint32_t>(std::min<std::uint64_t>(
                left.size(), target - engine->frame_position()));
            if (!engine->render(left.data(), right.data(), amount)) return false;
        }
        return true;
    };
    REQUIRE(advanceTo(48'001));
    CHECK_FALSE(lastVoice(*engine, probes, 0, false, 69).has_value());
    CHECK(lastVoice(*engine, probes, 1, true, 67).has_value());
    CHECK(lastVoice(*engine, probes, 1, false, 72).has_value());

    REQUIRE(advanceTo(72'001));
    CHECK_FALSE(lastVoice(*engine, probes, 1, false, 72).has_value());
    CHECK(lastVoice(*engine, probes, 1, true, 67).has_value());

    const PerformanceEvent livePedalUp{
        0, track, 0, 4, PerformanceEventKind::sustain, 1, 0, 0.0F, 0.0F, 0, 0};
    REQUIRE(engine->render(left.data(), right.data(), 1,
                           std::span<const PerformanceEvent>(&livePedalUp, 1)));
    CHECK_FALSE(lastVoice(*engine, probes, 1, true, 67).has_value());

    const std::array<PerformanceEvent, 2> secondLiveStart{{
        {0, track, 0, 5, PerformanceEventKind::controlChange, 1, 0,
         0.0F, 0.0F, 64, 127},
        {0, track, 702, 6, PerformanceEventKind::noteOn, 1, 65,
         1.0F, 0.0F, 0, 0},
    }};
    REQUIRE(engine->render(left.data(), right.data(), 1, secondLiveStart));
    const PerformanceEvent secondLiveOff{
        0, track, 702, 7, PerformanceEventKind::noteOff, 1, 65, 0.0F, 0.0F, 0, 0};
    REQUIRE(engine->render(left.data(), right.data(), 1,
                           std::span<const PerformanceEvent>(&secondLiveOff, 1)));
    const PerformanceEvent liveAllNotesOff{
        0, track, 0, 8, PerformanceEventKind::allNotesOff, 1, 0, 0.0F, 0.0F, 0, 0};
    REQUIRE(engine->render(left.data(), right.data(), 1,
                           std::span<const PerformanceEvent>(&liveAllNotesOff, 1)));
    CHECK_FALSE(lastVoice(*engine, probes, 1, true, 65).has_value());
}

TEST_CASE("scheduled sustain and reset reach sampler and drum-rack voices") {
    std::vector<Stereo> pcm(48'000, Stereo{0.5F, 0.5F});
    const auto assetFor = [&](std::string_view id) {
        return AudioAssetView{id, pcm.data(), pcm.size(), 48'000};
    };
    for (const std::string_view kind : {std::string_view("sampler"),
                                        std::string_view("drums")}) {
        const std::string suffix(kind);
        Project project;
        project.id = "r2.scheduled." + suffix + ".project";
        project.name = "Scheduled sampler pedal test";
        project.sampleRate = 48'000;
        project.tempoMap = {{MusicalTime{0, 1}, 120.0, {}}};
        Track master;
        master.id = "r2.scheduled." + suffix + ".master";
        master.kind = TrackKind::master;
        master.order = 100;
        Track instrument;
        instrument.id = "r2.scheduled." + suffix + ".track";
        instrument.kind = TrackKind::instrument;
        instrument.outputId = master.id;
        const std::string deviceId = "r2.scheduled." + suffix;
        const std::string limiterId = "r2.scheduled." + suffix + ".limiter";
        instrument.deviceIds = {deviceId, limiterId};
        project.tracks = {master, instrument};

        const std::string assetId = "r2.scheduled." + suffix + ".asset";
        project.assets.push_back({assetId, "r2.scheduled.asset.hash", "audio/wav",
                                  "memory:r2.scheduled.asset", 48'000, 2, pcm.size(), {}});
        Device device;
        device.id = "r2.scheduled." + suffix;
        device.kind = suffix;
        device.assetIds = {assetId};
        SamplePad pad;
        pad.id = "r2.scheduled." + suffix + ".pad";
        pad.key = 60;
        pad.assetId = assetId;
        pad.endFrame = pcm.size();
        pad.loop = true;
        pad.loopEndFrame = pcm.size();
        device.pads.push_back(pad);
        project.devices.push_back(std::move(device));
        Device limiter;
        limiter.id = limiterId;
        limiter.kind = "limiter";
        limiter.parameters = {{"lookahead_frames", 16.0}, {"ceiling_db", 0.0}};
        project.devices.push_back(std::move(limiter));

        Pattern pattern;
        pattern.id = "r2.scheduled." + suffix + ".pattern";
        pattern.loopDuration = MusicalTime{4, 1};
        Note note = makeNote("r2.scheduled." + suffix + ".note", 60);
        note.length = MusicalTime{1, 1};
        pattern.notes.push_back(note);
        pattern.midiControls = {
            makeControl("r2.scheduled." + suffix + ".pedal", MusicalTime{0, 1},
                        MidiControlKind::controlChange, 0, 64, 127),
            makeControl("r2.scheduled." + suffix + ".reset", MusicalTime{2, 1},
                        MidiControlKind::controlChange, 0, 121, 0),
        };
        project.patterns.push_back(pattern);
        Clip clip;
        clip.id = "r2.scheduled." + suffix + ".clip";
        clip.trackId = instrument.id;
        clip.length = MusicalTime{4, 1};
        clip.patternId = pattern.id;
        project.clips.push_back(clip);

        const AudioAssetView asset = assetFor(assetId);
        EngineCompileOptions options;
        options.assets = std::span<const AudioAssetView>(&asset, 1);
        EngineConfig config;
        config.maxFrames = 512;
        std::string error;
        auto engine = Engine::compile(project, config, options, &error);
        REQUIRE_MESSAGE(engine != nullptr, error);
        CHECK(engine->latency_frames() == 16U);
        std::array<float, 512> left{}, right{};
        const auto advanceTo = [&](std::uint64_t target) {
            while (engine->frame_position() < target) {
                const auto amount = static_cast<std::uint32_t>(std::min<std::uint64_t>(
                    left.size(), target - engine->frame_position()));
                if (!engine->render(left.data(), right.data(), amount)) return false;
            }
            return true;
        };
        REQUIRE(advanceTo(24'512));
        CHECK(rms(left, right) > 1.0e-5);
        REQUIRE(advanceTo(48'512));
        CHECK(rms(left, right) < 1.0e-12);
    }
}

TEST_CASE("Engine CC120 hard-silences selected MIDI source without harming arrangement voices") {
    Project project = makeProject({makeNote("r2.cc120.arrangement", 72)});
    Track other;
    other.id = "r2.cc120.other";
    other.name = "Other instrument";
    other.kind = TrackKind::instrument;
    other.order = 1;
    other.outputId = "r2.master";
    other.deviceIds = {"r2.cc120.other.synth"};
    project.tracks.push_back(other);
    project.devices.push_back(makeSynthDevice("r2.cc120.other.synth"));
    std::string error;
    auto engine = compileProject(project, error);
    REQUIRE_MESSAGE(engine != nullptr, error);
    const auto probes = subscribeFrequencyProbes(*engine);
    for (const ProbeHandle probe : probes) REQUIRE(probe);
    const TrackHandle track = engine->find_track("r2.voice");
    REQUIRE(track);
    const TrackHandle otherTrack = engine->find_track("r2.cc120.other");
    REQUIRE(otherTrack);

    std::array<float, 256> left{}, right{};
    PerformanceEvent first{0, track, 701, 1, PerformanceEventKind::noteOn,
                           0, 69, 1.0F, 0.0F, 0, 0};
    first.sourceSlot = 2;
    PerformanceEvent sameChannelOtherSource{0, track, 702, 2,
        PerformanceEventKind::noteOn, 0, 65, 1.0F, 0.0F, 0, 0};
    sameChannelOtherSource.sourceSlot = 5;
    PerformanceEvent otherChannelSameSource{0, track, 703, 3,
        PerformanceEventKind::noteOn, 2, 60, 1.0F, 0.0F, 0, 0};
    otherChannelSameSource.sourceSlot = 5;
    PerformanceEvent otherTrackFirst{0, otherTrack, 704, 4,
        PerformanceEventKind::noteOn, 0, 67, 1.0F, 0.0F, 0, 0};
    otherTrackFirst.sourceSlot = 2;
    PerformanceEvent otherTrackSecond{0, otherTrack, 705, 5,
        PerformanceEventKind::noteOn, 0, 68, 1.0F, 0.0F, 0, 0};
    otherTrackSecond.sourceSlot = 5;
    const std::array<PerformanceEvent, 5> starts{
        first, sameChannelOtherSource, otherChannelSameSource,
        otherTrackFirst, otherTrackSecond};
    REQUIRE(engine->render(left.data(), right.data(), 1, starts));
    CHECK(engine->has_live_performance_for_track(otherTrack));
    CHECK(lastVoice(*engine, probes, 0, false, 72).has_value());
    CHECK(lastVoice(*engine, probes, 0, true, 69).has_value());
    CHECK(lastVoice(*engine, probes, 0, true, 65).has_value());
    CHECK(lastVoice(*engine, probes, 2, true, 60).has_value());
    CHECK(engine->has_live_performance_for_track(otherTrack));

    PerformanceEvent directCc120{0, track, 0, 4, PerformanceEventKind::controlChange,
                                 0, 0, 0.0F, 0.0F, 120, 0};
    directCc120.sourceSlot = 2;
    REQUIRE(engine->render(left.data(), right.data(), 1,
                           std::span<const PerformanceEvent>(&directCc120, 1)));
    CHECK_FALSE(lastVoice(*engine, probes, 0, true, 69).has_value());
    CHECK(lastVoice(*engine, probes, 0, true, 65).has_value());
    CHECK(lastVoice(*engine, probes, 2, true, 60).has_value());
    CHECK(lastVoice(*engine, probes, 0, false, 72).has_value());
    CHECK(engine->has_live_performance_for_track(otherTrack));

    PerformanceEvent mappedCc120{0, track, 0, 5, PerformanceEventKind::allNotesOff,
                                 0, 0, 0.0F, 0.0F, 120, 0};
    mappedCc120.sourceSlot = 5;
    REQUIRE(engine->render(left.data(), right.data(), 1,
                           std::span<const PerformanceEvent>(&mappedCc120, 1)));
    CHECK_FALSE(lastVoice(*engine, probes, 0, true, 65).has_value());
    CHECK(lastVoice(*engine, probes, 2, true, 60).has_value());
    CHECK(lastVoice(*engine, probes, 0, false, 72).has_value());

    PerformanceEvent cc123{0, track, 0, 6, PerformanceEventKind::allNotesOff,
                           2, 0, 0.0F, 0.0F, 123, 0};
    cc123.sourceSlot = 5;
    REQUIRE(engine->render(left.data(), right.data(), 1,
                           std::span<const PerformanceEvent>(&cc123, 1)));
    CHECK_FALSE(lastVoice(*engine, probes, 2, true, 60).has_value());
    CHECK(lastVoice(*engine, probes, 0, false, 72).has_value());
    CHECK_FALSE(engine->has_live_performance_for_track(track));
    CHECK(engine->has_live_performance_for_track(otherTrack));
}

TEST_CASE("scheduled CC123 preserves one-shot drums while CC120 cuts them immediately") {
    std::vector<Stereo> pcm(48'000, Stereo{0.5F, 0.5F});
    std::array<double, 2> outputRms{};
    const std::array<std::uint8_t, 2> controllers{123, 120};
    for (std::size_t index = 0; index < controllers.size(); ++index) {
        const std::uint8_t controller = controllers[index];
        const std::string suffix = std::to_string(controller);
        const std::string assetId = "r2.oneshot." + suffix + ".asset";
        Project project;
        project.id = "r2.oneshot." + suffix + ".project";
        project.name = "Scheduled one-shot MIDI command";
        project.sampleRate = 48'000;
        project.tempoMap = {{MusicalTime{0, 1}, 120.0, {}}};
        Track master;
        master.id = "r2.oneshot.master";
        master.kind = TrackKind::master;
        master.order = 100;
        Track instrument;
        instrument.id = "r2.oneshot.track";
        instrument.kind = TrackKind::instrument;
        instrument.outputId = master.id;
        instrument.deviceIds = {"r2.oneshot.drums"};
        project.tracks = {master, instrument};
        project.assets.push_back({assetId, "r2.oneshot.asset.hash", "audio/wav",
                                  "memory:r2.oneshot.asset", 48'000, 2, pcm.size(), {}});

        Device drums;
        drums.id = "r2.oneshot.drums";
        drums.kind = "drums";
        drums.assetIds = {assetId};
        SamplePad pad;
        pad.id = "r2.oneshot.pad";
        pad.key = 60;
        pad.assetId = assetId;
        pad.endFrame = pcm.size();
        drums.pads.push_back(pad);
        project.devices.push_back(std::move(drums));

        Pattern pattern;
        pattern.id = "r2.oneshot.pattern";
        pattern.loopDuration = MusicalTime{4, 1};
        Note note = makeNote("r2.oneshot.note", 60);
        note.length = MusicalTime{2, 1};
        pattern.notes.push_back(note);
        pattern.midiControls.push_back(makeControl(
            "r2.oneshot.command", MusicalTime{1, 4},
            MidiControlKind::controlChange, 0, controller, 0));
        project.patterns.push_back(std::move(pattern));
        Clip clip;
        clip.id = "r2.oneshot.clip";
        clip.trackId = instrument.id;
        clip.length = MusicalTime{4, 1};
        clip.patternId = "r2.oneshot.pattern";
        project.clips.push_back(std::move(clip));

        const AudioAssetView asset{assetId, pcm.data(), pcm.size(), 48'000};
        EngineCompileOptions options;
        options.assets = std::span<const AudioAssetView>(&asset, 1);
        EngineConfig config;
        config.maxFrames = 512;
        std::string error;
        auto engine = Engine::compile(project, config, options, &error);
        REQUIRE_MESSAGE(engine != nullptr, error);
        std::array<float, 512> left{}, right{};
        while (engine->frame_position() < 12'288U) {
            const auto amount = static_cast<std::uint32_t>(std::min<std::uint64_t>(
                left.size(), 12'288U - engine->frame_position()));
            REQUIRE(engine->render(left.data(), right.data(), amount));
        }
        outputRms[index] = rms(left, right);
    }
    CHECK(outputRms[0] > 1.0e-5);  // CC123 releases gated notes, not one-shots.
    CHECK(outputRms[1] < 1.0e-12); // CC120 cuts even a one-shot in flight.
}

TEST_CASE("PDC CC120 stops only the selected track for a MIDI source") {
    Project project = makeProject({});
    project.tracks.back().deviceIds.push_back("r2.cc120.pdc.limiter");
    Device limiter;
    limiter.id = "r2.cc120.pdc.limiter";
    limiter.kind = "limiter";
    limiter.parameters = {{"lookahead_frames", 1.0}, {"ceiling_db", 0.0}};
    project.devices.push_back(std::move(limiter));

    Track other;
    other.id = "r2.cc120.pdc.other";
    other.name = "Other instrument";
    other.kind = TrackKind::instrument;
    other.order = 1;
    other.outputId = "r2.master";
    other.deviceIds = {"r2.cc120.pdc.other.synth"};
    project.tracks.push_back(std::move(other));
    project.devices.push_back(makeSynthDevice("r2.cc120.pdc.other.synth"));

    EngineConfig config;
    config.maxFrames = 512;
    std::string error;
    auto engine = Engine::compile(project, config, {}, &error);
    REQUIRE_MESSAGE(engine != nullptr, error);
    CHECK(engine->latency_frames() == 1U);
    const TrackHandle firstTrack = engine->find_track("r2.voice");
    const TrackHandle otherTrack = engine->find_track("r2.cc120.pdc.other");
    REQUIRE(firstTrack);
    REQUIRE(otherTrack);
    std::array<float, 512> left{}, right{};
    PerformanceEvent firstNote{0, firstTrack, 801, 1,
        PerformanceEventKind::noteOn, 0, 60, 1.0F, 0.0F, 0, 0};
    firstNote.sourceSlot = 6;
    PerformanceEvent otherNote{0, otherTrack, 802, 2,
        PerformanceEventKind::noteOn, 0, 64, 1.0F, 0.0F, 0, 0};
    otherNote.sourceSlot = 6;
    const std::array<PerformanceEvent, 2> notes{firstNote, otherNote};
    REQUIRE(engine->render(left.data(), right.data(), 1, notes));
    CHECK(engine->has_live_performance_for_track(firstTrack));
    CHECK(engine->has_live_performance_for_track(otherTrack));

    PerformanceEvent stop{0, firstTrack, 0, 3,
        PerformanceEventKind::allNotesOff, 0, 0, 0.0F, 0.0F, 120, 0};
    stop.sourceSlot = 6;
    REQUIRE(engine->render(left.data(), right.data(), 1,
                           std::span<const PerformanceEvent>(&stop, 1)));
    CHECK_FALSE(engine->has_live_performance_for_track(firstTrack));
    CHECK(engine->has_live_performance_for_track(otherTrack));
}

TEST_CASE("internal CC121 replay preserves live sustain until an external pedal-up") {
    Project project = makeProject({});
    std::string error;
    auto engine = compileProject(project, error);
    REQUIRE_MESSAGE(engine != nullptr, error);
    const auto probes = subscribeFrequencyProbes(*engine);
    for (const ProbeHandle probe : probes) REQUIRE(probe);
    const TrackHandle track = engine->find_track("r2.voice");
    REQUIRE(track);
    std::array<float, 256> left{}, right{};

    PerformanceEvent pedalDown{0, track, 0, 1, PerformanceEventKind::sustain,
        0, 0, 0.0F, 1.0F, 0, 0};
    pedalDown.sourceSlot = 5;
    PerformanceEvent noteOn{0, track, 901, 2, PerformanceEventKind::noteOn,
        0, 60, 1.0F, 0.0F, 0, 0};
    noteOn.sourceSlot = 5;
    PerformanceEvent noteOff{0, track, 901, 3, PerformanceEventKind::noteOff,
        0, 60, 0.0F, 0.0F, 0, 0};
    noteOff.sourceSlot = 5;
    const std::array<PerformanceEvent, 3> heldUnderPedal{pedalDown, noteOn, noteOff};
    REQUIRE(engine->render(left.data(), right.data(), 1, heldUnderPedal));
    CHECK(lastVoice(*engine, probes, 0, true, 60).has_value());

    PerformanceEvent internalReset{0, track, 0, 4,
        PerformanceEventKind::controlChange, 0, 0, 0.0F, 0.0F, 121, 0};
    internalReset.internalControlReset = true;
    internalReset.sourceSlot = kUnspecifiedMidiSourceSlot;
    REQUIRE(engine->render(left.data(), right.data(), 1,
                           std::span<const PerformanceEvent>(&internalReset, 1)));
    CHECK(lastVoice(*engine, probes, 0, true, 60).has_value());

    PerformanceEvent pedalUp{0, track, 0, 5, PerformanceEventKind::sustain,
        0, 0, 0.0F, 0.0F, 0, 0};
    pedalUp.sourceSlot = 5;
    REQUIRE(engine->render(left.data(), right.data(), 1,
                           std::span<const PerformanceEvent>(&pedalUp, 1)));
    CHECK_FALSE(lastVoice(*engine, probes, 0, true, 60).has_value());
}

TEST_CASE("seek reconstructs arrangement bend and stop clears it before live monitoring") {
    Project project = makeProject({makeNote("r2.seek.note", 69)},
        {makeControl("r2.seek.bend", MusicalTime{0, 1}, MidiControlKind::pitchBend,
                     0, 0, 0)});
    std::string error;
    auto engine = compileProject(project, error);
    REQUIRE(engine);
    const auto probes = subscribeFrequencyProbes(*engine);
    for (const ProbeHandle probe : probes) REQUIRE(probe);
    REQUIRE(engine->seek(24'000));

    std::array<float, 256> left{}, right{};
    REQUIRE(engine->render(left.data(), right.data(), 1));
    const auto arranged = lastVoice(*engine, probes, 0, false);
    REQUIRE(arranged);
    CHECK(arranged->value == doctest::Approx(expectedHz(69, -2.0)).epsilon(0.01));

    engine->stop(true);
    const TrackHandle track = engine->find_track("r2.voice");
    REQUIRE(track);
    const PerformanceEvent liveNote{
        0, track, 77, 1, PerformanceEventKind::noteOn, 0, 69, 1.0F, 0.0F, 0, 0};
    REQUIRE(engine->render_monitor(left.data(), right.data(), 1,
                                   std::span<const PerformanceEvent>(&liveNote, 1)));
    const auto live = lastVoice(*engine, probes, 0, true);
    REQUIRE(live);
    CHECK(live->value == doctest::Approx(expectedHz(69)).epsilon(0.01));
}

TEST_CASE("controller-only state follows unchanged instrument routing but not replacements") {
    Project sourceProject = makeProject({});
    std::string error;
    auto source = compileProject(sourceProject, error);
    REQUIRE(source);
    const TrackHandle sourceTrack = source->find_track("r2.voice");
    REQUIRE(sourceTrack);

    std::array<float, 256> left{}, right{};
    const std::array<PerformanceEvent, 2> controllerOnly{{
        {0, sourceTrack, 0, 0, PerformanceEventKind::controlChange, 0, 0,
         0.0F, 0.0F, 7, 0},
        {0, sourceTrack, 0, 1, PerformanceEventKind::pitchBend, 0, 0,
         0.0F, 0.0F, 0, 0},
    }};
    REQUIRE(source->render(left.data(), right.data(), 1, controllerOnly));
    CHECK_FALSE(source->has_live_performance_for_track(sourceTrack));
    const EnginePerformanceStateMetadata state = source->performance_state_metadata();

    Project unrelatedEdit = sourceProject;
    Track other;
    other.id = "r2.other";
    other.name = "Unrelated instrument";
    other.kind = TrackKind::instrument;
    other.order = 1;
    other.outputId = "r2.master";
    other.deviceIds = {"r2.other.synth"};
    unrelatedEdit.tracks.push_back(other);
    unrelatedEdit.devices.push_back(makeSynthDevice("r2.other.synth"));
    auto unchangedRoute = compileProject(unrelatedEdit, error);
    REQUIRE(unchangedRoute);
    REQUIRE(unchangedRoute->prepare_live_performance_state_transfer_from(state));
    REQUIRE(unchangedRoute->can_apply_live_performance_state_transfer_from(*source));
    REQUIRE(unchangedRoute->apply_live_performance_state_transfer_from(*source));
    CHECK_FALSE(unchangedRoute->has_live_performance_for_track(
        unchangedRoute->find_track("r2.voice")));

    const TrackHandle unchangedTrack = unchangedRoute->find_track("r2.voice");
    REQUIRE(unchangedTrack);
    const PerformanceEvent unchangedNote{
        0, unchangedTrack, 91, 2, PerformanceEventKind::noteOn, 0, 69,
        1.0F, 0.0F, 0, 0};
    REQUIRE(unchangedRoute->render(left.data(), right.data(), 256,
                                   std::span<const PerformanceEvent>(&unchangedNote, 1)));
    CHECK(rms(left, right) < 1.0e-12); // CC7=0 follows the unchanged instrument route.

    Project replacementEdit = sourceProject;
    Track* replacementTrackModel = findTrack(replacementEdit, "r2.voice");
    Device* replacementDevice = findDevice(replacementEdit, "r2.synth");
    REQUIRE(replacementTrackModel);
    REQUIRE(replacementDevice);
    replacementTrackModel->deviceIds = {"r2.replacement.synth"};
    replacementDevice->id = "r2.replacement.synth";
    auto replacement = compileProject(replacementEdit, error, false);
    REQUIRE_MESSAGE(replacement != nullptr, error);
    REQUIRE(replacement->prepare_live_performance_state_transfer_from(state));
    CHECK(replacement->can_apply_live_performance_state_transfer_from(*source));
    REQUIRE(replacement->apply_live_performance_state_transfer_from(*source));
    const TrackHandle replacementTrack = replacement->find_track("r2.voice");
    REQUIRE(replacementTrack);
    CHECK_FALSE(replacement->has_live_performance_for_track(replacementTrack));
    const PerformanceEvent replacementNote{
        0, replacementTrack, 92, 3, PerformanceEventKind::noteOn, 0, 69,
        1.0F, 0.0F, 0, 0};
    REQUIRE(replacement->render(left.data(), right.data(), 256,
                                std::span<const PerformanceEvent>(&replacementNote, 1)));
    CHECK(rms(left, right) > 1.0e-5); // Replaced instruments start with neutral performance controls.
}

TEST_CASE("stop(true) preserves muted release tails and leaves new notes neutral") {
    Project project = makeProject({});
    project.devices.front().parameters["release_ms"] = 5000.0;
    std::string error;
    auto engine = compileProject(project, error, false, 4096);
    REQUIRE_MESSAGE(engine != nullptr, error);
    const TrackHandle track = engine->find_track("r2.voice");
    REQUIRE(track);

    std::array<float, 4096> left{}, right{};
    const std::array<PerformanceEvent, 2> start{{
        {0, track, 0, 0, PerformanceEventKind::controlChange, 3, 0,
         0.0F, 0.0F, 7, 0},
        {0, track, 10, 1, PerformanceEventKind::noteOn, 3, 69,
         1.0F, 0.0F, 0, 0},
    }};
    REQUIRE(engine->render(left.data(), right.data(), 4096, start));
    const PerformanceEvent noteOff{
        0, track, 10, 2, PerformanceEventKind::noteOff, 3, 69,
        0.0F, 0.0F, 0, 0};
    REQUIRE(engine->render(left.data(), right.data(), 4096,
                           std::span<const PerformanceEvent>(&noteOff, 1)));
    CHECK(rms(left, right) < 1.0e-12);

    engine->stop(true);
    REQUIRE(engine->render(left.data(), right.data(), 4096));
    CHECK(rms(left, right) < 1.0e-12);

    const PerformanceEvent newNote{
        0, track, 11, 3, PerformanceEventKind::noteOn, 3, 69,
        1.0F, 0.0F, 0, 0};
    REQUIRE(engine->render(left.data(), right.data(), 4096,
                           std::span<const PerformanceEvent>(&newNote, 1)));
    CHECK(rms(left, right) > 1.0e-5);
}

TEST_CASE("stop(true) preserves pitch bend on a real release tail") {
    Project project = makeProject({});
    project.devices.front().parameters["waveform"] = 0.0;
    project.devices.front().parameters["release_ms"] = 5000.0;
    std::string error;
    auto engine = compileProject(project, error, true, 4096);
    REQUIRE_MESSAGE(engine != nullptr, error);
    const auto probes = subscribeFrequencyProbes(*engine);
    for (const ProbeHandle probe : probes) REQUIRE(probe);
    const TrackHandle track = engine->find_track("r2.voice");
    REQUIRE(track);

    std::array<float, 4096> left{}, right{};
    const std::array<PerformanceEvent, 2> start{{
        {0, track, 0, 0, PerformanceEventKind::pitchBend, 2, 0,
         0.0F, 0.0F, 0, 16383},
        {0, track, 20, 1, PerformanceEventKind::noteOn, 2, 69,
         1.0F, 0.0F, 0, 0},
    }};
    REQUIRE(engine->render(left.data(), right.data(), 4096, start));
    const PerformanceEvent noteOff{
        0, track, 20, 2, PerformanceEventKind::noteOff, 2, 69,
        0.0F, 0.0F, 0, 0};
    REQUIRE(engine->render(left.data(), right.data(), 4096,
                           std::span<const PerformanceEvent>(&noteOff, 1)));
    const double beforeStopHz = estimateFrequency(left, 48'000.0);
    CHECK(rms(left, right) > 1.0e-5);
    CHECK(beforeStopHz == doctest::Approx(expectedHz(69, 2.0)).epsilon(0.05));

    engine->stop(true);
    REQUIRE(engine->render(left.data(), right.data(), 4096));
    const double afterStopHz = estimateFrequency(left, 48'000.0);
    CHECK(rms(left, right) > 1.0e-5);
    CHECK(afterStopHz == doctest::Approx(expectedHz(69, 2.0)).epsilon(0.05));
    CHECK(afterStopHz == doctest::Approx(beforeStopHz).epsilon(0.02));

    const PerformanceEvent newNote{
        0, track, 21, 3, PerformanceEventKind::noteOn, 2, 60,
        1.0F, 0.0F, 0, 0};
    REQUIRE(engine->render(left.data(), right.data(), 4096,
                           std::span<const PerformanceEvent>(&newNote, 1)));
    CHECK(rms(left, right) > 1.0e-5);
    const auto neutralVoice = lastVoice(*engine, probes, 2, true, 60);
    REQUIRE(neutralVoice);
    CHECK(neutralVoice->value == doctest::Approx(expectedHz(60)).epsilon(0.01));
}

TEST_CASE("one-frame empty-control carry loops keep live performance audible") {
    Project project = makeProject({});
    project.devices.front().parameters["release_ms"] = 1000.0;
    std::string error;
    auto engine = compileProject(project, error, false);
    REQUIRE_MESSAGE(engine != nullptr, error);
    REQUIRE(engine->set_loop({0, 1, LoopMode::carryEffectTails}));
    const TrackHandle track = engine->find_track("r2.voice");
    REQUIRE(track);

    std::array<float, 512> left{}, right{};
    const std::array<PerformanceEvent, 2> start{{
        {0, track, 0, 0, PerformanceEventKind::controlChange, 4, 0,
         0.0F, 0.0F, 7, 127},
        {0, track, 30, 1, PerformanceEventKind::noteOn, 4, 69,
         1.0F, 0.0F, 0, 0},
    }};
    REQUIRE(engine->render(left.data(), right.data(), 512, start));
    CHECK(engine->frame_position() == 0);
    CHECK(engine->monotonic_frame_position() == 512);
    CHECK(rms(left, right) > 1.0e-5);
}

TEST_CASE("carry loops restore only changed arrangement channels across CC7 and CC121") {
    Project project = makeProject({makeNote("r2.loop.arranged", 69)}, {
        makeControl("r2.loop.mute", MusicalTime{1, 4000},
                    MidiControlKind::controlChange, 0, 7, 0),
        makeControl("r2.loop.reset", MusicalTime{1, 2000},
                    MidiControlKind::controlChange, 0, 121, 0),
    });
    std::string error;
    auto engine = compileProject(project, error, false);
    REQUIRE_MESSAGE(engine != nullptr, error);
    REQUIRE(engine->set_loop({0, 24, LoopMode::carryEffectTails}));
    const auto& controls = engine->schedule().midiControls;
    REQUIRE(controls.size() == 2);
    CHECK(controls[0].frame == 6);
    CHECK(controls[1].frame == 12);

    std::array<float, 96> left{}, right{};
    REQUIRE(engine->render(left.data(), right.data(), 96));
    CHECK(rmsRange(left, right, 1, 6) > 1.0e-5);
    CHECK(rmsRange(left, right, 6, 12) < 1.0e-12);
    CHECK(rmsRange(left, right, 13, 24) > 1.0e-5);
    CHECK(rmsRange(left, right, 25, 30) > 1.0e-5);
    CHECK(rmsRange(left, right, 30, 36) < 1.0e-12);
    CHECK(rmsRange(left, right, 37, 48) > 1.0e-5);
}

TEST_CASE("carry loops restore controls skipped by a seek or late loop setup") {
    const auto renderAfterSeekPastEnd = [](bool installLoopBeforeSeek) {
        Project project = makeProject({makeNote("r2.seek.loop.note", 69)}, {
            makeControl("r2.seek.loop.mute", MusicalTime{1, 500},
                        MidiControlKind::controlChange, 0, 7, 0),
        });
        std::string error;
        auto engine = compileProject(project, error, false);
        REQUIRE_MESSAGE(engine != nullptr, error);
        if (installLoopBeforeSeek)
            REQUIRE(engine->set_loop({0, 24, LoopMode::carryEffectTails}));
        REQUIRE(engine->seek(49));
        if (!installLoopBeforeSeek)
            REQUIRE(engine->set_loop({0, 24, LoopMode::carryEffectTails}));

        std::array<float, 32> left{}, right{};
        REQUIRE(engine->render(left.data(), right.data(), 32));
        return rmsRange(left, right, 1, 24);
    };
    CHECK(renderAfterSeekPastEnd(true) > 1.0e-5);
    CHECK(renderAfterSeekPastEnd(false) > 1.0e-5);
}

TEST_CASE("carry loops restore sustain state without snapshotting one-shot off commands") {
    const auto addLookahead = [](Project& project, std::string id) {
        project.tracks.back().deviceIds.push_back(id);
        Device limiter;
        limiter.id = std::move(id);
        limiter.kind = "limiter";
        limiter.parameters = {{"lookahead_frames", 16.0}, {"ceiling_db", 0.0}};
        project.devices.push_back(std::move(limiter));
    };
    for (const bool delayed : {false, true}) {
        Note note = makeNote("r2.loop.pedal.note", 69);
        note.start = MusicalTime{1, 4000};
        note.length = MusicalTime{1, 4000};
        Project project = makeProject({note}, {
            makeControl("r2.loop.pedal.down", MusicalTime{0, 1},
                        MidiControlKind::controlChange, 0, 64, 127),
        });
        if (delayed) addLookahead(project, "r2.loop.pedal.limiter");
        std::string error;
        auto engine = compileProject(project, error, false, 512);
        REQUIRE_MESSAGE(engine != nullptr, error);
        CHECK(engine->latency_frames() == (delayed ? 16U : 0U));
        REQUIRE(engine->set_loop({6, 24, LoopMode::carryEffectTails}));
        std::array<float, 96> left{}, right{};
        REQUIRE(engine->render(left.data(), right.data(), 96));
        CHECK(rmsRange(left, right, 13, 24) > 1.0e-5);
        CHECK(rmsRange(left, right, 31, 42) > 1.0e-5);
    }

    for (const bool delayed : {false, true}) {
        Note note = makeNote("r2.loop.panic.note", 69);
        note.start = MusicalTime{1, 2000};
        note.length = MusicalTime{1, 4000};
        Project project = makeProject({note}, {
            makeControl("r2.loop.panic.pedal", MusicalTime{0, 1},
                        MidiControlKind::controlChange, 0, 64, 127),
            makeControl("r2.loop.panic.off", MusicalTime{1, 4000},
                        MidiControlKind::controlChange, 0, 123, 0),
            makeControl("r2.loop.panic.changed", MusicalTime{1, 1600},
                        MidiControlKind::controlChange, 0, 7, 127),
        });
        if (delayed) addLookahead(project, "r2.loop.panic.limiter");
        std::string error;
        auto engine = compileProject(project, error, false, 512);
        REQUIRE_MESSAGE(engine != nullptr, error);
        CHECK(engine->latency_frames() == (delayed ? 16U : 0U));
        REQUIRE(engine->set_loop({12, 30, LoopMode::carryEffectTails}));
        std::array<float, 96> left{}, right{};
        REQUIRE(engine->render(left.data(), right.data(), 96));
        CHECK(rmsRange(left, right, 19, 30) < 1.0e-12);
        CHECK(rmsRange(left, right, 37, 48) < 1.0e-12);
    }

    for (const bool delayed : {false, true}) {
        Note note = makeNote("r2.loop.sound-off.note", 69);
        note.start = MusicalTime{1, 2000};
        note.length = MusicalTime{1, 4000};
        Project project = makeProject({note}, {
            makeControl("r2.loop.sound-off.pedal", MusicalTime{0, 1},
                        MidiControlKind::controlChange, 0, 64, 127),
            makeControl("r2.loop.sound-off.command", MusicalTime{1, 4000},
                        MidiControlKind::controlChange, 0, 120, 0),
            makeControl("r2.loop.sound-off.changed", MusicalTime{1, 1600},
                        MidiControlKind::controlChange, 0, 7, 127),
        });
        if (delayed) addLookahead(project, "r2.loop.sound-off.limiter");
        std::string error;
        auto engine = compileProject(project, error, false, 512);
        REQUIRE_MESSAGE(engine != nullptr, error);
        CHECK(engine->latency_frames() == (delayed ? 16U : 0U));
        REQUIRE(engine->set_loop({12, 30, LoopMode::carryEffectTails}));
        std::array<float, 96> left{}, right{};
        REQUIRE(engine->render(left.data(), right.data(), 96));
        CHECK(rmsRange(left, right, 13, 18) > 1.0e-5);
        CHECK(rmsRange(left, right, 19, 30) < 1.0e-12);
        CHECK(rmsRange(left, right, 37, 48) < 1.0e-12);
    }
}

TEST_CASE("chromatic sampler receives channel bend and CC controls for live voices") {
    Project project;
    project.id = "r2.midirender.sampler.project";
    project.name = "Chromatic sampler MIDI control test";
    project.sampleRate = 48'000;
    project.tempoMap = {{MusicalTime{0, 1}, 120.0, {}}};

    Track master;
    master.id = "r2.sampler.master";
    master.kind = TrackKind::master;
    master.order = 100;
    Track instrument;
    instrument.id = "r2.sampler.track";
    instrument.kind = TrackKind::instrument;
    instrument.order = 0;
    instrument.outputId = master.id;
    instrument.deviceIds = {"r2.sampler"};
    project.tracks = {master, instrument};

    std::vector<Stereo> pcm(48'000);
    for (std::size_t index = 0; index < pcm.size(); ++index) {
        const float sample = static_cast<float>(0.5 * std::sin(
            6.283185307179586 * 440.0 * static_cast<double>(index) / 48'000.0));
        pcm[index] = {sample, sample};
    }
    project.assets.push_back({"r2.sampler.asset", "r2.sampler.hash", "audio/wav",
                              "memory:r2.sampler", 48'000, 2, pcm.size(), {}});
    const AudioAssetView asset{"r2.sampler.asset", pcm.data(), pcm.size(), 48'000};
    Device sampler;
    sampler.id = "r2.sampler";
    sampler.kind = "sampler";
    sampler.assetIds = {"r2.sampler.asset"};
    SamplePad pad;
    pad.id = "r2.sampler.pad";
    pad.key = 60;
    pad.assetId = "r2.sampler.asset";
    pad.endFrame = pcm.size();
    pad.rootKey = 60;
    pad.loopEndFrame = pcm.size();
    pad.loop = true;
    sampler.pads.push_back(pad);
    project.devices.push_back(std::move(sampler));

    Pattern pattern;
    pattern.id = "r2.sampler.pattern";
    pattern.loopDuration = MusicalTime{4, 1};
    project.patterns.push_back(pattern);
    Clip clip;
    clip.id = "r2.sampler.clip";
    clip.trackId = instrument.id;
    clip.length = MusicalTime{4, 1};
    clip.patternId = pattern.id;
    project.clips.push_back(clip);

    EngineConfig config;
    config.maxFrames = 4096;
    EngineCompileOptions options;
    options.assets = std::span<const AudioAssetView>(&asset, 1);
    std::string error;
    auto engine = Engine::compile(project, config, options, &error);
    REQUIRE(engine);
    const TrackHandle track = engine->find_track(instrument.id);
    REQUIRE(track);

    std::array<float, 4096> left{}, right{};
    const std::array<PerformanceEvent, 3> mutedBendStart{{
        {0, track, 0, 0, PerformanceEventKind::controlChange, 4, 0,
         0.0F, 0.0F, 7, 0},
        {0, track, 0, 1, PerformanceEventKind::pitchBend, 4, 0,
         0.0F, 0.0F, 0, 16383},
        {0, track, 101, 2, PerformanceEventKind::noteOn, 4, 60,
         1.0F, 0.0F, 0, 0},
    }};
    REQUIRE(engine->render(left.data(), right.data(), 4096, mutedBendStart));
    CHECK(rms(left, right) < 1.0e-12);

    const PerformanceEvent resetControllers{
        0, track, 0, 3, PerformanceEventKind::controlChange, 4, 0,
        0.0F, 0.0F, 121, 0};
    REQUIRE(engine->render(left.data(), right.data(), 4096,
                           std::span<const PerformanceEvent>(&resetControllers, 1)));
    CHECK(rms(left, right) > 1.0e-3);
    const double centerHz = estimateFrequency(left, 48'000.0);
    CHECK(centerHz > 430.0);
    CHECK(centerHz < 450.0);

    const PerformanceEvent positiveBend{
        0, track, 0, 4, PerformanceEventKind::pitchBend, 4, 0,
        0.0F, 0.0F, 0, 16383};
    REQUIRE(engine->render(left.data(), right.data(), 4096,
                           std::span<const PerformanceEvent>(&positiveBend, 1)));
    const double bentHz = estimateFrequency(left, 48'000.0);
    CHECK(bentHz > 480.0);
    CHECK(bentHz < 510.0);
}

TEST_CASE("pathological short control loops fail before unbounded schedule allocation") {
    Project project = makeProject({},
        {makeControl("r2.dense.cc", MusicalTime{0, 1}, MidiControlKind::controlChange,
                     0, 1, 127)});
    project.patterns.front().loopDuration = MusicalTime{1, 1000};
    project.clips.front().length = MusicalTime{1000, 1};
    project.clips.front().loop = true;
    std::string error;
    auto engine = compileProject(project, error);
    CHECK_FALSE(engine);
    CHECK(error.find("MIDI control expansion") != std::string::npos);
}
