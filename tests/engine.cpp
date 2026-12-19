#include <divisi/engine.hpp>
#include <divisi/modular_codec.hpp>
#include <divisi/synth.hpp>

#include <doctest/doctest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <atomic>
#include <thread>

namespace {
using namespace divisi;

[[nodiscard]] Device makeSynth(std::string id, std::uint64_t seed = 12345) {
    Device device;
    device.id = std::move(id);
    device.kind = "synth";
    device.seed = seed;
    device.parameters = {{"level", 1.0}, {"unison", 1.0}, {"detune_cents", 0.0},
                         {"stereo_width", 0.0}, {"attack_ms", 0.0}, {"decay_ms", 0.0},
                         {"sustain", 1.0}, {"release_ms", 0.0}, {"sub_level", 0.0},
                         {"oscillator2_level", 0.0}, {"waveform", 4.0}};
    return device;
}

[[nodiscard]] Note makeNote(std::string id, MusicalTime start, MusicalTime length,
                            std::uint8_t pitch = 60) {
    Note result;
    result.id = std::move(id);
    result.start = start;
    result.length = length;
    result.pitch = pitch;
    result.velocity = 1.0;
    return result;
}

[[nodiscard]] Project makeSynthProject(double bpm, std::vector<Note> notes,
                                       bool addReverb = false) {
    Project project;
    project.id = "engine.test.project";
    project.name = "Engine focused test";
    project.sampleRate = 48'000;
    project.tempoMap = {{MusicalTime{0, 1}, bpm, {}}};
    Track master;
    master.id = "test.master";
    master.name = "Master";
    master.kind = TrackKind::master;
    master.order = 100;
    Track voice;
    voice.id = "test.voice";
    voice.name = "Voice";
    voice.kind = TrackKind::instrument;
    voice.order = 0;
    voice.outputId = master.id;
    voice.deviceIds = {"test.synth"};
    if (addReverb) voice.deviceIds.push_back("test.reverb");
    project.tracks = {master, voice};
    project.devices.push_back(makeSynth("test.synth"));
    if (addReverb) {
        Device reverb;
        reverb.id = "test.reverb";
        reverb.kind = "reverb";
        reverb.parameters = {{"room_size", 0.65}, {"damping", 0.25}, {"wet", 0.4}};
        project.devices.push_back(std::move(reverb));
    }
    Pattern pattern;
    pattern.id = "test.pattern";
    pattern.name = "test notes";
    pattern.loopDuration = MusicalTime{32, 1};
    pattern.notes = std::move(notes);
    project.patterns.push_back(std::move(pattern));
    Clip clip;
    clip.id = "test.clip";
    clip.trackId = voice.id;
    clip.start = MusicalTime{0, 1};
    clip.length = MusicalTime{32, 1};
    clip.patternId = "test.pattern";
    project.clips.push_back(std::move(clip));
    return project;
}

[[nodiscard]] Project makeModularProject() {
    Project project = makeSynthProject(120.0, {});
    project.tracks[1].deviceIds = {"test.modular"};
    project.devices.clear();
    Device device;
    device.id = "test.modular";
    device.kind = "modular";
    device.seed = 0x1234;
    device.parameters = {{"level", 1.0}};
    device.extensions.rawValues["modular_patch"] =
        modularPatchToJson(modular::PatchGraph::default_patch()).dump();
    project.devices.push_back(std::move(device));
    return project;
}

[[nodiscard]] Project makeLoopTailControlProject(bool withPdc) {
    Note note = makeNote("test.loop.tail", MusicalTime{5, 4}, MusicalTime{3, 4}, 69);
    Project project = makeSynthProject(120.0, {note});
    project.devices.front().parameters["release_ms"] = 200.0;
    project.patterns.front().midiControls.push_back(
        {"test.cc7.initial", MusicalTime{0, 1}, MidiControlKind::controlChange, 0, 7, 0});
    project.patterns.front().midiControls.push_back(
        {"test.cc7.loud", MusicalTime{3, 2}, MidiControlKind::controlChange, 0, 7, 127});
    if (withPdc) {
        project.tracks.front().deviceIds = {"test.limiter"};
        Device limiter;
        limiter.id = "test.limiter";
        limiter.kind = "limiter";
        limiter.parameters = {{"lookahead_frames", 16.0}};
        project.devices.push_back(std::move(limiter));
    }
    return project;
}

[[nodiscard]] Project makeSmallFxTransferProject(double cutoff = 1'200.0) {
    Project project = makeSynthProject(120.0, {});
    project.tracks[1].deviceIds = {"test.synth", "test.envelope", "test.filter"};
    Device envelope;
    envelope.id = "test.envelope";
    envelope.kind = "envelope";
    envelope.parameters = {{"attack_ms", 2.0}, {"release_ms", 150.0}};
    Device filter;
    filter.id = "test.filter";
    filter.kind = "filter";
    filter.parameters = {{"cutoff", cutoff}, {"resonance", 0.9}, {"depth_octaves", 0.0}};
    project.devices.push_back(std::move(envelope));
    project.devices.push_back(std::move(filter));
    return project;
}

[[nodiscard]] Project makeLegacySparseSynthProject() {
    Project project;
    project.id = "diag.legacy.p1";
    project.name = "Controlled sparse P1 synth parity fixture";
    project.sampleRate = 48'000;
    project.tempoMap = {{MusicalTime{0, 1}, 120.0, {}}};
    Track master;
    master.id = "diag.master";
    master.kind = TrackKind::master;
    master.order = 100;
    Track voice;
    voice.id = "diag.voice";
    voice.kind = TrackKind::instrument;
    voice.order = 0;
    voice.outputId = master.id;
    voice.deviceIds = {"diag.synth"};
    project.tracks = {master, voice};
    Device synth;
    synth.id = "diag.synth";
    synth.kind = "synth";
    synth.seed = 0xD1A1515EEDULL;
    synth.parameters = {{"level", 0.5}, {"unison", 3.0}, {"detune_cents", 5.0},
                        {"stereo_width", 0.15}, {"attack_ms", 0.0}, {"decay_ms", 0.0},
                        {"sustain", 1.0}, {"release_ms", 0.0}, {"sub_level", 0.0},
                        {"oscillator2_level", 0.5}, {"waveform", 2.0},
                        {"oscillator2_waveform", 3.0}};
    project.devices.push_back(synth);
    Pattern pattern;
    pattern.id = "diag.pattern";
    pattern.loopDuration = MusicalTime{16, 1};
    constexpr std::array<std::uint8_t, 8> pitches{48, 55, 60, 64, 67, 72, 55, 48};
    for (std::size_t index = 0; index < pitches.size(); ++index) {
        Note note = makeNote("diag.note." + std::to_string(index), MusicalTime{static_cast<std::int64_t>(index * 2), 1},
                             MusicalTime{3, 2}, pitches[index]);
        note.velocity = 0.9;
        pattern.notes.push_back(std::move(note));
    }
    project.patterns.push_back(pattern);
    Clip clip;
    clip.id = "diag.clip";
    clip.trackId = voice.id;
    clip.start = MusicalTime{0, 1};
    clip.length = MusicalTime{16, 1};
    clip.patternId = pattern.id;
    project.clips.push_back(clip);
    return project;
}

[[nodiscard]] std::uint64_t frameAtQuarter(double beat, double bpm, double rate = 48'000.0) {
    return static_cast<std::uint64_t>(std::floor(beat * 60.0 * rate / bpm + 0.5));
}

[[nodiscard]] std::vector<Stereo> render(Engine& engine, std::uint64_t frames,
                                        std::uint32_t blockFrames) {
    std::vector<Stereo> result(static_cast<std::size_t>(frames));
    std::vector<float> left(blockFrames), right(blockFrames);
    std::uint64_t written = 0;
    while (written < frames) {
        const auto amount = static_cast<std::uint32_t>(std::min<std::uint64_t>(blockFrames, frames - written));
        REQUIRE(engine.render(left.data(), right.data(), amount));
        for (std::uint32_t index = 0; index < amount; ++index)
            result[static_cast<std::size_t>(written + index)] = {left[index], right[index]};
        written += amount;
    }
    return result;
}

[[nodiscard]] double residualRms(std::span<const Stereo> a, std::span<const Stereo> b) {
    REQUIRE(a.size() == b.size());
    if (a.empty()) return 0.0;
    long double sum = 0.0L;
    for (std::size_t index = 0; index < a.size(); ++index) {
        const long double dl = static_cast<long double>(a[index].l) - b[index].l;
        const long double dr = static_cast<long double>(a[index].r) - b[index].r;
        sum += dl * dl + dr * dr;
    }
    return std::sqrt(static_cast<double>(sum / (2.0L * static_cast<long double>(a.size()))));
}

struct SidechainFixture {
    Project project;
    std::vector<Stereo> kickSamples;
    AudioAssetView assetView;
};

[[nodiscard]] SidechainFixture makeSidechainProject(bool modulation) {
    SidechainFixture fixture;
    constexpr std::uint32_t rate = 48'000;
    fixture.kickSamples.assign(rate, Stereo{0.8F, 0.8F});
    fixture.assetView = {"test.kick.asset", fixture.kickSamples.data(), fixture.kickSamples.size(), rate};
    Project& project = fixture.project;
    project.id = "engine.test.sidechain";
    project.name = "sidechain target regression";
    project.tempoMap = {{MusicalTime{0, 1}, 120.0, {}}};
    project.assets.push_back({"test.kick.asset", "test-hash", "audio/wav", "memory:test",
                              rate, 2, fixture.kickSamples.size(), {}});
    Track master;
    master.id = "test.master";
    master.kind = TrackKind::master;
    master.order = 100;
    Track kick;
    kick.id = "test.kick";
    kick.kind = TrackKind::audio;
    kick.order = 0;
    kick.outputId = master.id;
    Track chord;
    chord.id = "test.chord";
    chord.kind = TrackKind::bus;
    chord.order = 1;
    chord.outputId = master.id;
    chord.deviceIds = {"test.envelope", "test.filter", "test.gain"};
    Track sub;
    sub.id = "test.sub";
    sub.kind = TrackKind::instrument;
    sub.order = 2;
    sub.outputId = master.id;
    sub.deviceIds = {"test.sub.synth"};
    Track saw;
    saw.id = "test.saw";
    saw.kind = TrackKind::instrument;
    saw.order = 3;
    saw.outputId = chord.id;
    saw.deviceIds = {"test.saw.synth"};
    project.tracks = {master, kick, chord, sub, saw};

    Device envelope;
    envelope.id = "test.envelope";
    envelope.kind = "envelope";
    envelope.sidechainTrackId = kick.id;
    envelope.sidechainPreFader = true;
    envelope.parameters = {{"attack_ms", 2.0}, {"release_ms", 150.0}};
    Device filter;
    filter.id = "test.filter";
    filter.kind = "filter";
    filter.parameters = {{"cutoff", 12'000.0}, {"depth_octaves", 0.0}};
    Device gain;
    gain.id = "test.gain";
    gain.kind = "gain";
    gain.parameters = {{"gain_db", 0.0}};
    project.devices = {makeSynth("test.sub.synth", 4545), makeSynth("test.saw.synth", 8787),
                       envelope, filter, gain};

    Pattern subPattern;
    subPattern.id = "test.sub.pattern";
    subPattern.loopDuration = MusicalTime{8, 1};
    subPattern.notes = {makeNote("test.sub.note", MusicalTime{0, 1}, MusicalTime{8, 1}, 36)};
    project.patterns.push_back(std::move(subPattern));
    Pattern sawPattern;
    sawPattern.id = "test.saw.pattern";
    sawPattern.loopDuration = MusicalTime{8, 1};
    sawPattern.notes = {makeNote("test.saw.note", MusicalTime{0, 1}, MusicalTime{8, 1}, 60)};
    project.patterns.push_back(std::move(sawPattern));
    Clip kickClip;
    kickClip.id = "test.kick.clip";
    kickClip.trackId = kick.id;
    kickClip.length = MusicalTime{8, 1};
    kickClip.assetId = "test.kick.asset";
    kickClip.sourceEndFrame = rate;
    kickClip.loop = true;
    project.clips.push_back(std::move(kickClip));
    Clip subClip;
    subClip.id = "test.sub.clip";
    subClip.trackId = sub.id;
    subClip.length = MusicalTime{8, 1};
    subClip.patternId = "test.sub.pattern";
    project.clips.push_back(std::move(subClip));
    Clip sawClip;
    sawClip.id = "test.saw.clip";
    sawClip.trackId = saw.id;
    sawClip.length = MusicalTime{8, 1};
    sawClip.patternId = "test.saw.pattern";
    project.clips.push_back(std::move(sawClip));

    Automation gainAutomation;
    gainAutomation.id = "test.gain.automation";
    gainAutomation.target = {gain.id, "gain_db"};
    gainAutomation.interpolation = "linear";
    gainAutomation.points = {{MusicalTime{0, 1}, 0.0, {}}, {MusicalTime{4, 1}, -6.0, {}}};
    project.automation.push_back(std::move(gainAutomation));
    if (modulation) {
        project.modulations.push_back({"test.filter.modulation", envelope.id,
            {filter.id, "cutoff"}, -3.0, false, "octaves", {}});
    }
    return fixture;
}

[[nodiscard]] std::vector<Stereo> renderSubAndMaster(Engine& engine, std::uint64_t frames,
                                                      std::uint32_t blockFrames) {
    const TapHandle subTap = engine.find_tap("test.sub");
    REQUIRE(subTap);
    std::vector<Stereo> sub(static_cast<std::size_t>(frames));
    std::vector<float> left(blockFrames), right(blockFrames);
    std::uint64_t written = 0;
    while (written < frames) {
        const auto amount = static_cast<std::uint32_t>(std::min<std::uint64_t>(blockFrames, frames - written));
        REQUIRE(engine.render(left.data(), right.data(), amount));
        const auto tap = engine.tap_buffer(subTap);
        REQUIRE(tap.size() == amount);
        for (std::uint32_t index = 0; index < amount; ++index) {
            sub[static_cast<std::size_t>(written + index)] = tap[index];
            CHECK(left[index] == tap[index].l);
            CHECK(right[index] == tap[index].r);
        }
        written += amount;
    }
    return sub;
}
[[nodiscard]] std::vector<Stereo> renderTapAndMaster(Engine& engine, std::string_view tapId,
                                                      std::uint64_t frames, std::uint32_t blockFrames) {
    const TapHandle handle = engine.find_tap(tapId);
    REQUIRE(handle);
    std::vector<Stereo> result(static_cast<std::size_t>(frames));
    std::vector<float> left(blockFrames), right(blockFrames);
    std::uint64_t written = 0;
    while (written < frames) {
        const auto amount = static_cast<std::uint32_t>(std::min<std::uint64_t>(blockFrames, frames - written));
        REQUIRE(engine.render(left.data(), right.data(), amount));
        const auto tap = engine.tap_buffer(handle);
        REQUIRE(tap.size() == amount);
        for (std::uint32_t index = 0; index < amount; ++index) {
            CHECK(left[index] == tap[index].l);
            CHECK(right[index] == tap[index].r);
            result[static_cast<std::size_t>(written + index)] = tap[index];
        }
        written += amount;
    }
    return result;
}
} // namespace

TEST_CASE("A03: rational note times are sample-exact at 127 BPM across sub-block sizes") {
    constexpr double bpm = 127.0;
    const std::uint64_t expected = frameAtQuarter(1.0 / 3.0, bpm);
    const Project project = makeSynthProject(bpm,
        {makeNote("test.onset", MusicalTime{1, 3}, MusicalTime{1, 4})});
    std::vector<Stereo> reference;
    for (const std::uint32_t blockFrames : {64U, 128U, 256U}) {
        EngineConfig config;
        config.maxFrames = blockFrames;
        std::string error;
        auto engine = Engine::compile(project, config, {}, &error);
        REQUIRE_MESSAGE(engine != nullptr, error);
        const auto samples = render(*engine, expected + 64, blockFrames);
        const auto first = std::find_if(samples.begin(), samples.end(), [](const Stereo& sample) {
            return std::abs(sample.l) > 1.0e-8F || std::abs(sample.r) > 1.0e-8F;
        });
        REQUIRE(first != samples.end());
        CHECK(static_cast<std::uint64_t>(first - samples.begin()) == expected);
        if (reference.empty()) reference = samples;
        else CHECK(residualRms(reference, samples) == 0.0);
    }
    Project ordered = makeSynthProject(bpm, {
        makeNote("test.note.b", MusicalTime{0, 1}, MusicalTime{2, 1}, 67),
        makeNote("test.note.a", MusicalTime{0, 1}, MusicalTime{2, 1}, 53)});
    Project reversed = ordered;
    std::reverse(reversed.patterns.front().notes.begin(), reversed.patterns.front().notes.end());
    EngineConfig config;
    config.maxFrames = 256;
    auto a = Engine::compile(ordered, config);
    auto b = Engine::compile(reversed, config);
    REQUIRE(a);
    REQUIRE(b);
    CHECK(residualRms(render(*a, 4096, 128), render(*b, 4096, 128)) == 0.0);
}

TEST_CASE("A03: odd 100-cycle loop restores crossing voice and tail across callback wraps") {
    constexpr double bpm = 127.0;
    constexpr std::uint64_t loopLength = 5003;
    const Project project = makeSynthProject(bpm,
        {makeNote("test.crossing", MusicalTime{0, 1}, MusicalTime{16, 1})}, true);
    EngineConfig config;
    config.maxFrames = 256;
    auto engine = Engine::compile(project, config);
    REQUIRE(engine);
    const std::uint64_t loopStart = frameAtQuarter(4.0, bpm);
    REQUIRE(engine->seek(loopStart)); // late seek is intentional: checkpoint must still be exact
    REQUIRE(engine->frame_position() == loopStart);
    REQUIRE(engine->set_loop({loopStart, loopStart + loopLength, LoopMode::restartFromPreRoll}));

    std::vector<Stereo> firstCycle(static_cast<std::size_t>(loopLength));
    std::vector<float> left(256), right(256);
    const std::array<std::uint32_t, 3> blocks{64, 128, 256};
    std::uint64_t offset = 0;
    std::size_t blockIndex = 0;
    while (offset < loopLength) {
        const auto block = blocks[blockIndex++ % blocks.size()];
        const auto count = static_cast<std::uint32_t>(std::min<std::uint64_t>(block, loopLength - offset));
        REQUIRE(engine->render(left.data(), right.data(), count));
        for (std::uint32_t i = 0; i < count; ++i)
            firstCycle[static_cast<std::size_t>(offset + i)] = {left[i], right[i]};
        offset += count;
    }
    CHECK(engine->frame_position() == loopStart);
    CHECK(engine->monotonic_frame_position() == loopLength);

    // Do not truncate blocks at loop boundaries: every callback may straddle a wrap.
    const std::uint64_t remaining = 99U * loopLength;
    std::uint64_t written = 0;
    blockIndex = 0;
    while (written < remaining) {
        const auto block = blocks[blockIndex++ % blocks.size()];
        const auto count = static_cast<std::uint32_t>(std::min<std::uint64_t>(block, remaining - written));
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
    engine->stop(false);
    std::array<float, 64> stoppedLeft{}, stoppedRight{};
    REQUIRE(engine->render(stoppedLeft.data(), stoppedRight.data(), stoppedLeft.size()));
    CHECK(std::all_of(stoppedLeft.begin(), stoppedLeft.end(), [](float value) { return value == 0.0F; }));
    CHECK(std::all_of(stoppedRight.begin(), stoppedRight.end(), [](float value) { return value == 0.0F; }));
}
TEST_CASE("clip note intervals are half-open, loop offsets repeat crossing source notes, and tokens are unique") {
    Project truncated = makeSynthProject(120.0,
        {makeNote("test.clip.long", MusicalTime{0, 1}, MusicalTime{2, 1})});
    truncated.clips.front().length = MusicalTime{1, 1};
    EngineConfig config;
    config.maxFrames = 256;
    auto clippedEngine = Engine::compile(truncated, config);
    REQUIRE(clippedEngine);
    const auto clippedAudio = render(*clippedEngine, 48'000, 256);
    CHECK(std::any_of(clippedAudio.begin(), clippedAudio.begin() + 24'000, [](Stereo sample) {
        return std::abs(sample.l) > 1.0e-8F || std::abs(sample.r) > 1.0e-8F;
    }));
    CHECK(std::all_of(clippedAudio.begin() + 24'000, clippedAudio.end(), [](Stereo sample) {
        return sample.l == 0.0F && sample.r == 0.0F;
    }));

    Project offset = makeSynthProject(120.0,
        {makeNote("test.offset.note", MusicalTime{0, 1}, MusicalTime{1, 4})});
    offset.patterns.front().loopDuration = MusicalTime{4, 1};
    offset.clips.front().length = MusicalTime{8, 1};
    offset.clips.front().sourceOffset = MusicalTime{1, 1};
    offset.clips.front().loop = true;
    auto offsetEngine = Engine::compile(offset, config);
    REQUIRE(offsetEngine);
    const auto offsetAudio = render(*offsetEngine, 192'000, 256);
    const auto firstOnset = std::find_if(offsetAudio.begin(), offsetAudio.end(), [](Stereo sample) {
        return std::abs(sample.l) > 1.0e-8F || std::abs(sample.r) > 1.0e-8F;
    });
    REQUIRE(firstOnset != offsetAudio.end());
    CHECK(static_cast<std::uint64_t>(firstOnset - offsetAudio.begin()) == frameAtQuarter(3.0, 120.0));
    const std::uint64_t firstOff = frameAtQuarter(3.25, 120.0);
    const auto secondOnset = std::find_if(offsetAudio.begin() + firstOff, offsetAudio.end(), [](Stereo sample) {
        return std::abs(sample.l) > 1.0e-8F || std::abs(sample.r) > 1.0e-8F;
    });
    REQUIRE(secondOnset != offsetAudio.end());
    CHECK(static_cast<std::uint64_t>(secondOnset - offsetAudio.begin()) == frameAtQuarter(7.0, 120.0));

    // Old delimiter-free token hashing aliases ("a","bc") with ("ab","c").
    Project aliased = makeSynthProject(120.0,
        {makeNote("unused.note", MusicalTime{0, 1}, MusicalTime{1, 1})});
    aliased.patterns.clear();
    aliased.clips.clear();
    Pattern shortPattern;
    shortPattern.id = "pattern.short";
    shortPattern.loopDuration = MusicalTime{8, 1};
    shortPattern.notes = {makeNote("bc", MusicalTime{0, 1}, MusicalTime{1, 1}, 55)};
    Pattern longPattern;
    longPattern.id = "pattern.long";
    longPattern.loopDuration = MusicalTime{8, 1};
    longPattern.notes = {makeNote("c", MusicalTime{0, 1}, MusicalTime{4, 1}, 67)};
    aliased.patterns = {shortPattern, longPattern};
    Clip shortClip;
    shortClip.id = "a";
    shortClip.trackId = "test.voice";
    shortClip.length = MusicalTime{8, 1};
    shortClip.patternId = shortPattern.id;
    Clip longClip;
    longClip.id = "ab";
    longClip.trackId = "test.voice";
    longClip.length = MusicalTime{8, 1};
    longClip.patternId = longPattern.id;
    aliased.clips = {shortClip, longClip};
    Project longOnly = aliased;
    longOnly.clips.erase(longOnly.clips.begin());
    longOnly.patterns.erase(longOnly.patterns.begin());
    auto bothEngine = Engine::compile(aliased, config);
    auto longEngine = Engine::compile(longOnly, config);
    REQUIRE(bothEngine);
    REQUIRE(longEngine);
    const auto both = render(*bothEngine, 48'000, 256);
    const auto only = render(*longEngine, 48'000, 256);
    CHECK(residualRms(std::span<const Stereo>(both.data() + 24'000, 24'000),
                      std::span<const Stereo>(only.data() + 24'000, 24'000)) == 0.0);
}

TEST_CASE("A05: envelope octave modulation is accurate and leaves Sub/gain automation isolated") {
    SidechainFixture dryFixture = makeSidechainProject(false);
    SidechainFixture directFixture = makeSidechainProject(true);
    const std::array<std::string_view, 1> soloIds{"test.sub"};
    EngineCompileOptions options;
    options.soloTrackIds = soloIds;
    options.assets = std::span<const AudioAssetView>(&dryFixture.assetView, 1);
    EngineConfig config;
    config.maxFrames = 256;
    std::string error;
    auto dry = Engine::compile(dryFixture.project, config, options, &error);
    REQUIRE_MESSAGE(dry != nullptr, error);
    options.assets = std::span<const AudioAssetView>(&directFixture.assetView, 1);
    auto direct = Engine::compile(directFixture.project, config, options, &error);
    REQUIRE_MESSAGE(direct != nullptr, error);
    constexpr std::uint64_t renderedFrames = 48'000;
    const auto drySub = renderSubAndMaster(*dry, renderedFrames, 256);
    const auto directSub = renderSubAndMaster(*direct, renderedFrames, 256);
    CHECK(residualRms(drySub, directSub) == 0.0);

    const ParameterHandle cutoff = direct->find_parameter("test.filter", "cutoff");
    const ParameterHandle gain = direct->find_parameter("test.gain", "gain_db");
    REQUIRE(cutoff);
    REQUIRE(gain);
    const double envelope = direct->modulation_source_value("test.envelope");
    CHECK(envelope == doctest::Approx(0.8).epsilon(0.0001));
    CHECK(std::abs(direct->parameter_target(cutoff) - 12'000.0 * std::exp2(-3.0 * envelope)) < 1.0);
    CHECK(direct->parameter_base_value(gain) == doctest::Approx(-3.0).epsilon(0.0001));
    CHECK(dry->parameter_base_value(dry->find_parameter("test.gain", "gain_db")) ==
          doctest::Approx(direct->parameter_base_value(gain)).epsilon(1.0e-7));
    // Exercise the actual Saw -> envelope-transparent -> filter audio path, not only its scalar target.
    const std::array<std::string_view, 1> sawSolo{"test.saw"};
    EngineCompileOptions sawOptions;
    sawOptions.soloTrackIds = sawSolo;
    sawOptions.assets = std::span<const AudioAssetView>(&dryFixture.assetView, 1);
    auto dryChordEngine = Engine::compile(dryFixture.project, config, sawOptions, &error);
    REQUIRE_MESSAGE(dryChordEngine != nullptr, error);
    sawOptions.assets = std::span<const AudioAssetView>(&directFixture.assetView, 1);
    auto filteredChordEngine = Engine::compile(directFixture.project, config, sawOptions, &error);
    REQUIRE_MESSAGE(filteredChordEngine != nullptr, error);
    const auto dryChord = renderTapAndMaster(*dryChordEngine, "test.chord", renderedFrames, 256);
    const auto filteredChord = renderTapAndMaster(*filteredChordEngine, "test.chord", renderedFrames, 256);
    CHECK(residualRms(dryChord, filteredChord) > 1.0e-3);
    long double mean = 0.0L;
    long double energy = 0.0L;
    for (const Stereo sample : filteredChord) {
        mean += sample.l;
        energy += static_cast<long double>(sample.l) * sample.l;
        CHECK(sample.l == sample.r);
    }
    mean /= static_cast<long double>(filteredChord.size());
    const long double variance = energy / static_cast<long double>(filteredChord.size()) - mean * mean;
    CHECK(std::abs(static_cast<double>(mean)) < 0.2);
    CHECK(variance > 1.0e-4L);
    const auto chordCutoff = filteredChordEngine->find_parameter("test.filter", "cutoff");
    REQUIRE(chordCutoff);
    const double chordEnvelope = filteredChordEngine->modulation_source_value("test.envelope");
    CHECK(std::abs(filteredChordEngine->parameter_target(chordCutoff) -
                   12'000.0 * std::exp2(-3.0 * chordEnvelope)) < 1.0);

    // Detector-only Send is equivalent to the per-device sidechain and never feeds the solo master.
    SidechainFixture sendFixture = makeSidechainProject(true);
    findDevice(sendFixture.project, "test.envelope")->sidechainTrackId.clear();
    Track* kick = findTrack(sendFixture.project, "test.kick");
    REQUIRE(kick != nullptr);
    Send detectorSend;
    detectorSend.id = "test.kick.detector.send";
    detectorSend.targetTrackId = "test.chord";
    detectorSend.gain = 1.0;
    detectorSend.preFader = true;
    detectorSend.sidechain = true;
    kick->sends.push_back(std::move(detectorSend));
    options.assets = std::span<const AudioAssetView>(&sendFixture.assetView, 1);
    auto sendEngine = Engine::compile(sendFixture.project, config, options, &error);
    REQUIRE_MESSAGE(sendEngine != nullptr, error);
    const auto sendSub = renderSubAndMaster(*sendEngine, renderedFrames, 256);
    CHECK(residualRms(drySub, sendSub) == 0.0);
    const ParameterHandle sendCutoff = sendEngine->find_parameter("test.filter", "cutoff");
    REQUIRE(sendCutoff);
    const double sendEnvelope = sendEngine->modulation_source_value("test.envelope");
    CHECK(sendEnvelope == doctest::Approx(0.8).epsilon(0.0001));
    CHECK(std::abs(sendEngine->parameter_target(sendCutoff) - 12'000.0 * std::exp2(-3.0 * sendEnvelope)) < 1.0);
}

TEST_CASE("direct routing omits muted post-fader output while retaining pre-fader sends") {
    Project project;
    project.id = "engine.test.muted-routing";
    project.name = "muted routing regression";
    project.sampleRate = 48'000;
    project.tempoMap = {{MusicalTime{0, 1}, 120.0, {}}};

    Track master;
    master.id = "muted.master";
    master.kind = TrackKind::master;
    master.order = 100;
    Track bus;
    bus.id = "muted.bus";
    bus.kind = TrackKind::bus;
    bus.order = 20;
    bus.outputId = master.id;
    Track preSource;
    preSource.id = "muted.pre-source";
    preSource.kind = TrackKind::audio;
    preSource.order = 0;
    preSource.outputId = master.id;
    preSource.muted = true;
    preSource.faderDb = -6.0;
    Send preSend;
    preSend.id = "muted.pre-send";
    preSend.targetTrackId = bus.id;
    preSend.gain = 0.5;
    preSend.preFader = true;
    preSource.sends.push_back(preSend);
    Track postSource;
    postSource.id = "muted.post-source";
    postSource.kind = TrackKind::audio;
    postSource.order = 1;
    postSource.outputId = master.id;
    postSource.muted = true;
    project.tracks = {master, bus, preSource, postSource};

    std::vector<Stereo> prePcm(512, Stereo{0.2F, -0.2F});
    std::vector<Stereo> postPcm(512, Stereo{0.8F, 0.8F});
    project.assets = {
        {"muted.pre.asset", "muted-pre-hash", "audio/wav", "memory:muted-pre",
         48'000, 2, prePcm.size(), {}},
        {"muted.post.asset", "muted-post-hash", "audio/wav", "memory:muted-post",
         48'000, 2, postPcm.size(), {}},
    };
    const std::array<AudioAssetView, 2> assets{{
        {"muted.pre.asset", prePcm.data(), prePcm.size(), 48'000},
        {"muted.post.asset", postPcm.data(), postPcm.size(), 48'000},
    }};
    const auto addClip = [&](std::string_view assetId, const std::string& trackId,
                             std::uint64_t endFrame) {
        Clip clip;
        clip.id = std::string(assetId) + ".clip";
        clip.trackId = trackId;
        clip.timebase = ClipTimebase::absolute;
        clip.assetId = assetId;
        clip.sourceEndFrame = endFrame;
        clip.absoluteDurationFrames = endFrame;
        project.clips.push_back(std::move(clip));
    };
    addClip("muted.pre.asset", preSource.id, prePcm.size());
    addClip("muted.post.asset", postSource.id, postPcm.size());

    EngineCompileOptions options;
    options.assets = assets;
    EngineConfig config;
    config.maxFrames = 128;
    std::string error;
    auto engine = Engine::compile(project, config, options, &error);
    REQUIRE_MESSAGE(engine != nullptr, error);
    CHECK(engine->latency_frames() == 0);
    const auto output = render(*engine, 256, config.maxFrames);
    for (const Stereo sample : output) {
        CHECK(sample.l == doctest::Approx(0.1F).epsilon(1.0e-6));
        CHECK(sample.r == doctest::Approx(-0.1F).epsilon(1.0e-6));
    }
}

TEST_CASE("solo bus retains exact send/lane inputs and detector continuity without dry or sibling bleed") {
    Project project = makeSynthProject(120.0, {});
    project.tracks.clear();
    project.devices.clear();
    project.patterns.clear();
    project.clips.clear();
    project.assets.clear();

    Track master;
    master.id = "solo.master";
    master.kind = TrackKind::master;
    master.order = 100;
    Track chordBus;
    chordBus.id = "solo.chord.bus";
    chordBus.kind = TrackKind::bus;
    chordBus.order = 20;
    chordBus.outputId = master.id;
    chordBus.deviceIds = {"solo.chord.reverb"};
    Track kickBus;
    kickBus.id = "solo.kick.bus";
    kickBus.kind = TrackKind::bus;
    kickBus.order = 30;
    kickBus.outputId = master.id;
    Send kickDouble;
    kickDouble.id = "solo.kick.bus.send";
    kickDouble.targetTrackId = master.id;
    kickDouble.gain = 1.0;
    kickBus.sends.push_back(kickDouble);
    Track snareBus;
    snareBus.id = "solo.snare.bus";
    snareBus.kind = TrackKind::bus;
    snareBus.order = 31;
    snareBus.outputId = master.id;
    Track rackTrack;
    rackTrack.id = "solo.rack";
    rackTrack.kind = TrackKind::instrument;
    rackTrack.order = 0;
    rackTrack.outputId = master.id;
    rackTrack.deviceIds = {"solo.rack.device"};
    Send alternateDry;
    alternateDry.id = "solo.rack.dry.send";
    alternateDry.targetTrackId = master.id;
    alternateDry.preFader = true;
    rackTrack.sends.push_back(alternateDry);
    Track lead;
    lead.id = "solo.lead";
    lead.kind = TrackKind::instrument;
    lead.order = 1;
    lead.outputId = chordBus.id;
    lead.deviceIds = {"solo.lead.synth", "solo.lead.envelope", "solo.lead.filter"};
    Send leadSend;
    leadSend.id = "solo.lead.send";
    leadSend.targetTrackId = chordBus.id;
    leadSend.gain = 0.25;
    leadSend.preFader = true;
    lead.sends.push_back(leadSend);
    project.tracks = {master, chordBus, kickBus, snareBus, rackTrack, lead};

    std::vector<Stereo> kickPcm(8'192, Stereo{0.8F, 0.8F});
    std::vector<Stereo> snarePcm(8'192, Stereo{0.3F, 0.3F});
    std::vector<Stereo> dryPcm(8'192, Stereo{0.2F, 0.2F});
    project.assets = {
        {"solo.kick.asset", "kick-hash", "audio/wav", "memory:kick", 48'000, 2, kickPcm.size(), {}},
        {"solo.snare.asset", "snare-hash", "audio/wav", "memory:snare", 48'000, 2, snarePcm.size(), {}},
        {"solo.dry.asset", "dry-hash", "audio/wav", "memory:dry", 48'000, 2, dryPcm.size(), {}},
    };
    const std::array<AudioAssetView, 3> assets{{
        {"solo.kick.asset", kickPcm.data(), kickPcm.size(), 48'000},
        {"solo.snare.asset", snarePcm.data(), snarePcm.size(), 48'000},
        {"solo.dry.asset", dryPcm.data(), dryPcm.size(), 48'000},
    }};

    Device rack;
    rack.id = "solo.rack.device";
    rack.kind = "drums";
    SamplePad kickPad;
    kickPad.id = "solo.pad.kick";
    kickPad.key = 36;
    kickPad.assetId = "solo.kick.asset";
    kickPad.rootKey = 36;
    kickPad.outputTrackId = kickBus.id;
    kickPad.endFrame = kickPcm.size();
    SamplePad snarePad;
    snarePad.id = "solo.pad.snare";
    snarePad.key = 38;
    snarePad.assetId = "solo.snare.asset";
    snarePad.rootKey = 38;
    snarePad.outputTrackId = snareBus.id;
    snarePad.endFrame = snarePcm.size();
    rack.pads = {kickPad, snarePad};
    rack.assetIds = {"solo.kick.asset", "solo.snare.asset"};
    Device synth = makeSynth("solo.lead.synth", 8181);
    synth.parameters["waveform"] = 2.0;
    Device envelope;
    envelope.id = "solo.lead.envelope";
    envelope.kind = "envelope";
    envelope.sidechainTrackId = kickBus.id;
    envelope.parameters = {{"attack_ms", 2.0}, {"release_ms", 150.0}};
    Device filter;
    filter.id = "solo.lead.filter";
    filter.kind = "filter";
    filter.parameters = {{"cutoff", 12'000.0}, {"depth_octaves", 0.0}};
    Device reverb;
    reverb.id = "solo.chord.reverb";
    reverb.kind = "reverb";
    reverb.parameters = {{"room_size", 0.3}, {"damping", 0.2}, {"wet", 0.25}};
    project.devices = {rack, synth, envelope, filter, reverb};
    project.modulations.push_back({"solo.lead.modulation", envelope.id,
        {filter.id, "cutoff"}, -3.0, false, "octaves", {}});

    Pattern chordPattern;
    chordPattern.id = "solo.chord.pattern";
    chordPattern.loopDuration = MusicalTime{8, 1};
    chordPattern.notes = {
        makeNote("solo.note.c", MusicalTime{0, 1}, MusicalTime{8, 1}, 60),
        makeNote("solo.note.e", MusicalTime{0, 1}, MusicalTime{8, 1}, 64),
        makeNote("solo.note.g", MusicalTime{0, 1}, MusicalTime{8, 1}, 67),
    };
    Pattern drumPattern;
    drumPattern.id = "solo.drum.pattern";
    drumPattern.loopDuration = MusicalTime{8, 1};
    drumPattern.notes = {
        makeNote("solo.note.kick", MusicalTime{0, 1}, MusicalTime{1, 1}, 36),
        makeNote("solo.note.snare", MusicalTime{0, 1}, MusicalTime{1, 1}, 38),
    };
    project.patterns = {chordPattern, drumPattern};
    Clip chordClip;
    chordClip.id = "solo.chord.clip";
    chordClip.trackId = lead.id;
    chordClip.length = MusicalTime{8, 1};
    chordClip.patternId = chordPattern.id;
    Clip drumsClip;
    drumsClip.id = "solo.drums.clip";
    drumsClip.trackId = rackTrack.id;
    drumsClip.length = MusicalTime{8, 1};
    drumsClip.patternId = drumPattern.id;
    Clip rackDryClip;
    rackDryClip.id = "solo.rack.dry.clip";
    rackDryClip.trackId = rackTrack.id;
    rackDryClip.length = MusicalTime{8, 1};
    rackDryClip.assetId = "solo.dry.asset";
    rackDryClip.sourceEndFrame = dryPcm.size();
    rackDryClip.loop = true;
    project.clips = {chordClip, drumsClip, rackDryClip};

    EngineConfig config;
    config.maxFrames = 128;
    constexpr std::uint64_t frames = 4'096;
    auto renderWithTap = [&](Engine& engine, std::string_view tapId) {
        const TapHandle tapHandle = engine.find_tap(tapId);
        REQUIRE(tapHandle);
        std::vector<Stereo> masterPcm(frames);
        std::vector<Stereo> tapPcm(frames);
        std::array<float, 128> left{}, right{};
        std::uint64_t written = 0;
        while (written < frames) {
            const auto amount = static_cast<std::uint32_t>(
                std::min<std::uint64_t>(left.size(), frames - written));
            REQUIRE(engine.render(left.data(), right.data(), amount));
            const auto block = engine.tap_buffer(tapHandle);
            REQUIRE(block.size() == amount);
            for (std::uint32_t index = 0; index < amount; ++index) {
                masterPcm[written + index] = {left[index], right[index]};
                tapPcm[written + index] = block[index];
            }
            written += amount;
        }
        return std::pair{std::move(masterPcm), std::move(tapPcm)};
    };

    EngineCompileOptions options;
    options.assets = assets;
    std::string error;
    auto normal = Engine::compile(project, config, options, &error);
    REQUIRE_MESSAGE(normal != nullptr, error);
    auto [normalMaster, chordTap] = renderWithTap(*normal, chordBus.id);
    CHECK(residualRms(normalMaster, chordTap) > 0.01);

    const std::array<std::string_view, 1> chordSolo{chordBus.id};
    options.soloTrackIds = chordSolo;
    auto soloChord = Engine::compile(project, config, options, &error);
    REQUIRE_MESSAGE(soloChord != nullptr, error);
    const auto [soloChordMaster, ignoredChordTap] =
        renderWithTap(*soloChord, chordBus.id);
    (void)ignoredChordTap;
    CHECK(residualRms(soloChordMaster, chordTap) == 0.0);

    Project modelSolo = project;
    findTrack(modelSolo, chordBus.id)->solo = true;
    options.soloTrackIds = std::span<const std::string_view>{};
    auto modelSoloChord = Engine::compile(modelSolo, config, options, &error);
    REQUIRE_MESSAGE(modelSoloChord != nullptr, error);
    const auto [modelSoloMaster, ignoredModelTap] =
        renderWithTap(*modelSoloChord, chordBus.id);
    (void)ignoredModelTap;
    CHECK(residualRms(modelSoloMaster, chordTap) == 0.0);

    const std::array<std::string_view, 1> kickSolo{kickBus.id};
    options.soloTrackIds = kickSolo;
    auto soloKick = Engine::compile(project, config, options, &error);
    REQUIRE_MESSAGE(soloKick != nullptr, error);
    const auto [soloKickMaster, ignoredKickTap] =
        renderWithTap(*soloKick, kickBus.id);
    (void)ignoredKickTap;
    EngineCompileOptions normalOptions;
    normalOptions.assets = assets;
    auto normalForKick = Engine::compile(project, config, normalOptions, &error);
    REQUIRE_MESSAGE(normalForKick != nullptr, error);
    const auto [unusedNormalMaster, kickTap] = renderWithTap(*normalForKick, kickBus.id);
    (void)unusedNormalMaster;
    std::vector<Stereo> doubledKick(kickTap.size());
    for (std::size_t index = 0; index < kickTap.size(); ++index)
        doubledKick[index] = {kickTap[index].l * 2.0F, kickTap[index].r * 2.0F};
    CHECK(residualRms(soloKickMaster, doubledKick) == 0.0);

    const std::array<std::string_view, 1> rackMuted{"solo.rack"};
    options.mutedTrackIds = rackMuted;
    auto mutedSoloKick = Engine::compile(project, config, options, &error);
    REQUIRE_MESSAGE(mutedSoloKick != nullptr, error);
    const auto mutedPcm = render(*mutedSoloKick, frames, config.maxFrames);
    CHECK(std::all_of(mutedPcm.begin(), mutedPcm.end(), [](Stereo sample) {
        return sample.l == 0.0F && sample.r == 0.0F;
    }));
}

TEST_CASE("Engine sampler maps one PCM pad across keys and releases nonlooping notes") {
    Project project;
    project.id = "engine.test.single-sampler";
    project.name = "single-sample chromatic regression";
    project.sampleRate = 48'000;
    project.tempoMap = {{MusicalTime{0, 1}, 120.0, {}}};
    Track master;
    master.id = "single.master";
    master.kind = TrackKind::master;
    master.order = 100;
    Track samplerTrack;
    samplerTrack.id = "single.sampler.track";
    samplerTrack.kind = TrackKind::instrument;
    samplerTrack.order = 0;
    samplerTrack.outputId = master.id;
    samplerTrack.deviceIds = {"single.sampler"};
    project.tracks = {master, samplerTrack};

    std::vector<Stereo> pcm(120'000, Stereo{0.5F, 0.5F});
    project.assets.push_back({"single.sample.asset", "single-hash", "audio/wav", "memory:single",
                              48'000, 2, pcm.size(), {}});
    const AudioAssetView asset{"single.sample.asset", pcm.data(), pcm.size(), 48'000};
    Device sampler;
    sampler.id = "single.sampler";
    sampler.kind = "sampler";
    sampler.assetIds = {"single.sample.asset"};
    SamplePad pad;
    pad.id = "single.pad";
    pad.key = 60;
    pad.assetId = "single.sample.asset";
    pad.endFrame = pcm.size();
    pad.rootKey = 60;
    pad.releaseMs = 5.0;
    sampler.pads.push_back(pad);
    project.devices.push_back(sampler);

    Pattern pattern;
    pattern.id = "single.pattern";
    pattern.loopDuration = MusicalTime{4, 1};
    pattern.notes = {
        makeNote("single.note.root", MusicalTime{0, 1}, MusicalTime{1, 1}, 60),
        makeNote("single.note.neighbor", MusicalTime{2, 1}, MusicalTime{1, 1}, 61),
    };
    project.patterns.push_back(pattern);
    Clip clip;
    clip.id = "single.clip";
    clip.trackId = samplerTrack.id;
    clip.length = MusicalTime{4, 1};
    clip.patternId = pattern.id;
    project.clips.push_back(clip);

    EngineCompileOptions options;
    options.assets = std::span<const AudioAssetView>(&asset, 1);
    EngineConfig config;
    config.maxFrames = 512;
    std::string error;
    auto engine = Engine::compile(project, config, options, &error);
    REQUIRE_MESSAGE(engine != nullptr, error);
    const auto output = render(*engine, 73'000, config.maxFrames);
    CHECK(output[0].l == doctest::Approx(0.5F));
    CHECK(output[24'000].l > 0.0F); // scheduled note-off begins the release tail
    CHECK(output[24'300].l == 0.0F);
    CHECK(output[48'000].l == doctest::Approx(0.5F)); // unmapped adjacent key uses the sole pad
    CHECK(output[72'000].l > 0.0F);
    CHECK(output[72'300].l == 0.0F);
}

TEST_CASE("fader pan cache preserves static output and updates during a preview ramp") {
    Project project;
    project.id = "engine.test.fader-pan-cache";
    project.name = "fader pan cache regression";
    project.sampleRate = 48'000;
    project.tempoMap = {{MusicalTime{0, 1}, 120.0, {}}};
    Track master;
    master.id = "fader.master";
    master.kind = TrackKind::master;
    master.order = 10;
    Track audio;
    audio.id = "fader.audio";
    audio.kind = TrackKind::audio;
    audio.order = 0;
    audio.outputId = master.id;
    audio.faderDb = -6.0;
    audio.pan = 0.25;
    project.tracks = {master, audio};

    std::vector<Stereo> pcm(512, Stereo{0.25F, -0.5F});
    project.assets.push_back({"fader.asset", "fader-hash", "audio/wav", "memory:fader",
                              48'000, 2, pcm.size(), {}});
    const AudioAssetView asset{"fader.asset", pcm.data(), pcm.size(), 48'000};
    Clip clip;
    clip.id = "fader.clip";
    clip.trackId = audio.id;
    clip.length = MusicalTime{4, 1};
    clip.assetId = "fader.asset";
    clip.sourceEndFrame = pcm.size();
    clip.loop = true;
    project.clips.push_back(clip);

    EngineCompileOptions options;
    options.assets = std::span<const AudioAssetView>(&asset, 1);
    EngineConfig config;
    config.maxFrames = 128;
    std::string error;
    auto engine = Engine::compile(project, config, options, &error);
    REQUIRE_MESSAGE(engine != nullptr, error);

    const auto initial = render(*engine, 64, config.maxFrames);
    const float gain = static_cast<float>(std::pow(10.0, -6.0 / 20.0));
    const float leftPan = static_cast<float>(std::sqrt(1.0 - 0.25));
    const float rightPan = static_cast<float>(std::sqrt(1.0 + 0.25));
    for (const Stereo sample : initial) {
        CHECK(sample.l == 0.25F * gain * leftPan);
        CHECK(sample.r == -0.5F * gain * rightPan);
    }

    const TrackHandle handle = engine->find_track(audio.id);
    REQUIRE(handle);
    REQUIRE(engine->enqueue_track_fader_preview(
        handle, engine->monotonic_frame_position(), -3.0));
    const auto ramp = render(*engine, 128, config.maxFrames);
    CHECK(std::abs(ramp.back().l) > std::abs(ramp.front().l));
    CHECK(std::abs(ramp.back().r) > std::abs(ramp.front().r));
}

TEST_CASE("sample-driven parameters smooth manual steps without smearing automation or modulation") {
    Project automated = makeSynthProject(120.0,
        {makeNote("smooth.automation.note", MusicalTime{0, 1}, MusicalTime{8, 1}, 60)});
    Device filter;
    filter.id = "smooth.automation.filter";
    filter.kind = "filter";
    filter.parameters = {{"cutoff", 12'000.0}};
    automated.devices.push_back(filter);
    automated.tracks[1].deviceIds.push_back(filter.id);
    Automation constant;
    constant.id = "smooth.constant.automation";
    constant.target = {filter.id, "cutoff"};
    constant.interpolation = "linear";
    constant.points = {{MusicalTime{0, 1}, 12'000.0, {}},
                       {MusicalTime{8, 1}, 12'000.0, {}}};
    automated.automation.push_back(constant);
    Project plain = automated;
    plain.automation.clear();

    EngineConfig config;
    config.maxFrames = 256;
    auto automationEngine = Engine::compile(automated, config);
    auto plainEngine = Engine::compile(plain, config);
    REQUIRE(automationEngine);
    REQUIRE(plainEngine);
    const ParameterHandle automatedCutoff =
        automationEngine->find_parameter(filter.id, "cutoff");
    const ParameterHandle plainCutoff = plainEngine->find_parameter(filter.id, "cutoff");
    REQUIRE(automatedCutoff);
    REQUIRE(plainCutoff);
    CHECK(residualRms(render(*automationEngine, 2'048, config.maxFrames),
                      render(*plainEngine, 2'048, config.maxFrames)) == 0.0);
    REQUIRE(automationEngine->enqueue_parameter(automatedCutoff, 2'048, 3'000.0));
    REQUIRE(plainEngine->enqueue_parameter(plainCutoff, 2'048, 3'000.0));
    const auto automatedStep = render(*automationEngine, 2'048, config.maxFrames);
    const auto plainStep = render(*plainEngine, 2'048, config.maxFrames);
    CHECK(residualRms(automatedStep, plainStep) == 0.0);
    CHECK(automationEngine->parameter_target(automatedCutoff) == doctest::Approx(3'000.0));
    REQUIRE(automationEngine->enqueue_release_override(automatedCutoff, 4'096));
    REQUIRE(plainEngine->enqueue_release_override(plainCutoff, 4'096));
    const auto automatedReturn = render(*automationEngine, 2'048, config.maxFrames);
    const auto plainReturn = render(*plainEngine, 2'048, config.maxFrames);
    CHECK(residualRms(automatedReturn, plainReturn) == 0.0);
    CHECK(automationEngine->parameter_target(automatedCutoff) == doctest::Approx(12'000.0));

    // With no live override, a moving automation curve remains sample-exact and
    // independent of host block size.
    Project ramp = automated;
    ramp.automation.front().points = {{MusicalTime{0, 1}, 12'000.0, {}},
                                      {MusicalTime{4, 1}, 6'000.0, {}}};
    auto rampLargeBlocks = Engine::compile(ramp, config);
    auto rampSmallBlocks = Engine::compile(ramp, config);
    REQUIRE(rampLargeBlocks);
    REQUIRE(rampSmallBlocks);
    const auto largeBlockPcm = render(*rampLargeBlocks, 4'096, 256);
    const auto smallBlockPcm = render(*rampSmallBlocks, 4'096, 64);
    CHECK(residualRms(largeBlockPcm, smallBlockPcm) == 0.0);
    CHECK(rampLargeBlocks->parameter_target(
              rampLargeBlocks->find_parameter(filter.id, "cutoff")) ==
          doctest::Approx(12'000.0 - 6'000.0 * 4'095.0 / 96'000.0).epsilon(1.0e-8));

    SidechainFixture modulated = makeSidechainProject(true);
    SidechainFixture unmodulated = makeSidechainProject(false);
    findDevice(modulated.project, "test.envelope")->parameters["attack_ms"] = 0.1;
    findDevice(unmodulated.project, "test.envelope")->parameters["attack_ms"] = 0.1;
    const double modulationFactor = std::exp2(-3.0 * 0.8);
    findDevice(unmodulated.project, "test.filter")->parameters["cutoff"] =
        12'000.0 * modulationFactor;
    const std::array<std::string_view, 1> sawSolo{"test.saw"};
    EngineCompileOptions modulatedOptions;
    modulatedOptions.soloTrackIds = sawSolo;
    modulatedOptions.assets = std::span<const AudioAssetView>(&modulated.assetView, 1);
    EngineCompileOptions plainOptions;
    plainOptions.soloTrackIds = sawSolo;
    plainOptions.assets = std::span<const AudioAssetView>(&unmodulated.assetView, 1);
    std::string error;
    auto modulatedEngine = Engine::compile(modulated.project, config, modulatedOptions, &error);
    REQUIRE_MESSAGE(modulatedEngine != nullptr, error);
    auto unmodulatedEngine = Engine::compile(unmodulated.project, config, plainOptions, &error);
    REQUIRE_MESSAGE(unmodulatedEngine != nullptr, error);
    const ParameterHandle modulatedCutoff = modulatedEngine->find_parameter("test.filter", "cutoff");
    const ParameterHandle plainModCutoff = unmodulatedEngine->find_parameter("test.filter", "cutoff");
    REQUIRE(modulatedCutoff);
    REQUIRE(plainModCutoff);
    (void)render(*modulatedEngine, 2'048, config.maxFrames);
    (void)render(*unmodulatedEngine, 2'048, config.maxFrames);
    CHECK(modulatedEngine->modulation_source_value("test.envelope") ==
          doctest::Approx(0.8).epsilon(1.0e-6));
    CHECK(std::abs(modulatedEngine->parameter_target(modulatedCutoff) -
                   12'000.0 * modulationFactor) < 0.1);
    REQUIRE(modulatedEngine->enqueue_parameter(modulatedCutoff, 2'048, 3'000.0));
    REQUIRE(unmodulatedEngine->enqueue_parameter(plainModCutoff, 2'048,
                                                  3'000.0 * modulationFactor));
    const auto modulatedStep = render(*modulatedEngine, 2'048, config.maxFrames);
    const auto unmodulatedStep = render(*unmodulatedEngine, 2'048, config.maxFrames);
    CHECK(residualRms(modulatedStep, unmodulatedStep) < 1.0e-4);
    CHECK(std::abs(modulatedEngine->parameter_target(modulatedCutoff) -
                   3'000.0 * modulationFactor) < 0.1);
    REQUIRE(modulatedEngine->enqueue_release_override(modulatedCutoff, 4'096));
    REQUIRE(unmodulatedEngine->enqueue_release_override(plainModCutoff, 4'096));
    const auto modulatedReturn = render(*modulatedEngine, 2'048, config.maxFrames);
    const auto unmodulatedReturn = render(*unmodulatedEngine, 2'048, config.maxFrames);
    CHECK(residualRms(modulatedReturn, unmodulatedReturn) < 1.0e-4);
    // Releasing onto a moving automation curve decays the manual residual over
    // the curve instead of jumping to it; the durable base commit keeps the glide.
    Project gainProject;
    gainProject.id = "smooth.moving.release";
    gainProject.name = "moving automation release regression";
    gainProject.sampleRate = 48'000;
    gainProject.tempoMap = {{MusicalTime{0, 1}, 120.0, {}}};
    Track gainMaster;
    gainMaster.id = "smooth.gain.master";
    gainMaster.kind = TrackKind::master;
    gainMaster.order = 100;
    Track audio;
    audio.id = "smooth.gain.audio";
    audio.kind = TrackKind::audio;
    audio.order = 0;
    audio.outputId = gainMaster.id;
    audio.deviceIds = {"smooth.gain"};
    gainProject.tracks = {gainMaster, audio};
    Device gain;
    gain.id = "smooth.gain";
    gain.kind = "gain";
    gain.parameters = {{"gain_db", 0.0}};
    gainProject.devices.push_back(gain);
    std::vector<Stereo> constantPcm(48'000, Stereo{0.2F, 0.2F});
    gainProject.assets.push_back({"smooth.gain.asset", "smooth-gain-hash", "audio/wav",
                                  "memory:gain", 48'000, 2, constantPcm.size(), {}});
    const AudioAssetView gainAsset{"smooth.gain.asset", constantPcm.data(),
                                   constantPcm.size(), 48'000};
    Clip gainClip;
    gainClip.id = "smooth.gain.clip";
    gainClip.trackId = audio.id;
    gainClip.length = MusicalTime{8, 1};
    gainClip.assetId = "smooth.gain.asset";
    gainClip.sourceEndFrame = constantPcm.size();
    gainClip.loop = true;
    gainProject.clips.push_back(gainClip);
    Automation movingGain;
    movingGain.id = "smooth.gain.automation";
    movingGain.target = {gain.id, "gain_db"};
    movingGain.interpolation = "linear";
    movingGain.points = {{MusicalTime{0, 1}, 0.0, {}},
                         {MusicalTime{4, 1}, -12.0, {}}};
    gainProject.automation.push_back(movingGain);
    EngineCompileOptions gainOptions;
    gainOptions.assets = std::span<const AudioAssetView>(&gainAsset, 1);
    auto gestureGain = Engine::compile(gainProject, config, gainOptions, &error);
    auto automationGain = Engine::compile(gainProject, config, gainOptions, &error);
    REQUIRE(gestureGain);
    REQUIRE(automationGain);
    const ParameterHandle gestureGainHandle =
        gestureGain->find_parameter(gain.id, "gain_db");
    const ParameterHandle automationGainHandle =
        automationGain->find_parameter(gain.id, "gain_db");
    REQUIRE(gestureGainHandle);
    REQUIRE(automationGainHandle);
    CHECK(residualRms(render(*gestureGain, 2'048, config.maxFrames),
                      render(*automationGain, 2'048, config.maxFrames)) == 0.0);
    REQUIRE(gestureGain->enqueue_parameter(gestureGainHandle, 2'048, -12.0));
    (void)render(*gestureGain, 2'048, config.maxFrames);
    (void)render(*automationGain, 2'048, config.maxFrames);
    REQUIRE(gestureGain->enqueue_release_override(gestureGainHandle, 4'096));
    REQUIRE(gestureGain->enqueue_base_parameter(gestureGainHandle, 4'096, -12.0));
    const auto movingReturn = render(*gestureGain, 12'000, config.maxFrames);
    const auto exactReturn = render(*automationGain, 12'000, config.maxFrames);
    CHECK(std::abs(gestureGain->parameter_target(gestureGainHandle) -
                   (-12.0 * 16'095.0 / 96'000.0)) < 1.0e-7);
    CHECK(std::abs(movingReturn.front().l - exactReturn.front().l) > 0.05F);
    CHECK(std::abs(movingReturn.back().l - exactReturn.back().l) < 1.0e-6F);
}

TEST_CASE("empty automation lanes do not change playback regardless of lane order") {
    Project project = makeSynthProject(120.0,
        {makeNote("empty.order.note", MusicalTime{0, 1}, MusicalTime{8, 1})});
    Automation populated;
    populated.id = "automation.populated";
    populated.target = {"test.synth", "level"};
    populated.interpolation = "step";
    populated.points = {{MusicalTime{0, 1}, 0.25, {}},
                        {MusicalTime{1, 16}, 1.0, {}}};
    project.automation.push_back(populated);

    Automation empty;
    empty.id = "automation.empty.first";
    empty.target = populated.target;
    empty.interpolation = "linear";
    Project emptyFirst = project;
    emptyFirst.automation.insert(emptyFirst.automation.begin(), empty);

    empty.id = "automation.empty.last";
    empty.interpolation = "cubic";
    Project emptyLast = project;
    emptyLast.automation.push_back(empty);
    REQUIRE(validate(emptyFirst).ok());
    REQUIRE(validate(emptyLast).ok());

    EngineConfig config;
    config.maxFrames = 128;
    auto reference = Engine::compile(project, config);
    auto withEmptyFirst = Engine::compile(emptyFirst, config);
    auto withEmptyLast = Engine::compile(emptyLast, config);
    REQUIRE(reference);
    REQUIRE(withEmptyFirst);
    REQUIRE(withEmptyLast);

    const auto referencePcm = render(*reference, 1024, config.maxFrames);
    const auto emptyFirstPcm = render(*withEmptyFirst, 1024, config.maxFrames);
    const auto emptyLastPcm = render(*withEmptyLast, 1024, config.maxFrames);
    CHECK(residualRms(referencePcm, emptyFirstPcm) == 0.0);
    CHECK(residualRms(referencePcm, emptyLastPcm) == 0.0);

    const auto referenceParameter = reference->find_parameter("test.synth", "level");
    const auto emptyFirstParameter = withEmptyFirst->find_parameter("test.synth", "level");
    const auto emptyLastParameter = withEmptyLast->find_parameter("test.synth", "level");
    REQUIRE(referenceParameter);
    REQUIRE(emptyFirstParameter);
    REQUIRE(emptyLastParameter);
    CHECK(reference->parameter_target(referenceParameter) == doctest::Approx(0.25));
    CHECK(withEmptyFirst->parameter_target(emptyFirstParameter) == doctest::Approx(0.25));
    CHECK(withEmptyLast->parameter_target(emptyLastParameter) == doctest::Approx(0.25));
}

TEST_CASE("A11: seek with crossing note and reverb tail matches full-render crop") {
    constexpr double bpm = 127.0;
    Project project = makeSynthProject(bpm,
        {makeNote("test.crossing", MusicalTime{4, 1}, MusicalTime{8, 1}, 48)}, true);
    Device filter;
    filter.id = "test.a11.filter";
    filter.kind = "filter";
    filter.parameters = {{"cutoff", 12'000.0}, {"resonance", 20.0}};
    project.devices.insert(project.devices.begin() + 1, filter);
    project.tracks[1].deviceIds.insert(project.tracks[1].deviceIds.begin() + 1, filter.id);
    Automation cutoff;
    cutoff.id = "test.a11.cutoff.automation";
    cutoff.target = {filter.id, "cutoff"};
    cutoff.interpolation = "linear";
    cutoff.points = {{MusicalTime{0, 1}, 12'000.0, {}},
                     {MusicalTime{2, 1}, 6'000.0, {}},
                     {MusicalTime{16, 1}, 6'000.0, {}}};
    project.automation.push_back(std::move(cutoff));
    EngineConfig config;
    config.maxFrames = 256;
    auto full = Engine::compile(project, config);
    auto preroll = Engine::compile(project, config);
    REQUIRE(full);
    REQUIRE(preroll);
    const std::uint64_t selectionStart = frameAtQuarter(6.0, bpm);
    constexpr std::uint64_t selectionLength = 8192;
    const auto complete = render(*full, selectionStart + selectionLength, 64);
    REQUIRE(preroll->seek(selectionStart));
    CHECK(preroll->frame_position() == selectionStart);
    const auto selected = render(*preroll, selectionLength, 128);
    const std::span<const Stereo> crop(complete.data() + selectionStart, selectionLength);
    CHECK(residualRms(crop, selected) <= std::pow(10.0, -90.0 / 20.0));
    REQUIRE(full->seek(selectionStart)); // re-seek the already-rendered instance after cutoff automation/tail state
    const auto reused = render(*full, selectionLength, 64);
    CHECK(residualRms(crop, reused) <= std::pow(10.0, -90.0 / 20.0));
}

TEST_CASE("reference output is isolated, sends are topological, and cycles are rejected") {
    Project reference = makeSynthProject(120.0,
        {makeNote("test.reference.note", MusicalTime{0, 1}, MusicalTime{4, 1})});
    Track& referenceTrack = reference.tracks[1];
    referenceTrack.kind = TrackKind::reference;
    referenceTrack.outputId.clear();
    EngineConfig config;
    config.maxFrames = 128;
    auto referenceEngine = Engine::compile(reference, config);
    REQUIRE(referenceEngine);
    const auto referenceOutput = render(*referenceEngine, 1024, 64);
    CHECK(std::all_of(referenceOutput.begin(), referenceOutput.end(), [](const Stereo& sample) {
        return sample.l == 0.0F && sample.r == 0.0F;
    }));
    std::string error;
    EngineCompileOptions preSendOptions;
    SidechainFixture excludedReferenceBase = makeSidechainProject(false);
    findTrack(excludedReferenceBase.project, "test.kick")->kind = TrackKind::reference;
    findTrack(excludedReferenceBase.project, "test.kick")->outputId.clear();
    findDevice(excludedReferenceBase.project, "test.envelope")->sidechainTrackId.clear();
    preSendOptions.assets = std::span<const AudioAssetView>(&excludedReferenceBase.assetView, 1);
    auto excludedReferenceDry = Engine::compile(excludedReferenceBase.project, config, preSendOptions, &error);
    REQUIRE_MESSAGE(excludedReferenceDry != nullptr, error);
    const auto dryReferenceMix = render(*excludedReferenceDry, 2048, 128);
    SidechainFixture excludedReferenceSend = makeSidechainProject(false);
    findTrack(excludedReferenceSend.project, "test.kick")->kind = TrackKind::reference;
    findTrack(excludedReferenceSend.project, "test.kick")->outputId.clear();
    findDevice(excludedReferenceSend.project, "test.envelope")->sidechainTrackId.clear();
    Send mutedPreSend;
    mutedPreSend.id = "test.reference.prefader.send";
    mutedPreSend.targetTrackId = "test.chord";
    mutedPreSend.preFader = true;
    findTrack(excludedReferenceSend.project, "test.kick")->sends.push_back(mutedPreSend);
    preSendOptions.assets = std::span<const AudioAssetView>(&excludedReferenceSend.assetView, 1);
    auto excludedReferenceWithSend = Engine::compile(excludedReferenceSend.project, config, preSendOptions);
    REQUIRE(excludedReferenceWithSend);
    const auto preSentReferenceMix = render(*excludedReferenceWithSend, 2048, 128);
    CHECK(residualRms(dryReferenceMix, preSentReferenceMix) == 0.0);

    EngineCompileOptions audioOptions;
    SidechainFixture refDetector = makeSidechainProject(false);
    REQUIRE(findTrack(refDetector.project, "test.kick") != nullptr);
    findTrack(refDetector.project, "test.kick")->kind = TrackKind::reference;
    findTrack(refDetector.project, "test.kick")->outputId.clear();
    audioOptions.assets = std::span<const AudioAssetView>(&refDetector.assetView, 1);
    CHECK(Engine::compile(refDetector.project, config, audioOptions, &error) == nullptr);
    CHECK(error.find("reference") != std::string::npos);

    SidechainFixture refSend = makeSidechainProject(false);
    findTrack(refSend.project, "test.kick")->kind = TrackKind::reference;
    findDevice(refSend.project, "test.envelope")->sidechainTrackId.clear();
    findTrack(refSend.project, "test.kick")->outputId.clear();
    Send forbiddenDetector;
    forbiddenDetector.id = "test.reference.detector.send";
    forbiddenDetector.targetTrackId = "test.chord";
    forbiddenDetector.sidechain = true;
    forbiddenDetector.preFader = true;
    findTrack(refSend.project, "test.kick")->sends.push_back(forbiddenDetector);
    audioOptions.assets = std::span<const AudioAssetView>(&refSend.assetView, 1);
    error.clear();
    CHECK(Engine::compile(refSend.project, config, audioOptions, &error) == nullptr);
    CHECK(error.find("reference") != std::string::npos);

    SidechainFixture refModulation = makeSidechainProject(true);
    Track* chord = findTrack(refModulation.project, "test.chord");
    REQUIRE(chord != nullptr);
    chord->deviceIds.erase(std::remove(chord->deviceIds.begin(), chord->deviceIds.end(),
                                       "test.envelope"), chord->deviceIds.end());
    findDevice(refModulation.project, "test.envelope")->sidechainTrackId.clear();
    Track referenceSource;
    referenceSource.id = "test.reference.source";
    referenceSource.kind = TrackKind::reference;
    referenceSource.order = 5;
    referenceSource.outputId.clear();
    referenceSource.deviceIds = {"test.envelope"};
    refModulation.project.tracks.push_back(std::move(referenceSource));
    audioOptions.assets = std::span<const AudioAssetView>(&refModulation.assetView, 1);
    error.clear();
    CHECK(Engine::compile(refModulation.project, config, audioOptions, &error) == nullptr);
    CHECK_MESSAGE(error.find("reference") != std::string::npos, error);

    Project cycle;
    cycle.id = "engine.test.cycle";
    Track master;
    master.id = "cycle.master";
    master.kind = TrackKind::master;
    Track a;
    a.id = "cycle.a";
    a.kind = TrackKind::bus;
    a.outputId = "cycle.b";
    Track b;
    b.id = "cycle.b";
    b.kind = TrackKind::bus;
    b.outputId = "cycle.a";
    cycle.tracks = {master, a, b};
    error.clear();
    CHECK(Engine::compile(cycle, config, {}, &error) == nullptr);
    const bool reportsCycle = error.find("cycle") != std::string::npos || error.find("routing") != std::string::npos;
    CHECK(reportsCycle);
}

TEST_CASE("normal sends route topologically as additional parallel paths") {
    Project project = makeSynthProject(120.0,
        {makeNote("test.send.note", MusicalTime{0, 1}, MusicalTime{4, 1})});
    Track master = project.tracks[0];
    Track voice = project.tracks[1];
    Track bus;
    bus.id = "test.send.bus";
    bus.kind = TrackKind::bus;
    bus.order = 1;
    bus.outputId = master.id;
    Send send;
    send.id = "test.voice.send";
    send.targetTrackId = bus.id;
    send.gain = 0.5;
    send.preFader = true;
    voice.sends.push_back(send);
    project.tracks = {master, bus, voice};

    EngineConfig config;
    config.maxFrames = 128;
    auto engine = Engine::compile(project, config);
    REQUIRE(engine);
    const TapHandle voiceTap = engine->find_tap(voice.id);
    REQUIRE(voiceTap);
    std::array<float, 128> left{}, right{};
    REQUIRE(engine->render(left.data(), right.data(), left.size()));
    const auto source = engine->tap_buffer(voiceTap);
    REQUIRE(source.size() == left.size());
    for (std::size_t index = 0; index < source.size(); ++index) {
        CHECK(left[index] == doctest::Approx(source[index].l * 1.5F).epsilon(1.0e-6));
        CHECK(right[index] == doctest::Approx(source[index].r * 1.5F).epsilon(1.0e-6));
    }
}
TEST_CASE("live parameter overrides release to automation across call order, loops and preroll") {
    Project project = makeSynthProject(120.0,
        {makeNote("gesture.note", MusicalTime{0, 1}, MusicalTime{8, 1})});
    Device filter;
    filter.id = "gesture.filter";
    filter.kind = "filter";
    filter.parameters = {{"cutoff", 12'000.0}};
    project.devices.push_back(filter);
    project.tracks[1].deviceIds.push_back(filter.id);
    Automation automation;
    automation.id = "gesture.cutoff.automation";
    automation.target = {filter.id, "cutoff"};
    automation.interpolation = "linear";
    automation.points = {{MusicalTime{0, 1}, 12'000.0, {}},
                         {MusicalTime{4, 1}, 6'000.0, {}}};
    project.automation.push_back(std::move(automation));

    const auto automationAt = [](std::uint64_t frame) {
        return 12'000.0 - 6'000.0 * static_cast<double>(frame) / 96'000.0;
    };
    EngineConfig config;
    config.maxFrames = 256;
    config.controlEventCapacity = 16;
    auto engine = Engine::compile(project, config);
    REQUIRE(engine);
    const ParameterHandle cutoff = engine->find_parameter("gesture.filter", "cutoff");
    REQUIRE(cutoff);

    // An earlier cancel invalidates a previously queued far-future value for this handle.
    REQUIRE(engine->enqueue_parameter(cutoff, 300, 7'000.0));
    REQUIRE(engine->enqueue_parameter(cutoff, 100, 9'000.0));
    REQUIRE(engine->enqueue_release_override(cutoff, 200));
    (void)render(*engine, 101, 256);
    CHECK(engine->parameter_target(cutoff) == doctest::Approx(9'000.0));
    (void)render(*engine, 100, 256);
    CHECK(std::abs(engine->parameter_target(cutoff) - automationAt(200)) < 0.1);
    (void)render(*engine, 100, 256);
    CHECK(std::abs(engine->parameter_target(cutoff) - automationAt(300)) < 0.1);

    // Same-frame call order is honored: release-then-value ends overridden; value-then-release restores.
    REQUIRE(engine->enqueue_release_override(cutoff, 400));
    REQUIRE(engine->enqueue_parameter(cutoff, 400, 9'000.0));
    (void)render(*engine, 100, 256);
    CHECK(engine->parameter_target(cutoff) == doctest::Approx(9'000.0));
    REQUIRE(engine->enqueue_parameter(cutoff, 500, 8'000.0));
    REQUIRE(engine->enqueue_release_override(cutoff, 500));
    (void)render(*engine, 100, 256);
    CHECK(std::abs(engine->parameter_target(cutoff) - automationAt(500)) < 0.1);

    // Gesture state survives a timeline loop, while an older queued sample cannot revive after cancel.
    REQUIRE(engine->set_loop({0, 5003, LoopMode::restartFromPreRoll}));
    REQUIRE(engine->enqueue_parameter(cutoff, 6000, 7'000.0));
    REQUIRE(engine->enqueue_parameter(cutoff, 800, 9'000.0));
    REQUIRE(engine->enqueue_release_override(cutoff, 5500));
    (void)render(*engine, 299, 256);
    (void)render(*engine, 1, 256);
    CHECK(engine->parameter_target(cutoff) == doctest::Approx(9'000.0));
    (void)render(*engine, 4700, 256);
    CHECK(engine->frame_position() == 498);
    CHECK(engine->monotonic_frame_position() == 5501);
    CHECK(std::abs(engine->parameter_target(cutoff) - automationAt(497)) < 0.1);
    (void)render(*engine, 500, 256);
    CHECK(engine->frame_position() == 998);
    CHECK(engine->monotonic_frame_position() == 6001);
    CHECK(std::abs(engine->parameter_target(cutoff) - automationAt(997)) < 0.1);

    // Seeking preserves emitted-frame time but drops controls from the prior control epoch.
    REQUIRE(engine->enqueue_parameter(cutoff, 6006, 7'000.0));
    REQUIRE(engine->seek(200));
    CHECK(engine->frame_position() == 200);
    CHECK(engine->monotonic_frame_position() == 6001);
    (void)render(*engine, 6, 256);
    CHECK(std::abs(engine->parameter_target(cutoff) - automationAt(205)) < 0.1);
    REQUIRE(engine->enqueue_parameter(cutoff, 6007, 9'000.0));
    REQUIRE(engine->enqueue_release_override(cutoff, 6008));
    (void)render(*engine, 1, 256);
    CHECK(engine->parameter_target(cutoff) == doctest::Approx(9'000.0));
    (void)render(*engine, 1, 256);
    CHECK(std::abs(engine->parameter_target(cutoff) - automationAt(207)) < 0.1);

    // Rejection is observable to the producer; reset drops the queued old-epoch value.
    EngineConfig boundedConfig = config;
    boundedConfig.controlEventCapacity = 1;
    auto bounded = Engine::compile(project, boundedConfig);
    REQUIRE(bounded);
    const ParameterHandle boundedCutoff = bounded->find_parameter("gesture.filter", "cutoff");
    REQUIRE(boundedCutoff);
    CHECK(bounded->enqueue_parameter(boundedCutoff, 10, 7'000.0));
    CHECK_FALSE(bounded->enqueue_release_override(boundedCutoff, 11));
    CHECK(bounded->reset());
    (void)render(*bounded, 1, 256);
    CHECK(std::abs(bounded->parameter_target(boundedCutoff) - automationAt(0)) < 0.1);
    CHECK_FALSE(bounded->enqueue_release_override(boundedCutoff, 0));
}
TEST_CASE("dense same-frame controls compact once and preserve future order and invalidation") {
    Project project = makeSynthProject(120.0, {});
    Device filter;
    filter.id = "dense.control.filter";
    filter.kind = "filter";
    filter.parameters = {{"cutoff", 12'000.0}};
    project.devices.push_back(filter);
    project.tracks[1].deviceIds.push_back(filter.id);
    EngineConfig config;
    config.maxFrames = 32;
    config.controlEventCapacity = 4'096;
    auto engine = Engine::compile(project, config);
    REQUIRE(engine);
    const ParameterHandle cutoff = engine->find_parameter(filter.id, "cutoff");
    REQUIRE(cutoff);

    constexpr std::uint32_t denseCount = 2'648;
    for (std::uint32_t index = 0; index < denseCount; ++index)
        REQUIRE(engine->enqueue_parameter(cutoff, 0, 5'000.0 + index));
    (void)render(*engine, 1, config.maxFrames);
    CHECK(engine->parameter_target(cutoff) == doctest::Approx(5'000.0 + denseCount - 1));

    // Events are submitted out of frame order. Equal-frame order is FIFO, and
    // the frame-4 release invalidates the older frame-5 value after compaction.
    REQUIRE(engine->enqueue_parameter(cutoff, 5, 7'000.0));
    REQUIRE(engine->enqueue_parameter(cutoff, 3, 16'000.0));
    REQUIRE(engine->enqueue_parameter(cutoff, 4, 9'000.0));
    REQUIRE(engine->enqueue_release_override(cutoff, 4));
    REQUIRE(engine->enqueue_parameter(cutoff, 6, 8'000.0));
    (void)render(*engine, 2, config.maxFrames);
    CHECK(engine->parameter_target(cutoff) == doctest::Approx(5'000.0 + denseCount - 1));
    (void)render(*engine, 1, config.maxFrames);
    CHECK(engine->parameter_target(cutoff) == doctest::Approx(16'000.0));
    (void)render(*engine, 1, config.maxFrames);
    CHECK(engine->parameter_target(cutoff) == doctest::Approx(12'000.0));
    (void)render(*engine, 1, config.maxFrames);
    CHECK(engine->parameter_target(cutoff) == doctest::Approx(12'000.0));
    (void)render(*engine, 1, config.maxFrames);
    CHECK(engine->parameter_target(cutoff) == doctest::Approx(8'000.0));
}
TEST_CASE("cubic automation uses 0-slope smoothstep without changing endpoints or coverage") {
    Project project = makeSynthProject(120.0, {});
    Device filter;
    filter.id = "test.cubic.filter";
    filter.kind = "filter";
    filter.parameters = {{"cutoff", 12'000.0}};
    project.devices.push_back(filter);
    project.tracks[1].deviceIds.push_back(filter.id);
    Automation automation;
    automation.id = "test.cubic.automation";
    automation.target = {filter.id, "cutoff"};
    automation.interpolation = "cubic";
    automation.points = {{MusicalTime{0, 1}, 12'000.0, {}},
                         {MusicalTime{4, 1}, 6'000.0, {}}};
    project.automation.push_back(automation);
    EngineConfig config;
    config.maxFrames = 256;
    auto cubic = Engine::compile(project, config);
    REQUIRE(cubic);
    const ParameterHandle cubicCutoff = cubic->find_parameter(filter.id, "cutoff");
    REQUIRE(cubicCutoff);
    CHECK(cubic->frame_at(MusicalTime{1, 1}) == 24'000);
    CHECK(cubic->parameter_target(cubicCutoff) == doctest::Approx(12'000.0));
    REQUIRE(cubic->seek(24'000));
    CHECK(cubic->parameter_target(cubicCutoff) == doctest::Approx(11'062.5).epsilon(1e-5));
    CHECK(cubic->parameter_base_value(cubicCutoff) == doctest::Approx(11'062.5).epsilon(1e-5));
    REQUIRE(cubic->seek(96'000));
    CHECK(cubic->parameter_target(cubicCutoff) == doctest::Approx(6'000.0).epsilon(1e-4));
    (void)render(*cubic, 1, 256);
    CHECK(cubic->parameter_target(cubicCutoff) == doctest::Approx(6'000.0));
    (void)render(*cubic, 1, 256);
    CHECK(cubic->parameter_target(cubicCutoff) == doctest::Approx(12'000.0));

    project.automation[0].interpolation = "linear";
    auto linear = Engine::compile(project, config);
    REQUIRE(linear);
    const ParameterHandle linearCutoff = linear->find_parameter(filter.id, "cutoff");
    REQUIRE(linearCutoff);
    REQUIRE(linear->seek(24'000));
    CHECK(linear->parameter_target(linearCutoff) == doctest::Approx(10'500.0).epsilon(1e-5));
    REQUIRE(linear->seek(96'000));
    CHECK(linear->parameter_target(linearCutoff) == doctest::Approx(6'000.0).epsilon(1e-4));
    (void)render(*linear, 2, 256);
    CHECK(linear->parameter_target(linearCutoff) == doctest::Approx(12'000.0));
}
TEST_CASE("catalog controls omitted by a sparse legacy synth remain findable and automatable") {
    Project project = makeSynthProject(120.0,
        {makeNote("sparse.note", MusicalTime{0, 1}, MusicalTime{8, 1})});
    Automation macro;
    macro.id = "sparse.macro.automation";
    macro.target = {"test.synth", "macro1"};
    macro.interpolation = "linear";
    macro.points = {{MusicalTime{0, 1}, 0.5, {}}, {MusicalTime{4, 1}, 0.9, {}}};
    project.automation.push_back(macro);
    EngineConfig config;
    config.maxFrames = 128;
    auto engine = Engine::compile(project, config);
    REQUIRE(engine);
    const ParameterHandle handle = engine->find_parameter("test.synth", "macro1");
    REQUIRE(handle);
    CHECK(engine->parameter_base_value(handle) == doctest::Approx(0.5));
    REQUIRE(engine->seek(48'000));
    CHECK(engine->parameter_target(handle) == doctest::Approx(0.7).epsilon(1.0e-5));
    REQUIRE(engine->enqueue_parameter(handle, 0, 0.8));
    (void)render(*engine, 1, 128);
    CHECK(engine->parameter_target(handle) == doctest::Approx(0.8));
    REQUIRE(engine->enqueue_release_override(handle, 1));
    (void)render(*engine, 1, 128);
    CHECK(engine->parameter_target(handle) == doctest::Approx(0.7).epsilon(1.0e-5));
    CHECK(engine->modulation_source_value("test.synth", "macro1") > 0.0);
}
TEST_CASE("base parameter commits persist, release gestures, respect automation and restore through preroll/loops") {
    Project project = makeSynthProject(120.0,
        {makeNote("base.commit.note", MusicalTime{0, 1}, MusicalTime{8, 1})});
    Device filter;
    filter.id = "base.commit.filter";
    filter.kind = "filter";
    filter.parameters = {{"cutoff", 12'000.0}};
    project.devices.push_back(filter);
    project.tracks[1].deviceIds.push_back(filter.id);
    Automation cutoffAutomation;
    cutoffAutomation.id = "base.commit.automation";
    cutoffAutomation.target = {filter.id, "cutoff"};
    cutoffAutomation.interpolation = "linear";
    cutoffAutomation.points = {{MusicalTime{0, 1}, 12'000.0, {}},
                               {MusicalTime{4, 1}, 6'000.0, {}}};
    project.automation.push_back(std::move(cutoffAutomation));
    const auto automationAt = [](std::uint64_t frame) {
        return 12'000.0 - 6'000.0 * static_cast<double>(frame) / 96'000.0;
    };

    EngineConfig config;
    config.maxFrames = 256;
    config.controlEventCapacity = 16;
    auto engine = Engine::compile(project, config);
    REQUIRE(engine);
    const ParameterHandle cutoff = engine->find_parameter(filter.id, "cutoff");
    REQUIRE(cutoff);

    // The older queued future gesture is discarded; the base commit takes effect
    // exactly at frame 100, but active automation remains the audible base.
    REQUIRE(engine->enqueue_parameter(cutoff, 300, 7'000.0));
    REQUIRE(engine->enqueue_base_parameter(cutoff, 100, 9'000.0));
    (void)render(*engine, 101, 256);
    CHECK(std::abs(engine->parameter_target(cutoff) - automationAt(100)) < 0.1);
    CHECK(std::abs(engine->parameter_base_value(cutoff) - automationAt(100)) < 0.1);
    (void)render(*engine, 200, 256);
    CHECK(std::abs(engine->parameter_target(cutoff) - automationAt(300)) < 0.1);
    CHECK(std::abs(engine->parameter_base_value(cutoff) - automationAt(300)) < 0.1);

    // On the same sample, a base commit after a gesture releases that override.
    REQUIRE(engine->enqueue_parameter(cutoff, 301, 11'000.0));
    REQUIRE(engine->enqueue_base_parameter(cutoff, 301, 8'000.0));
    (void)render(*engine, 1, 256);
    CHECK(std::abs(engine->parameter_target(cutoff) - automationAt(301)) < 0.1);
    CHECK(std::abs(engine->parameter_base_value(cutoff) - automationAt(301)) < 0.1);

    // Seeking prerolls from the persisted base. A checkpoint compiled from the
    // project snapshot must not replace this runtime base at the next loop wrap.
    REQUIRE(engine->seek(100'050));
    CHECK(engine->monotonic_frame_position() == 302);
    CHECK(engine->parameter_base_value(cutoff) == doctest::Approx(8'000.0));
    REQUIRE(engine->set_loop({100'050, 105'053, LoopMode::restartFromPreRoll}));
    (void)render(*engine, 5003, 256);
    CHECK(engine->frame_position() == 100'050);
    CHECK(engine->parameter_base_value(cutoff) == doctest::Approx(8'000.0));
    CHECK(engine->parameter_target(cutoff) == doctest::Approx(8'000.0));

    Project nonAutomated = makeSynthProject(120.0,
        {makeNote("base.nonautomated.note", MusicalTime{0, 1}, MusicalTime{8, 1})});
    Device plainFilter;
    plainFilter.id = "base.plain.filter";
    plainFilter.kind = "filter";
    plainFilter.parameters = {{"cutoff", 12'000.0}};
    nonAutomated.devices.push_back(plainFilter);
    nonAutomated.tracks[1].deviceIds.push_back(plainFilter.id);
    auto plain = Engine::compile(nonAutomated, config);
    REQUIRE(plain);
    const ParameterHandle plainCutoff = plain->find_parameter(plainFilter.id, "cutoff");
    REQUIRE(plainCutoff);
    REQUIRE(plain->enqueue_base_parameter(plainCutoff, 10, 10'000.0));
    (void)render(*plain, 11, 256);
    CHECK(plain->parameter_base_value(plainCutoff) == doctest::Approx(10'000.0));
    REQUIRE(plain->seek(1000));
    CHECK(plain->parameter_base_value(plainCutoff) == doctest::Approx(10'000.0));

    // Overflow and invalid input are synchronously reported; a reset invalidates
    // an unconsumed commit from the old control epoch.
    EngineConfig boundedConfig = config;
    boundedConfig.controlEventCapacity = 1;
    auto bounded = Engine::compile(nonAutomated, boundedConfig);
    REQUIRE(bounded);
    const ParameterHandle boundedCutoff = bounded->find_parameter(plainFilter.id, "cutoff");
    REQUIRE(boundedCutoff);
    CHECK(bounded->enqueue_base_parameter(boundedCutoff, 10, 9'000.0));
    CHECK_FALSE(bounded->enqueue_base_parameter(boundedCutoff, 11, 8'000.0));
    CHECK_FALSE(bounded->enqueue_base_parameter(boundedCutoff, 11, std::numeric_limits<double>::quiet_NaN()));
    CHECK(bounded->reset());
    (void)render(*bounded, 1, 256);
    CHECK(bounded->parameter_target(boundedCutoff) == doctest::Approx(12'000.0));
    CHECK_FALSE(bounded->enqueue_base_parameter(boundedCutoff, 0, 9'000.0));
}
TEST_CASE("loop checkpoint seeks reuse exact preroll and reject state after a base commit") {
    constexpr double bpm = 127.0;
    const std::uint64_t loopStart = frameAtQuarter(4.0, bpm);
    constexpr std::uint64_t loopLength = 20'000;
    constexpr std::uint64_t selectionOffset = 2'500;
    constexpr std::uint64_t selectionFrames = 512;
    const std::uint64_t selectionStart = loopStart + selectionOffset;
    EngineConfig config;
    config.maxFrames = 256;

    const Project project = makeSynthProject(bpm,
        {makeNote("checkpoint.crossing", MusicalTime{0, 1}, MusicalTime{16, 1}, 48)}, true);
    auto cached = Engine::compile(project, config);
    auto fullPreroll = Engine::compile(project, config);
    REQUIRE(cached);
    REQUIRE(fullPreroll);
    REQUIRE(cached->set_loop({loopStart, loopStart + loopLength, LoopMode::restartFromPreRoll}));
    REQUIRE(cached->seek(loopStart)); // set_loop has already prepared this exact state
    CHECK(cached->frame_position() == loopStart);
    CHECK(cached->monotonic_frame_position() == 0);
    (void)render(*cached, 128, 128);
    REQUIRE(cached->seek(selectionStart)); // used instance, still reuses the loop checkpoint
    CHECK(cached->monotonic_frame_position() == 128);
    REQUIRE(fullPreroll->seek(selectionStart)); // no loop checkpoint: reconstruct from frame zero
    const auto cachedSelection = render(*cached, selectionFrames, 128);
    const auto fullSelection = render(*fullPreroll, selectionFrames, 128);
    CHECK(residualRms(cachedSelection, fullSelection) == 0.0);

    Project edited = makeSynthProject(bpm,
        {makeNote("checkpoint.base.crossing", MusicalTime{0, 1}, MusicalTime{16, 1}, 48)}, true);
    Device filter;
    filter.id = "checkpoint.filter";
    filter.kind = "filter";
    filter.parameters = {{"cutoff", 12'000.0}, {"resonance", 0.9}};
    edited.devices.push_back(filter);
    edited.tracks[1].deviceIds.insert(edited.tracks[1].deviceIds.begin() + 1, filter.id);
    auto baseChanged = Engine::compile(edited, config);
    REQUIRE(baseChanged);
    REQUIRE(baseChanged->set_loop({loopStart, loopStart + loopLength, LoopMode::restartFromPreRoll}));
    const ParameterHandle cutoff = baseChanged->find_parameter(filter.id, "cutoff");
    REQUIRE(cutoff);
    REQUIRE(baseChanged->enqueue_base_parameter(cutoff, 0, 6'000.0));
    (void)render(*baseChanged, 1, 128); // invalidates the prepared checkpoint's base revision
    REQUIRE(baseChanged->seek(selectionStart)); // must fall back to a fresh exact preroll

    findDevice(edited, filter.id)->parameters["cutoff"] = 6'000.0;
    auto committedSnapshot = Engine::compile(edited, config);
    REQUIRE(committedSnapshot);
    REQUIRE(committedSnapshot->seek(selectionStart));
    const auto changedSelection = render(*baseChanged, selectionFrames, 128);
    const auto snapshotSelection = render(*committedSnapshot, selectionFrames, 128);
    CHECK(residualRms(changedSelection, snapshotSelection) == 0.0);
}
TEST_CASE("restart wraps restore notes and preserve committed gain after a late-cycle note") {
    constexpr double bpm = 120.0;
    const std::uint64_t quarterFrames = frameAtQuarter(1.0, bpm);
    const std::uint64_t loopStart = frameAtQuarter(4.0, bpm);
    const std::uint64_t loopEnd = frameAtQuarter(8.0, bpm);
    const std::uint64_t loopLength = loopEnd - loopStart;
    const std::uint64_t restFrames = loopLength - quarterFrames;
    const std::uint64_t bStart = frameAtQuarter(7.0, bpm) - loopStart;
    Project project = makeSynthProject(bpm, {
        makeNote("wrap.voice.a", MusicalTime{3, 1}, MusicalTime{2, 1}, 48),
        makeNote("wrap.voice.b", MusicalTime{7, 1}, MusicalTime{1, 1}, 72),
    });
    Device gain;
    gain.id = "wrap.gain";
    gain.kind = "gain";
    gain.parameters = {{"gain_db", 0.0}};
    project.devices.push_back(gain);
    project.tracks[1].deviceIds.push_back(gain.id);

    EngineConfig config;
    config.maxFrames = 256;
    auto engine = Engine::compile(project, config);
    REQUIRE(engine);
    REQUIRE(engine->set_loop({loopStart, loopEnd, LoopMode::restartFromPreRoll}));
    REQUIRE(engine->seek(loopStart));
    const ParameterHandle gainHandle = engine->find_parameter(gain.id, "gain_db");
    REQUIRE(gainHandle);
    REQUIRE(engine->enqueue_base_parameter(gainHandle, 0, -6.0));

    Project committedProject = project;
    findDevice(committedProject, gain.id)->parameters["gain_db"] = -6.0;
    auto expectedEngine = Engine::compile(committedProject, config);
    REQUIRE(expectedEngine);
    REQUIRE(expectedEngine->seek(loopStart));
    const auto expectedFirstQuarter = render(*expectedEngine, quarterFrames, 256);

    const auto firstPass = render(*engine, loopLength, 256);
    const std::span<const Stereo> firstPassIntro{firstPass.data(),
        static_cast<std::size_t>(quarterFrames)};
    CHECK(residualRms(firstPassIntro, expectedFirstQuarter) == 0.0);
    float bPeak = 0.0F;
    for (std::size_t index = static_cast<std::size_t>(bStart); index < firstPass.size(); ++index) {
        bPeak = std::max(bPeak, std::max(std::abs(firstPass[index].l), std::abs(firstPass[index].r)));
    }
    CHECK(bPeak > 0.001F); // B played in the final quarter before the first wrap.
    CHECK(engine->frame_position() == loopStart);
    CHECK(engine->parameter_base_value(gainHandle) == doctest::Approx(-6.0));

    for (std::uint64_t wrap = 1; wrap <= 3; ++wrap) {
        const auto introAfterWrap = render(*engine, quarterFrames, 256);
        CHECK(residualRms(introAfterWrap, expectedFirstQuarter) == 0.0);
        CHECK(engine->parameter_base_value(gainHandle) == doctest::Approx(-6.0));
        CHECK(engine->parameter_target(gainHandle) == doctest::Approx(-6.0));
        if (wrap < 3) {
            (void)render(*engine, restFrames, 256);
            CHECK(engine->frame_position() == loopStart);
        }
    }
}
TEST_CASE("Engine exports the canonical expanded note schedule with timing and MIDI channel") {
    Note note = makeNote("export.note", MusicalTime{0, 1}, MusicalTime{2, 1}, 60);
    note.channel = 9;
    note.cents = 12.5;
    note.velocity = 0.8;
    Project project = makeSynthProject(120.0, {note});
    project.tempoMap = {{MusicalTime{0, 1}, 120.0, {}}, {MusicalTime{6, 1}, 60.0, {}}};
    project.patterns[0].loopDuration = MusicalTime{4, 1};
    project.clips[0].start = MusicalTime{1, 1};
    project.clips[0].length = MusicalTime{9, 1};
    project.clips[0].loop = true;
    project.clips[0].sourceOffset = MusicalTime{1, 1};
    project.clips[0].transpose = 12;
    project.clips[0].gain = 0.5;

    EngineConfig config;
    auto engine = Engine::compile(project, config);
    REQUIRE(engine);
    const EngineScheduleView view = engine->schedule();
    REQUIRE(view.notes.size() == 3);
    REQUIRE(view.tempoMap.size() == 2);
    REQUIRE(view.timeSignatures.size() == 1);
    const std::array<long double, 3> starts{1.0L, 4.0L, 8.0L};
    const std::array<long double, 3> ends{2.0L, 6.0L, 10.0L};
    const std::array<std::uint64_t, 3> startFrames{24'000, 96'000, 240'000};
    const std::array<std::uint64_t, 3> endFrames{48'000, 144'000, 336'000};
    for (std::size_t index = 0; index < view.notes.size(); ++index) {
        const ScheduledNote& expanded = view.notes[index];
        CHECK(expanded.trackId == "test.voice");
        CHECK(expanded.clipId == "test.clip");
        CHECK(expanded.patternId == "test.pattern");
        CHECK(expanded.noteId == "export.note");
        CHECK(expanded.repetition == index);
        CHECK(expanded.startQuarter == doctest::Approx(static_cast<double>(starts[index])));
        CHECK(expanded.endQuarter == doctest::Approx(static_cast<double>(ends[index])));
        CHECK(expanded.startFrame == startFrames[index]);
        CHECK(expanded.endFrame == endFrames[index]);
        CHECK(expanded.pitch == 72);
        CHECK(expanded.cents == doctest::Approx(12.5));
        CHECK(expanded.velocity == doctest::Approx(0.4));
        CHECK(expanded.channel == 9);
    }
    CHECK(view.notes[0].token != view.notes[1].token);
    CHECK(view.notes[1].token != view.notes[2].token);
}

TEST_CASE("block PerformanceEvents are bounded, sample-accurate, channel-aware and monitor without timeline advance") {
    EngineConfig config;
    config.maxFrames = 128;
    config.performanceEventCapacity = 8;
    const Project project = makeSynthProject(120.0, {});
    auto engine = Engine::compile(project, config);
    REQUIRE(engine);
    const TrackHandle voice = engine->find_track("test.voice");
    REQUIRE(voice);
    const std::array<PerformanceEvent, 2> events{{
        {8, voice, 42, 1, PerformanceEventKind::noteOn, 2, 60, 1.0F, 0.0F},
        {80, voice, 42, 2, PerformanceEventKind::noteOff, 2, 60, 0.0F, 0.0F},
    }};
    std::array<float, 128> left{}, right{};
    REQUIRE(engine->render(left.data(), right.data(), 128, events));
    CHECK(engine->frame_position() == 128);
    CHECK(engine->monotonic_frame_position() == 128);
    for (std::size_t index = 0; index < 8; ++index) CHECK(left[index] == 0.0F);
    float activePeak = 0.0F;
    for (std::size_t index = 8; index < 80; ++index) activePeak = std::max(activePeak, std::abs(left[index]));
    CHECK(activePeak > 0.001F);

    const std::array<PerformanceEvent, 2> monitorEvents{{
        {1, voice, 43, 3, PerformanceEventKind::noteOn, 5, 67, 1.0F, 0.0F},
        {64, voice, 43, 4, PerformanceEventKind::noteOff, 5, 67, 0.0F, 0.0F},
    }};
    REQUIRE(engine->render_monitor(left.data(), right.data(), 128, monitorEvents));
    CHECK(engine->frame_position() == 128);
    CHECK(engine->monotonic_frame_position() == 256);
    CHECK(std::abs(left[0]) == 0.0F);
    CHECK(std::any_of(left.begin(), left.end(), [](float value) { return std::abs(value) > 0.001F; }));

    const PerformanceEvent invalid{128, voice, 44, 5, PerformanceEventKind::noteOn, 0, 60, 1.0F, 0.0F};
    CHECK_FALSE(engine->render(left.data(), right.data(), 128, std::span<const PerformanceEvent>(&invalid, 1)));
    CHECK(engine->frame_position() == 128);
    CHECK(engine->monotonic_frame_position() == 256);
}

TEST_CASE("disabled instrument tracks compile no arrangement schedule and ignore live performance") {
    EngineConfig config;
    config.maxFrames = 128;
    Project project = makeSynthProject(120.0,
        {makeNote("disabled.arrangement.note", MusicalTime{0, 1}, MusicalTime{1, 1})});
    project.tracks[1].enabled = false;
    auto engine = Engine::compile(project, config);
    REQUIRE(engine);

    const TrackHandle voice = engine->find_track("test.voice");
    REQUIRE(voice);
    CHECK_FALSE(engine->accepts_live_performance(voice));
    CHECK(engine->schedule().notes.empty());
    std::array<float, 128> left{}, right{};
    REQUIRE(engine->render(left.data(), right.data(), 128));
    CHECK(std::all_of(left.begin(), left.end(), [](float value) { return value == 0.0F; }));
    CHECK(std::all_of(right.begin(), right.end(), [](float value) { return value == 0.0F; }));

    const std::array<PerformanceEvent, 2> events{{
        {0, voice, 42, 1, PerformanceEventKind::noteOn, 2, 60, 1.0F, 0.0F},
        {64, voice, 42, 2, PerformanceEventKind::noteOff, 2, 60, 0.0F, 0.0F},
    }};
    REQUIRE(engine->render(left.data(), right.data(), 128, events));
    CHECK(std::all_of(left.begin(), left.end(), [](float value) { return value == 0.0F; }));
    CHECK(std::all_of(right.begin(), right.end(), [](float value) { return value == 0.0F; }));
    CHECK_FALSE(engine->has_live_performance_for_track(voice));
    const EngineTrackExecutionStats stats = engine->track_execution_stats(voice);
    CHECK(stats.deviceCalls == 0);
    CHECK(stats.clipReads == 0);
    CHECK(stats.dispatchedEvents == 0);
}

TEST_CASE("live pedal and panic release only live tokens, never same-channel arrangement voices") {
    EngineConfig config;
    config.maxFrames = 128;
    Note shortArrangement = makeNote("pedal.arrangement", MusicalTime{0, 1},
                                    MusicalTime{1, 4}, 48);
    shortArrangement.channel = 5;
    Project pedalProject = makeSynthProject(120.0, {shortArrangement});
    auto pedalEngine = Engine::compile(pedalProject, config);
    REQUIRE(pedalEngine);
    const TrackHandle pedalTrack = pedalEngine->find_track("test.voice");
    REQUIRE(pedalTrack);
    const std::array<PerformanceEvent, 3> pedalEvents{{
        {0, pedalTrack, 101, 1, PerformanceEventKind::noteOn, 5, 72, 0.9F, 0.0F},
        {16, pedalTrack, 101, 2, PerformanceEventKind::noteOff, 5, 72, 0.0F, 0.0F},
        {32, pedalTrack, 0, 3, PerformanceEventKind::sustain, 5, 0, 0.0F, 1.0F},
    }};
    constexpr std::size_t pedalFrames = 8'192;
    std::vector<Stereo> pedalOutput(pedalFrames);
    std::array<float, 128> left{}, right{};
    REQUIRE(pedalEngine->render(left.data(), right.data(), 128, pedalEvents));
    for (std::size_t index = 0; index < 128; ++index) pedalOutput[index] = {left[index], right[index]};
    for (std::size_t offset = 128; offset < pedalFrames; offset += 128) {
        REQUIRE(pedalEngine->render(left.data(), right.data(), 128));
        for (std::size_t index = 0; index < 128; ++index)
            pedalOutput[offset + index] = {left[index], right[index]};
    }
    CHECK(std::any_of(pedalOutput.begin(), pedalOutput.begin() + 128, [](Stereo sample) {
        return std::abs(sample.l) > 0.001F || std::abs(sample.r) > 0.001F;
    }));
    CHECK(std::all_of(pedalOutput.begin() + 6'100, pedalOutput.end(), [](Stereo sample) {
        return std::abs(sample.l) < 1.0e-8F && std::abs(sample.r) < 1.0e-8F;
    }));

    Note sustainedArrangement = makeNote("panic.arrangement", MusicalTime{0, 1},
                                         MusicalTime{8, 1}, 48);
    sustainedArrangement.channel = 5;
    Project panicProject = makeSynthProject(120.0, {sustainedArrangement});
    auto actual = Engine::compile(panicProject, config);
    auto arrangementOnly = Engine::compile(panicProject, config);
    REQUIRE(actual);
    REQUIRE(arrangementOnly);
    const TrackHandle actualTrack = actual->find_track("test.voice");
    REQUIRE(actualTrack);
    const std::array<PerformanceEvent, 3> heldLiveNote{{
        {0, actualTrack, 202, 1, PerformanceEventKind::noteOn, 5, 72, 0.9F, 0.0F},
        {32, actualTrack, 0, 2, PerformanceEventKind::sustain, 5, 0, 0.0F, 1.0F},
        {64, actualTrack, 202, 3, PerformanceEventKind::noteOff, 5, 72, 0.0F, 0.0F},
    }};
    std::array<float, 128> actualLeft{}, actualRight{}, expectedLeft{}, expectedRight{};
    REQUIRE(actual->render(actualLeft.data(), actualRight.data(), 128, heldLiveNote));
    REQUIRE(arrangementOnly->render(expectedLeft.data(), expectedRight.data(), 128));
    const PerformanceEvent panic{0, actualTrack, 0, 4,
        PerformanceEventKind::allNotesOff, 5, 0, 0.0F, 0.0F};
    REQUIRE(actual->render(actualLeft.data(), actualRight.data(), 128,
                           std::span<const PerformanceEvent>(&panic, 1)));
    REQUIRE(arrangementOnly->render(expectedLeft.data(), expectedRight.data(), 128));
    std::array<Stereo, 128> actualMix{}, expectedMix{};
    for (std::size_t index = 0; index < 128; ++index) {
        actualMix[index] = {actualLeft[index], actualRight[index]};
        expectedMix[index] = {expectedLeft[index], expectedRight[index]};
    }
    CHECK(residualRms(actualMix, expectedMix) < 1.0e-9);
    CHECK(std::any_of(expectedLeft.begin(), expectedLeft.end(), [](float value) {
        return std::abs(value) > 0.001F;
    }));
}

TEST_CASE("modular same-token cross-channel retrigger releases the replaced voice") {
    EngineConfig config;
    config.maxFrames = 128;
    auto engine = Engine::compile(makeModularProject(), config);
    REQUIRE(engine);
    const TrackHandle track = engine->find_track("test.voice");
    REQUIRE(track);
    const std::array<PerformanceEvent, 3> events{{
        {0, track, 990, 1, PerformanceEventKind::noteOn, 1, 60, 0.9F, 0.0F},
        {16, track, 990, 2, PerformanceEventKind::noteOn, 2, 60, 0.9F, 0.0F},
        {32, track, 990, 3, PerformanceEventKind::noteOff, 2, 60, 0.0F, 0.0F},
    }};
    std::array<float, 128> left{}, right{};
    REQUIRE(engine->render(left.data(), right.data(), 128, events));
    CHECK(std::any_of(left.begin(), left.end(), [](float value) { return std::abs(value) > 1.0e-4F; }));
    const auto tail = render(*engine, 12'000, config.maxFrames);
    CHECK(residualRms(std::span<const Stereo>(tail.data() + 10'000, 2'000),
                      std::vector<Stereo>(2'000)) < 1.0e-8);
}

TEST_CASE("modular token retriggers replace old channel voices and honor sustain reset") {
    EngineConfig config;
    config.maxFrames = 128;
    auto engine = Engine::compile(makeModularProject(), config);
    REQUIRE(engine);
    const TrackHandle track = engine->find_track("test.voice");
    REQUIRE(track);
    const std::array<PerformanceEvent, 6> events{{
        {0, track, 0, 1, PerformanceEventKind::sustain, 1, 0, 0.0F, 1.0F},
        {0, track, 991, 2, PerformanceEventKind::noteOn, 1, 60, 0.9F, 0.0F},
        {0, track, 992, 3, PerformanceEventKind::noteOn, 3, 72, 0.9F, 0.0F},
        {16, track, 991, 4, PerformanceEventKind::noteOn, 2, 60, 0.9F, 0.0F},
        {32, track, 991, 5, PerformanceEventKind::noteOff, 2, 60, 0.0F, 0.0F},
        {48, track, 0, 6, PerformanceEventKind::controlChange, 1, 0, 0.0F, 0.0F, 121},
    }};
    std::array<float, 128> left{}, right{};
    REQUIRE(engine->render(left.data(), right.data(), 128, events));
    CHECK(std::any_of(left.begin(), left.end(), [](float value) { return std::abs(value) > 1.0e-4F; }));

    const auto independentNote = render(*engine, 10'000, config.maxFrames);
    CHECK(residualRms(std::span<const Stereo>(independentNote.data() + 9'000, 1'000),
                      std::vector<Stereo>(1'000)) > 1.0e-4);
    const PerformanceEvent independentOff{0, track, 992, 7, PerformanceEventKind::noteOff,
                                          3, 72, 0.0F, 0.0F};
    REQUIRE(engine->render(left.data(), right.data(), 128,
                           std::span<const PerformanceEvent>(&independentOff, 1)));
    const auto tail = render(*engine, 12'000, config.maxFrames);
    CHECK(residualRms(std::span<const Stereo>(tail.data() + 10'000, 2'000),
                      std::vector<Stereo>(2'000)) < 1.0e-8);
    CHECK_FALSE(engine->has_live_performance_for_track(track));
}

TEST_CASE("internal CC121 control-bank restore preserves live modular sustain") {
    EngineConfig config;
    config.maxFrames = 128;
    auto engine = Engine::compile(makeModularProject(), config);
    REQUIRE(engine);
    const TrackHandle track = engine->find_track("test.voice");
    REQUIRE(track);
    PerformanceEvent internalReset{32, track, 0, 4, PerformanceEventKind::controlChange,
                                   1, 0, 0.0F, 0.0F, 121};
    internalReset.internalControlReset = true;
    const std::array<PerformanceEvent, 4> events{{
        {0, track, 0, 1, PerformanceEventKind::sustain, 1, 0, 0.0F, 1.0F},
        {0, track, 993, 2, PerformanceEventKind::noteOn, 1, 60, 0.9F, 0.0F},
        {16, track, 993, 3, PerformanceEventKind::noteOff, 1, 60, 0.0F, 0.0F},
        internalReset,
    }};
    std::array<float, 128> left{}, right{};
    REQUIRE(engine->render(left.data(), right.data(), 128, events));
    const auto held = render(*engine, 10'000, config.maxFrames);
    CHECK(residualRms(std::span<const Stereo>(held.data() + 9'000, 1'000),
                      std::vector<Stereo>(1'000)) > 1.0e-4);

    const PerformanceEvent externalReset{0, track, 0, 5,
        PerformanceEventKind::controlChange, 1, 0, 0.0F, 0.0F, 121};
    REQUIRE(engine->render(left.data(), right.data(), 128,
                           std::span<const PerformanceEvent>(&externalReset, 1)));
    const auto tail = render(*engine, 12'000, config.maxFrames);
    CHECK(residualRms(std::span<const Stereo>(tail.data() + 10'000, 2'000),
                      std::vector<Stereo>(2'000)) < 1.0e-8);
}

TEST_CASE("PDC restart control-bank restoration preserves held modular pedal state") {
    Project project = makeModularProject();
    project.tracks.front().deviceIds = {"test.limiter"};
    Device limiter;
    limiter.id = "test.limiter";
    limiter.kind = "limiter";
    limiter.parameters = {{"lookahead_frames", 16.0}};
    project.devices.push_back(std::move(limiter));
    EngineConfig config;
    config.maxFrames = 128;
    auto engine = Engine::compile(project, config);
    REQUIRE(engine);
    REQUIRE(engine->latency_frames() > 0);
    const TrackHandle track = engine->find_track("test.voice");
    REQUIRE(track);
    REQUIRE(engine->set_loop({0, 128, LoopMode::restartFromPreRoll}));
    const std::array<PerformanceEvent, 3> start{{
        {0, track, 0, 1, PerformanceEventKind::sustain, 6, 0, 0.0F, 1.0F},
        {0, track, 996, 2, PerformanceEventKind::noteOn, 6, 60, 0.9F, 0.0F},
        {64, track, 996, 3, PerformanceEventKind::noteOff, 6, 60, 0.0F, 0.0F},
    }};
    std::array<float, 128> left{}, right{};
    REQUIRE(engine->render(left.data(), right.data(), 128, start));
    const auto held = render(*engine, 10'000, config.maxFrames);
    CHECK(residualRms(std::span<const Stereo>(held.data() + 9'000, 1'000),
                      std::vector<Stereo>(1'000)) > 1.0e-4);

    const PerformanceEvent externalReset{0, track, 0, 4,
        PerformanceEventKind::controlChange, 6, 0, 0.0F, 0.0F, 121};
    REQUIRE(engine->render(left.data(), right.data(), 128,
                           std::span<const PerformanceEvent>(&externalReset, 1)));
    const auto tail = render(*engine, 12'000, config.maxFrames);
    CHECK(residualRms(std::span<const Stereo>(tail.data() + 10'000, 2'000),
                      std::vector<Stereo>(2'000)) < 1.0e-8);
}

TEST_CASE("same-channel token retrigger under sustain replaces pending records and keeps new note held") {
    EngineConfig config;
    config.maxFrames = 128;
    auto engine = Engine::compile(makeSynthProject(120.0, {}), config);
    REQUIRE(engine);
    const TrackHandle track = engine->find_track("test.voice");
    REQUIRE(track);
    const std::array<PerformanceEvent, 4> events{{
        {0, track, 994, 1, PerformanceEventKind::sustain, 4, 0, 0.0F, 1.0F},
        {0, track, 994, 2, PerformanceEventKind::noteOn, 4, 60, 0.9F, 0.0F},
        {16, track, 994, 3, PerformanceEventKind::noteOff, 4, 60, 0.0F, 0.0F},
        {32, track, 994, 4, PerformanceEventKind::noteOn, 4, 67, 0.9F, 0.0F},
    }};
    std::array<float, 128> left{}, right{};
    REQUIRE(engine->render(left.data(), right.data(), 128, events));
    const PerformanceEvent pedalUp{0, track, 0, 5, PerformanceEventKind::sustain,
                                   4, 0, 0.0F, 0.0F};
    REQUIRE(engine->render(left.data(), right.data(), 128,
                           std::span<const PerformanceEvent>(&pedalUp, 1)));
    const auto held = render(*engine, 1'024, config.maxFrames);
    CHECK(residualRms(held, std::vector<Stereo>(held.size())) > 1.0e-4);

    const PerformanceEvent noteOff{0, track, 994, 6, PerformanceEventKind::noteOff,
                                   4, 67, 0.0F, 0.0F};
    REQUIRE(engine->render(left.data(), right.data(), 128,
                           std::span<const PerformanceEvent>(&noteOff, 1)));
    const auto tail = render(*engine, 12'000, config.maxFrames);
    CHECK(residualRms(std::span<const Stereo>(tail.data() + 10'000, 2'000),
                      std::vector<Stereo>(2'000)) < 1.0e-8);
}

TEST_CASE("same-channel held token retriggers do not accumulate modular performance records") {
    EngineConfig config;
    config.maxFrames = 128;
    config.performanceEventCapacity = 64;
    auto engine = Engine::compile(makeModularProject(), config);
    REQUIRE(engine);
    const TrackHandle track = engine->find_track("test.voice");
    REQUIRE(track);
    std::array<PerformanceEvent, 64> repeated{};
    repeated[0] = {0, track, 0, 1, PerformanceEventKind::sustain, 5, 0, 0.0F, 1.0F};
    for (std::size_t i = 1; i < repeated.size(); ++i)
        repeated[i] = {0, track, 995, i + 1, PerformanceEventKind::noteOn,
                       5, 60, 0.9F, 0.0F};
    std::array<float, 128> left{}, right{};
    for (std::size_t block = 0; block < 66; ++block)
        REQUIRE(engine->render(left.data(), right.data(), 128, repeated));
    CHECK(engine->dropped_performance_starts() == 0);

    const PerformanceEvent noteOff{0, track, 995, 128, PerformanceEventKind::noteOff,
                                   5, 60, 0.0F, 0.0F};
    REQUIRE(engine->render(left.data(), right.data(), 128,
                           std::span<const PerformanceEvent>(&noteOff, 1)));
    const PerformanceEvent pedalUp{0, track, 0, 129, PerformanceEventKind::sustain,
                                   5, 0, 0.0F, 0.0F};
    REQUIRE(engine->render(left.data(), right.data(), 128,
                           std::span<const PerformanceEvent>(&pedalUp, 1)));
    const auto tail = render(*engine, 12'000, config.maxFrames);
    CHECK(residualRms(std::span<const Stereo>(tail.data() + 10'000, 2'000),
                      std::vector<Stereo>(2'000)) < 1.0e-8);
}

TEST_CASE("modular hard stop clears voices immediately instead of leaving release tails") {
    EngineConfig config;
    config.maxFrames = 128;
    auto engine = Engine::compile(makeModularProject(), config);
    REQUIRE(engine);
    const TrackHandle track = engine->find_track("test.voice");
    REQUIRE(track);
    const PerformanceEvent on{0, track, 992, 1, PerformanceEventKind::noteOn,
                              0, 60, 1.0F, 0.0F};
    std::array<float, 128> left{}, right{};
    REQUIRE(engine->render(left.data(), right.data(), 128,
                           std::span<const PerformanceEvent>(&on, 1)));
    CHECK(std::any_of(left.begin(), left.end(), [](float value) { return std::abs(value) > 1.0e-4F; }));
    engine->stop(false);
    REQUIRE(engine->render(left.data(), right.data(), 128));
    CHECK(std::all_of(left.begin(), left.end(), [](float value) { return value == 0.0F; }));
    CHECK(std::all_of(right.begin(), right.end(), [](float value) { return value == 0.0F; }));
}

TEST_CASE("carry-tail loop control latching survives ordinary and PDC wraps") {
    for (const bool withPdc : {false, true}) {
        EngineConfig config;
        config.maxFrames = 256;
        auto engine = Engine::compile(makeLoopTailControlProject(withPdc), config);
        REQUIRE(engine);
        if (withPdc) CHECK(engine->latency_frames() > 0);
        REQUIRE(engine->set_loop({24'000, 48'000, LoopMode::carryEffectTails}));
        const std::uint64_t wrapOutputFrame = 48'000ULL + engine->latency_frames();
        const auto samples = render(*engine, wrapOutputFrame + 128, config.maxFrames);
        const auto postWrap = std::span<const Stereo>(samples.data() + wrapOutputFrame, 128);
        const double tailLevel = residualRms(postWrap, std::vector<Stereo>(postWrap.size()));
        CHECK_MESSAGE(tailLevel > 1.0e-4, "carry-tail controls must be latched at loop wraps");
    }
}

TEST_CASE("live token overflow drops starts diagnostically but honors panic and recovers") {
    EngineConfig config;
    config.maxFrames = 128;
    config.performanceEventCapacity = 512;
    auto engine = Engine::compile(makeSynthProject(120.0, {}), config);
    REQUIRE(engine);
    const TrackHandle track = engine->find_track("test.voice");
    REQUIRE(track);
    std::vector<PerformanceEvent> batch;
    batch.reserve(257);
    std::uint64_t token = 1;
    std::uint64_t sequence = 1;
    std::array<float, 128> left{}, right{};
    for (std::size_t block = 0; block < 32; ++block) {
        batch.clear();
        if (block == 0)
            batch.push_back({0, track, 0, 0, PerformanceEventKind::sustain, 2, 0, 0.0F, 1.0F});
        for (std::size_t note = 0; note < 128; ++note) {
            const auto pitch = static_cast<std::uint8_t>(48U + note % 24U);
            batch.push_back({0, track, token, sequence++, PerformanceEventKind::noteOn,
                             2, pitch, 0.8F, 0.0F});
            batch.push_back({64, track, token, sequence++, PerformanceEventKind::noteOff,
                             2, pitch, 0.0F, 0.0F});
            ++token;
        }
        REQUIRE(engine->render(left.data(), right.data(), 128, batch));
    }
    CHECK(engine->dropped_performance_starts() == 0);

    const std::array<PerformanceEvent, 3> pressureAndPanic{{
        {0, track, 5'000, sequence++, PerformanceEventKind::noteOn, 2, 72, 0.8F, 0.0F},
        {64, track, 0, sequence++, PerformanceEventKind::allNotesOff, 2, 0, 0.0F, 0.0F},
        {64, track, 5'001, sequence++, PerformanceEventKind::noteOn, 2, 73, 0.8F, 0.0F},
    }};
    REQUIRE(engine->render(left.data(), right.data(), 128, pressureAndPanic));
    CHECK(engine->dropped_performance_starts() == 1);

    const std::array<PerformanceEvent, 2> recovered{{
        {0, track, 5'001, sequence++, PerformanceEventKind::noteOff, 2, 73, 0.0F, 0.0F},
        {0, track, 5'002, sequence++, PerformanceEventKind::noteOn, 2, 74, 0.8F, 0.0F},
    }};
    REQUIRE(engine->render(left.data(), right.data(), 128, recovered));
    CHECK(engine->dropped_performance_starts() == 1);
    CHECK(std::any_of(left.begin(), left.end(), [](float value) { return std::abs(value) > 0.001F; }));
}

TEST_CASE("dry and wet taps are stable and stop(true) continues output tails") {
    EngineConfig config;
    config.maxFrames = 256;
    const Project project = makeSynthProject(120.0,
        {makeNote("tap.note", MusicalTime{0, 1}, MusicalTime{8, 1}, 48)}, true);
    auto engine = Engine::compile(project, config);
    REQUIRE(engine);
    const TapHandle trackDry = engine->find_tap("test.voice/dry");
    const TapHandle trackWet = engine->find_tap("test.voice");
    const TapHandle reverbDry = engine->find_tap("test.reverb/dry");
    const TapHandle reverbWet = engine->find_tap("test.reverb");
    REQUIRE(trackDry);
    REQUIRE(trackWet);
    REQUIRE(reverbDry);
    REQUIRE(reverbWet);
    (void)render(*engine, 4'096, 256);
    const auto dry = engine->tap_buffer(trackDry);
    const auto wet = engine->tap_buffer(trackWet);
    const auto fxInput = engine->tap_buffer(reverbDry);
    const auto fxOutput = engine->tap_buffer(reverbWet);
    REQUIRE(dry.size() == 256);
    CHECK(residualRms(dry, fxInput) == 0.0);
    CHECK(residualRms(wet, fxOutput) == 0.0);
    CHECK(std::any_of(wet.begin(), wet.end(), [](Stereo value) {
        return std::abs(value.l) > 0.001F || std::abs(value.r) > 0.001F;
    }));

    const std::uint64_t stoppedTimeline = engine->frame_position();
    const std::uint64_t stoppedMonotonic = engine->monotonic_frame_position();
    engine->stop(true);
    const auto tail = render(*engine, 4'096, 256);
    CHECK(engine->frame_position() == stoppedTimeline);
    CHECK(engine->monotonic_frame_position() == stoppedMonotonic + 4'096);
    CHECK(std::any_of(tail.begin(), tail.end(), [](Stereo value) {
        return std::abs(value.l) > 0.0001F || std::abs(value.r) > 0.0001F;
    }));
}
TEST_CASE("audio clips resample from native rate while preserving nonzero source-frame offsets") {
    Project project = makeSynthProject(120.0, {});
    project.sampleRate = 44'100;
    Asset asset;
    asset.id = "offset.asset";
    asset.contentHash = "unit-test";
    asset.mediaType = "audio/wav";
    asset.uri = "memory:offset";
    asset.sampleRate = 24'000;
    asset.channels = 2;
    asset.frames = 8;
    project.assets.push_back(asset);
    Clip clip;
    clip.id = "offset.audio.clip";
    clip.trackId = "test.voice";
    clip.timebase = ClipTimebase::absolute;
    clip.assetId = asset.id;
    clip.sourceStartFrame = 2;
    clip.sourceEndFrame = 6;
    clip.absoluteFrameAnchor = 10;
    clip.absoluteDurationFrames = 8;
    project.clips.push_back(clip);

    std::array<Stereo, 8> samples{};
    for (std::size_t index = 0; index < samples.size(); ++index) {
        samples[index] = {static_cast<float>(index) * 0.1F, static_cast<float>(index) * 0.1F};
    }
    const std::array<AudioAssetView, 1> assets{{
        {asset.id, samples.data(), samples.size(), asset.sampleRate},
    }};
    EngineCompileOptions options;
    options.assets = assets;
    EngineConfig config;
    config.sampleRate = 48'000.0;
    config.maxFrames = 32;
    auto engine = Engine::compile(project, config, options);
    REQUIRE(engine);
    const auto audio = render(*engine, 21, 32);
    for (std::size_t index = 0; index < 11; ++index) CHECK(audio[index].l == 0.0F);
    const std::array<float, 8> expected{0.2F, 0.25F, 0.3F, 0.35F, 0.4F, 0.45F, 0.5F, 0.5F};
    for (std::size_t index = 0; index < expected.size(); ++index) {
        CHECK(audio[11 + index].l == doctest::Approx(expected[index]).epsilon(1e-6));
        CHECK(audio[11 + index].r == doctest::Approx(expected[index]).epsilon(1e-6));
    }
    CHECK(audio[19].l == 0.0F);
    CHECK(audio[20].l == 0.0F);
    CHECK(engine->sample_rate() == 48'000);
}
TEST_CASE("absolute audio clip project endpoints scale to output rate while source cuts stay native") {
    Project project = makeSynthProject(120.0, {});
    Asset asset;
    asset.id = "absolute.rate.asset";
    asset.contentHash = "unit-test";
    asset.mediaType = "audio/wav";
    asset.uri = "memory:absolute-rate";
    asset.sampleRate = 48'000;
    asset.channels = 2;
    asset.frames = 96'000;
    project.assets.push_back(asset);

    Clip clip;
    clip.id = "absolute.rate.clip";
    clip.trackId = "test.voice";
    clip.timebase = ClipTimebase::absolute;
    clip.assetId = asset.id;
    clip.sourceStartFrame = 48'000; // Native source frames; do not scale at render rate.
    clip.sourceEndFrame = 96'000;
    clip.absoluteFrameAnchor = 48'000; // One second in the 48 kHz project.
    clip.absoluteDurationFrames = 48'000;
    project.clips.push_back(clip);

    std::vector<Stereo> samples(static_cast<std::size_t>(asset.frames));
    for (std::size_t index = 0; index < samples.size(); ++index) {
        const float value = static_cast<float>(index) / static_cast<float>(asset.frames);
        samples[index] = {value, value};
    }
    const AudioAssetView assetView{asset.id, samples.data(), asset.frames, asset.sampleRate};
    EngineCompileOptions options;
    options.assets = std::span<const AudioAssetView>(&assetView, 1);
    struct RateCase { double rate; std::uint64_t start; std::uint64_t end; };
    const std::array<RateCase, 3> cases{{
        {44'100.0, 44'100, 88'200},
        {96'000.0, 96'000, 192'000},
        {48'000.0, 48'000, 96'000},
    }};
    for (const RateCase& rateCase : cases) {
        EngineConfig config;
        config.sampleRate = rateCase.rate;
        config.maxFrames = 512;
        std::string error;
        auto engine = Engine::compile(project, config, options, &error);
        INFO(error);
        REQUIRE(engine);
        const auto audio = render(*engine, rateCase.end + 1, config.maxFrames);
        CHECK(audio[rateCase.start - 1].l == 0.0F);
        CHECK(audio[rateCase.start - 1].r == 0.0F);
        CHECK(audio[rateCase.start].l == doctest::Approx(0.5F).epsilon(1e-6));
        CHECK(audio[rateCase.start].r == doctest::Approx(0.5F).epsilon(1e-6));
        CHECK(audio[rateCase.end - 1].l > 0.99F);
        CHECK(audio[rateCase.end - 1].r > 0.99F);
        CHECK(audio[rateCase.end].l == 0.0F);
        CHECK(audio[rateCase.end].r == 0.0F);
    }
}

TEST_CASE("absolute audio clip endpoint conversion preserves native source offset and loop boundary") {
    Project project = makeSynthProject(120.0, {});
    Asset asset;
    asset.id = "absolute.loop.asset";
    asset.contentHash = "unit-test";
    asset.mediaType = "audio/wav";
    asset.uri = "memory:absolute-loop";
    asset.sampleRate = 24'000;
    asset.channels = 2;
    asset.frames = 8;
    project.assets.push_back(asset);
    Clip clip;
    clip.id = "absolute.loop.clip";
    clip.trackId = "test.voice";
    clip.timebase = ClipTimebase::absolute;
    clip.assetId = asset.id;
    clip.sourceStartFrame = 2;
    clip.sourceEndFrame = 6;
    clip.absoluteFrameAnchor = 48'000;
    clip.absoluteDurationFrames = 16;
    clip.loop = true;
    project.clips.push_back(clip);
    const std::array<Stereo, 8> samples{{
        {}, {}, {0.2F, 0.2F}, {0.4F, 0.4F}, {0.6F, 0.6F},
        {0.8F, 0.8F}, {1.0F, 1.0F}, {1.0F, 1.0F},
    }};
    const AudioAssetView assetView{asset.id, samples.data(), samples.size(), asset.sampleRate};
    EngineCompileOptions options;
    options.assets = std::span<const AudioAssetView>(&assetView, 1);
    EngineConfig config;
    config.sampleRate = 96'000.0;
    config.maxFrames = 64;
    std::string error;
    auto engine = Engine::compile(project, config, options, &error);
    INFO(error);
    REQUIRE(engine);
    const std::uint64_t start = 96'000;
    const std::uint64_t end = 96'032;
    const auto audio = render(*engine, end + 1, config.maxFrames);
    CHECK(audio[start].l == doctest::Approx(0.2F).epsilon(1e-6));
    CHECK(audio[start + 1].l == doctest::Approx(0.25F).epsilon(1e-6));
    CHECK(audio[start + 16].l == doctest::Approx(0.2F).epsilon(1e-6));
    CHECK(audio[start + 31].l == doctest::Approx(0.35F).epsilon(1e-6));
    CHECK(audio[end].l == 0.0F);
    CHECK(audio[end].r == 0.0F);
}

TEST_CASE("absolute clip endpoint scaling rejects an unrepresentable render frame") {
    Project project = makeSynthProject(120.0, {});
    project.sampleRate = 8'000;
    Asset asset;
    asset.id = "absolute.overflow.asset";
    asset.contentHash = "unit-test";
    asset.mediaType = "audio/wav";
    asset.uri = "memory:absolute-overflow";
    asset.sampleRate = 8'000;
    asset.channels = 2;
    asset.frames = 8;
    project.assets.push_back(asset);
    Clip clip;
    clip.id = "absolute.overflow.clip";
    clip.trackId = "test.voice";
    clip.timebase = ClipTimebase::absolute;
    clip.assetId = asset.id;
    clip.sourceEndFrame = asset.frames;
    clip.absoluteFrameAnchor = std::numeric_limits<std::uint64_t>::max() / 2;
    clip.absoluteDurationFrames = 1;
    project.clips.push_back(clip);
    const std::array<Stereo, 8> samples{};
    const AudioAssetView assetView{asset.id, samples.data(), samples.size(), asset.sampleRate};
    EngineCompileOptions options;
    options.assets = std::span<const AudioAssetView>(&assetView, 1);
    EngineConfig config;
    config.sampleRate = 384'000.0;
    std::string error;
    const auto engine = Engine::compile(project, config, options, &error);
    CHECK_FALSE(engine);
    CHECK(error.find("absolute clip start frame cannot be represented") != std::string::npos);
    CHECK(error.find(clip.id) != std::string::npos);
}

TEST_CASE("Engine renders pinned synth v1 and v2 and rejects unsupported built-in algorithms") {
    Project version1 = makeSynthProject(120.0,
        {makeNote("version.note", MusicalTime{0, 1}, MusicalTime{4, 1}, 60)}, true);
    version1.patterns.front().notes.front().velocity = 0.5;
    Device* version1Synth = findDevice(version1, "test.synth");
    REQUIRE(version1Synth != nullptr);
    version1Synth->parameters["waveform"] = 2.0;
    version1Synth->parameters["mod_velocity_pitch_semitones"] = 24.0;
    EngineConfig config;
    config.maxFrames = 128;
    std::string error;
    auto legacy = Engine::compile(version1, config, {}, &error);
    INFO(error);
    REQUIRE(legacy);
    const auto legacyPcm = render(*legacy, 512, config.maxFrames);
    CHECK(std::any_of(legacyPcm.begin(), legacyPcm.end(), [](Stereo sample) {
        return std::abs(sample.l) > 0.001F || std::abs(sample.r) > 0.001F;
    }));

    Project version2 = version1;
    findDevice(version2, "test.synth")->algorithmVersion = 2;
    auto current = Engine::compile(version2, config, {}, &error);
    INFO(error);
    REQUIRE(current);
    const auto currentPcm = render(*current, 512, config.maxFrames);
    CHECK(std::any_of(currentPcm.begin(), currentPcm.end(), [](Stereo sample) {
        return std::abs(sample.l) > 0.001F || std::abs(sample.r) > 0.001F;
    }));
    CHECK(residualRms(legacyPcm, currentPcm) > 1.0e-3);

    Project unsupportedProject = version2;
    findDevice(unsupportedProject, "test.synth")->algorithmVersion = 999;
    findDevice(unsupportedProject, "test.reverb")->algorithmVersion = 999;
    const auto unsupported = Engine::compile(unsupportedProject, config, {}, &error);
    CHECK_FALSE(unsupported);
    CHECK(error.starts_with("unsupported_device_algorithm_version:"));
    CHECK(error.find("test.synth") != std::string::npos);
    CHECK(error.find("test.reverb") != std::string::npos);
    CHECK(error.find("requested=999") != std::string::npos);
    CHECK(error.find("supported=1 or 2") != std::string::npos);
    CHECK(error.find("supported=1") != std::string::npos);
    CHECK(error.find("upgrade/supply") != std::string::npos);
    CHECK(error.find("replace") != std::string::npos);
    CHECK(error.size() < 2'048);

    Project unknown = makeSynthProject(120.0, {});
    Device unknownDevice;
    unknownDevice.id = "test.unknown";
    unknownDevice.kind = "mystery_kind";
    unknownDevice.algorithmVersion = 999;
    unknown.tracks[1].deviceIds.push_back(unknownDevice.id);
    unknown.devices.push_back(unknownDevice);
    const auto unknownEngine = Engine::compile(unknown, config, {}, &error);
    CHECK_FALSE(unknownEngine);
    CHECK(error == "unsupported device kind 'mystery_kind' on device test.unknown");
}

TEST_CASE("Engine binds valid wavetable input and rejects a missing binding for synth v1 and v2") {
    constexpr std::size_t tableSize = 32;
    std::array<Stereo, tableSize> table{};
    for (std::size_t index = 0; index < table.size(); ++index) {
        const float sample = static_cast<float>(std::sin(
            2.0 * 3.14159265358979323846 * static_cast<double>(index) / table.size()));
        table[index] = {sample, sample};
    }
    Project source = makeSynthProject(120.0,
        {makeNote("wavetable.note", MusicalTime{0, 1}, MusicalTime{4, 1}, 60)});
    Device* synth = findDevice(source, "test.synth");
    REQUIRE(synth != nullptr);
    synth->parameters["waveform"] = 5.0;
    synth->parameters["wavetable_index"] = 0.0;
    synth->assetIds = {"engine.wavetable.asset"};
    source.assets.push_back({"engine.wavetable.asset", "wavetable-hash", "audio/wav",
                             "memory:wavetable", 48'000, 2, table.size(), {}});
    const AudioAssetView wavetable{"engine.wavetable.asset", table.data(), table.size(), 48'000};
    const std::array<AudioAssetView, 1> assets{wavetable};
    const std::array<std::uint32_t, 2> versions{1, 2};
    EngineConfig config;
    config.maxFrames = 128;
    for (const std::uint32_t version : versions) {
        Project project = source;
        findDevice(project, "test.synth")->algorithmVersion = version;
        std::string error;
        CHECK(Engine::compile(project, config, {}, &error) == nullptr);
        CHECK(error.find("synth wavetable has no decoded asset view") != std::string::npos);

        EngineCompileOptions options;
        options.assets = assets;
        auto bound = Engine::compile(project, config, options, &error);
        REQUIRE_MESSAGE(bound != nullptr, error);
        const auto pcm = render(*bound, 512, config.maxFrames);
        CHECK(std::any_of(pcm.begin(), pcm.end(), [](Stereo sample) {
            return std::abs(sample.l) > 0.001F || std::abs(sample.r) > 0.001F;
        }));
    }
}

TEST_CASE("unsupported algorithm diagnostics remain bounded valid UTF-8 for long device IDs") {
    Project project = makeSynthProject(120.0, {});
    std::string longId = "x";
    for (int index = 0; index < 40; ++index) longId += "音";
    project.devices[0].id = longId;
    project.devices[0].algorithmVersion = 999;
    project.tracks[1].deviceIds[0] = longId;
    std::string error;
    const auto engine = Engine::compile(project, {}, {}, &error);
    CHECK_FALSE(engine);
    CHECK(error.starts_with("unsupported_device_algorithm_version:"));
    CHECK(error.find("requested=999 supported=1 or 2") != std::string::npos);
    CHECK(error.size() < 2'048);
    CHECK_NOTHROW(nlohmann::json(error).dump());
}

TEST_CASE("live-performance query ignores arrangement voices and retains released live tails") {
    Project project = makeSynthProject(120.0,
        {makeNote("query.arrangement.note", MusicalTime{0, 1}, MusicalTime{8, 1}, 60)});
    findDevice(project, "test.synth")->parameters["release_ms"] = 20.0;
    EngineConfig config;
    config.maxFrames = 64;
    auto engine = Engine::compile(project, config);
    REQUIRE(engine);
    const TrackHandle track = engine->find_track("test.voice");
    REQUIRE(track);
    CHECK_FALSE(engine->has_live_performance_for_track({}));
    CHECK_FALSE(engine->has_live_performance_for_track(TrackHandle{999}));

    std::array<float, 64> left{}, right{};
    REQUIRE(engine->render(left.data(), right.data(), 1)); // start the low-bit arrangement note
    CHECK_FALSE(engine->has_live_performance_for_track(track));

    PerformanceEvent on;
    on.track = track;
    on.token = 101;
    on.kind = PerformanceEventKind::noteOn;
    on.pitch = 72;
    on.velocity = 1.0F;
    REQUIRE(engine->render(left.data(), right.data(), 1,
                           std::span<const PerformanceEvent>(&on, 1)));
    CHECK(engine->has_live_performance_for_track(track));

    PerformanceEvent off = on;
    off.kind = PerformanceEventKind::noteOff;
    off.velocity = 0.0F;
    REQUIRE(engine->render(left.data(), right.data(), 1,
                           std::span<const PerformanceEvent>(&off, 1)));
    CHECK(engine->has_live_performance_for_track(track)); // high-bit release envelope is still active
    (void)render(*engine, 2'000, config.maxFrames);
    CHECK_FALSE(engine->has_live_performance_for_track(track));
    REQUIRE_FALSE(engine->schedule().notes.empty());
    CHECK(engine->frame_position() < engine->schedule().notes.front().endFrame);
}

TEST_CASE("live performance voice transfer rejects a synth polarity algorithm mismatch") {
    Project version1 = makeSynthProject(120.0, {});
    Project version2 = version1;
    findDevice(version1, "test.synth")->algorithmVersion = 1;
    findDevice(version2, "test.synth")->algorithmVersion = 2;
    EngineConfig config;
    config.maxFrames = 16;
    auto source = Engine::compile(version1, config);
    auto candidate = Engine::compile(version2, config);
    REQUIRE(source);
    REQUIRE(candidate);
    const TrackHandle sourceTrack = source->find_track("test.voice");
    REQUIRE(sourceTrack);
    PerformanceEvent on;
    on.track = sourceTrack;
    on.token = 201;
    on.kind = PerformanceEventKind::noteOn;
    on.pitch = 60;
    on.velocity = 1.0F;
    std::array<float, 16> left{}, right{};
    REQUIRE(source->render(left.data(), right.data(), 1,
                           std::span<const PerformanceEvent>(&on, 1)));
    const EnginePerformanceStateMetadata metadata = source->performance_state_metadata();
    REQUIRE(candidate->prepare_live_performance_state_transfer_from(metadata));
    CHECK_FALSE(candidate->can_apply_live_performance_state_transfer_from(*source));
    CHECK_FALSE(candidate->apply_live_performance_state_transfer_from(*source));
    CHECK_FALSE(candidate->has_live_performance_for_track(candidate->find_track("test.voice")));
}

TEST_CASE("live performance transfer drops voices for tracks disabled in the candidate") {
    Project sourceProject = makeSynthProject(120.0, {});
    Project candidateProject = sourceProject;
    candidateProject.tracks[1].enabled = false;
    EngineConfig config;
    config.maxFrames = 64;
    auto source = Engine::compile(sourceProject, config);
    auto candidate = Engine::compile(candidateProject, config);
    REQUIRE(source);
    REQUIRE(candidate);
    const TrackHandle sourceTrack = source->find_track("test.voice");
    const TrackHandle candidateTrack = candidate->find_track("test.voice");
    REQUIRE(sourceTrack);
    REQUIRE(candidateTrack);
    CHECK_FALSE(candidate->accepts_live_performance(candidateTrack));

    const PerformanceEvent noteOn{
        0, sourceTrack, 901, 1, PerformanceEventKind::noteOn, 0, 60, 1.0F, 0.0F};
    std::array<float, 64> left{}, right{};
    REQUIRE(source->render(left.data(), right.data(), 1,
                           std::span<const PerformanceEvent>(&noteOn, 1)));
    REQUIRE(source->has_live_performance_for_track(sourceTrack));
    REQUIRE(candidate->prepare_live_performance_state_transfer_from(
        source->performance_state_metadata()));
    CHECK(candidate->can_apply_live_performance_state_transfer_from(*source));
    CHECK(candidate->apply_live_performance_state_transfer_from(*source));
    CHECK_FALSE(candidate->has_live_performance_for_track(candidateTrack));
    REQUIRE(source->release_live_performance_for_track(sourceTrack));

    REQUIRE(candidate->render(left.data(), right.data(), 64));
    CHECK(std::all_of(left.begin(), left.end(), [](float value) { return value == 0.0F; }));
    CHECK(std::all_of(right.begin(), right.end(), [](float value) { return value == 0.0F; }));
}

TEST_CASE("live performance transfer preserves polyphonic voice sustain and retries across unrelated mono topology") {
    Project sourceProject = makeSynthProject(120.0, {});
    Track sourceMonoTrack;
    sourceMonoTrack.id = "source.mono.track";
    sourceMonoTrack.kind = TrackKind::instrument;
    sourceMonoTrack.order = 1;
    sourceMonoTrack.outputId = "test.master";
    sourceMonoTrack.deviceIds = {"source.mono.synth"};
    sourceProject.tracks.push_back(sourceMonoTrack);
    Device sourceMono = makeSynth("source.mono.synth", 9876);
    sourceMono.parameters["play_mode"] = 1.0;
    sourceProject.devices.push_back(sourceMono);

    // The unrelated monophonic node is replaced, not transferred, in the candidate.
    Project candidateProject = makeSynthProject(120.0, {});
    Track candidateMonoTrack;
    candidateMonoTrack.id = "candidate.mono.track";
    candidateMonoTrack.kind = TrackKind::instrument;
    candidateMonoTrack.order = 1;
    candidateMonoTrack.outputId = "test.master";
    candidateMonoTrack.deviceIds = {"candidate.mono.synth"};
    candidateProject.tracks.push_back(candidateMonoTrack);
    Device candidateMono = makeSynth("candidate.mono.synth", 2468);
    candidateMono.parameters["play_mode"] = 1.0;
    candidateProject.devices.push_back(candidateMono);

    EngineConfig config;
    config.maxFrames = 64;
    auto source = Engine::compile(sourceProject, config);
    REQUIRE(source);
    const EnginePerformanceStateMetadata sourceMetadata = source->performance_state_metadata();
    CHECK(sourceMetadata.graphIdentity != 0);
    CHECK(sourceMetadata.trackIds.size() == sourceProject.tracks.size());
    CHECK(sourceMetadata.trackKinds.size() == sourceMetadata.trackIds.size());

    // With no live state, an unrelated idle mono instrument does not block adoption.
    auto idleCandidate = Engine::compile(candidateProject, config);
    REQUIRE(idleCandidate);
    REQUIRE(idleCandidate->prepare_live_performance_state_transfer_from(sourceMetadata));
    CHECK(idleCandidate->can_apply_live_performance_state_transfer_from(*source));
    CHECK(idleCandidate->apply_live_performance_state_transfer_from(*source));
    CHECK(idleCandidate->can_apply_live_performance_state_transfer_from(*source));
    CHECK(idleCandidate->apply_live_performance_state_transfer_from(*source)); // same-frame retry

    auto candidate = Engine::compile(candidateProject, config);
    REQUIRE(candidate);
    REQUIRE(candidate->seek(64));
    REQUIRE(candidate->prepare_live_performance_state_transfer_from(sourceMetadata));
    const TrackHandle sourceTrack = source->find_track("test.voice");
    const TrackHandle candidateTrack = candidate->find_track("test.voice");
    REQUIRE(sourceTrack);
    REQUIRE(candidateTrack);

    const std::array<PerformanceEvent, 2> startEvents{{
        {0, sourceTrack, 0, 0, PerformanceEventKind::sustain, 3, 0, 0.0F, 1.0F},
        {0, sourceTrack, 77, 1, PerformanceEventKind::noteOn, 3, 60, 0.9F, 0.0F},
    }};
    std::array<float, 64> left{}, right{};
    REQUIRE(source->render(left.data(), right.data(), 32, startEvents));
    const PerformanceEvent noteOff{
        0, sourceTrack, 77, 2, PerformanceEventKind::noteOff, 3, 60, 0.0F, 0.0F};
    REQUIRE(source->render(left.data(), right.data(), 32,
                           std::span<const PerformanceEvent>(&noteOff, 1)));
    CHECK(source->frame_position() == 64);

    const std::uint64_t candidateTimeline = candidate->frame_position();
    const std::uint64_t candidateMonotonic = candidate->monotonic_frame_position();
    REQUIRE(candidate->can_apply_live_performance_state_transfer_from(*source));
    REQUIRE(candidate->apply_live_performance_state_transfer_from(*source));
    CHECK(candidate->frame_position() == candidateTimeline);
    CHECK(candidate->monotonic_frame_position() == candidateMonotonic);
    CHECK(candidate->apply_live_performance_state_transfer_from(*source)); // must not duplicate

    std::array<float, 64> sourceLeft{}, sourceRight{}, candidateLeft{}, candidateRight{};
    REQUIRE(source->render(sourceLeft.data(), sourceRight.data(), 64));
    REQUIRE(candidate->render(candidateLeft.data(), candidateRight.data(), 64));
    for (std::size_t index = 0; index < sourceLeft.size(); ++index) {
        CHECK(candidateLeft[index] == doctest::Approx(sourceLeft[index]).epsilon(1.0e-7));
        CHECK(candidateRight[index] == doctest::Approx(sourceRight[index]).epsilon(1.0e-7));
    }
    CHECK_FALSE(candidate->can_apply_live_performance_state_transfer_from(*source));
    CHECK_FALSE(candidate->apply_live_performance_state_transfer_from(*source));

    const PerformanceEvent sourcePedalUp{
        0, sourceTrack, 0, 3, PerformanceEventKind::sustain, 3, 0, 0.0F, 0.0F};
    const PerformanceEvent candidatePedalUp{
        0, candidateTrack, 0, 3, PerformanceEventKind::sustain, 3, 0, 0.0F, 0.0F};
    REQUIRE(source->render(sourceLeft.data(), sourceRight.data(), 64,
                           std::span<const PerformanceEvent>(&sourcePedalUp, 1)));
    REQUIRE(candidate->render(candidateLeft.data(), candidateRight.data(), 64,
                              std::span<const PerformanceEvent>(&candidatePedalUp, 1)));
    for (std::size_t index = 0; index < sourceLeft.size(); ++index) {
        CHECK(candidateLeft[index] == doctest::Approx(sourceLeft[index]).epsilon(1.0e-7));
        CHECK(candidateRight[index] == doctest::Approx(sourceRight[index]).epsilon(1.0e-7));
    }
}

TEST_CASE("isolated live Synth voices copy matching track-local Envelope and Filter state") {
    Project sourceProject = makeSmallFxTransferProject();
    Project candidateProject = sourceProject;
    Track unrelatedTrack;
    unrelatedTrack.id = "unrelated.silent.track";
    unrelatedTrack.kind = TrackKind::instrument;
    unrelatedTrack.order = 2;
    unrelatedTrack.outputId = "test.master";
    unrelatedTrack.deviceIds = {"unrelated.silent.synth"};
    candidateProject.tracks.push_back(unrelatedTrack);
    candidateProject.devices.push_back(makeSynth("unrelated.silent.synth", 8791));

    EngineConfig config;
    config.maxFrames = 64;
    auto source = Engine::compile(sourceProject, config);
    auto candidate = Engine::compile(candidateProject, config);
    REQUIRE(source);
    REQUIRE(candidate);
    const EnginePerformanceStateMetadata metadata = source->performance_state_metadata();
    REQUIRE(candidate->seek(64));
    REQUIRE(candidate->prepare_live_performance_state_transfer_from(metadata));
    const TrackHandle sourceTrack = source->find_track("test.voice");
    REQUIRE(sourceTrack);
    const PerformanceEvent noteOn{
        0, sourceTrack, 341, 0, PerformanceEventKind::noteOn, 0, 60, 0.9F, 0.0F};
    std::array<float, 64> sourceLeft{}, sourceRight{}, candidateLeft{}, candidateRight{};
    REQUIRE(source->render(sourceLeft.data(), sourceRight.data(), 64,
                           std::span<const PerformanceEvent>(&noteOn, 1)));
    CHECK(source->frame_position() == 64);
    REQUIRE(candidate->can_apply_live_performance_state_transfer_from(*source));
    REQUIRE(candidate->apply_live_performance_state_transfer_from(*source));
    CHECK(candidate->frame_position() == 64);

    REQUIRE(source->render(sourceLeft.data(), sourceRight.data(), 64));
    REQUIRE(candidate->render(candidateLeft.data(), candidateRight.data(), 64));
    for (std::size_t index = 0; index < sourceLeft.size(); ++index) {
        CHECK(candidateLeft[index] == doctest::Approx(sourceLeft[index]).epsilon(1.0e-5));
        CHECK(candidateRight[index] == doctest::Approx(sourceRight[index]).epsilon(1.0e-5));
    }
}

TEST_CASE("small-FX state copy preserves candidate Filter control values") {
    Project project = makeSmallFxTransferProject();
    EngineConfig config;
    config.maxFrames = 64;
    auto source = Engine::compile(project, config);
    auto candidate = Engine::compile(project, config);
    REQUIRE(source);
    REQUIRE(candidate);
    const EnginePerformanceStateMetadata metadata = source->performance_state_metadata();
    REQUIRE(candidate->seek(64));
    REQUIRE(candidate->prepare_live_performance_state_transfer_from(metadata));
    const ParameterHandle cutoff = candidate->find_parameter("test.filter", "cutoff");
    REQUIRE(cutoff);
    REQUIRE(candidate->enqueue_base_parameter(cutoff, 0, 5'000.0));

    const TrackHandle sourceTrack = source->find_track("test.voice");
    REQUIRE(sourceTrack);
    const PerformanceEvent noteOn{
        0, sourceTrack, 343, 0, PerformanceEventKind::noteOn, 0, 60, 0.9F, 0.0F};
    std::array<float, 64> left{}, right{};
    REQUIRE(source->render(left.data(), right.data(), 64,
                           std::span<const PerformanceEvent>(&noteOn, 1)));
    REQUIRE(source->render(left.data(), right.data(), 1));
    REQUIRE(candidate->render(left.data(), right.data(), 1));
    CHECK(source->frame_position() == candidate->frame_position());

    REQUIRE(candidate->can_apply_live_performance_state_transfer_from(*source));
    REQUIRE(candidate->apply_live_performance_state_transfer_from(*source));
    CHECK(candidate->parameter_base_value(cutoff) == doctest::Approx(5'000.0));
    CHECK(candidate->parameter_target(cutoff) == doctest::Approx(5'000.0));
}

TEST_CASE("live small-FX transfer rejects changed filter config or unproven chain input") {
    Project sourceProject = makeSmallFxTransferProject();
    EngineConfig config;
    config.maxFrames = 64;
    auto source = Engine::compile(sourceProject, config);
    REQUIRE(source);
    const EnginePerformanceStateMetadata metadata = source->performance_state_metadata();
    const TrackHandle sourceTrack = source->find_track("test.voice");
    REQUIRE(sourceTrack);
    const PerformanceEvent noteOn{
        0, sourceTrack, 342, 0, PerformanceEventKind::noteOn, 0, 60, 0.9F, 0.0F};
    std::array<float, 64> left{}, right{};
    REQUIRE(source->render(left.data(), right.data(), 64,
                           std::span<const PerformanceEvent>(&noteOn, 1)));

    Project changedFilter = sourceProject;
    for (Device& device : changedFilter.devices)
        if (device.id == "test.filter") device.parameters["cutoff"] = 5'000.0;
    Project changedInput = sourceProject;
    Track inputTrack;
    inputTrack.id = "incoming.track";
    inputTrack.kind = TrackKind::instrument;
    inputTrack.order = 1;
    inputTrack.outputId = "test.master";
    inputTrack.deviceIds = {"incoming.synth"};
    changedInput.tracks.push_back(inputTrack);
    changedInput.devices.push_back(makeSynth("incoming.synth", 9911));
    for (Device& device : changedInput.devices)
        if (device.id == "test.filter") device.sidechainTrackId = inputTrack.id;

    for (const Project* candidateProject : {&changedFilter, &changedInput}) {
        auto candidate = Engine::compile(*candidateProject, config);
        REQUIRE(candidate);
        REQUIRE(candidate->seek(64));
        REQUIRE(candidate->prepare_live_performance_state_transfer_from(metadata));
        const std::uint64_t timelineBefore = candidate->frame_position();
        CHECK_FALSE(candidate->can_apply_live_performance_state_transfer_from(*source));
        CHECK_FALSE(candidate->apply_live_performance_state_transfer_from(*source));
        CHECK(candidate->frame_position() == timelineBefore);
    }
}

TEST_CASE("live transfer defers held mono and legato voices, then adopts after release") {
    for (const double playMode : {1.0, 2.0}) {
        Project project = makeSynthProject(120.0, {});
        project.devices.front().parameters["play_mode"] = playMode;
        EngineConfig config;
        config.maxFrames = 16;
        auto source = Engine::compile(project, config);
        auto candidate = Engine::compile(project, config);
        auto baseline = Engine::compile(project, config);
        REQUIRE(source);
        REQUIRE(candidate);
        REQUIRE(baseline);
        const EnginePerformanceStateMetadata metadata = source->performance_state_metadata();
        REQUIRE(candidate->seek(16));
        REQUIRE(baseline->seek(16));
        REQUIRE(candidate->prepare_live_performance_state_transfer_from(metadata));
        const TrackHandle sourceTrack = source->find_track("test.voice");
        REQUIRE(sourceTrack);
        const PerformanceEvent noteOn{
            0, sourceTrack, 123, 0, PerformanceEventKind::noteOn, 0, 60, 0.9F, 0.0F};
        std::array<float, 16> sourceLeft{}, sourceRight{}, candidateLeft{}, candidateRight{};
        REQUIRE(source->render(sourceLeft.data(), sourceRight.data(), 16,
                               std::span<const PerformanceEvent>(&noteOn, 1)));

        const std::uint64_t timelineBefore = candidate->frame_position();
        const std::uint64_t monotonicBefore = candidate->monotonic_frame_position();
        CHECK_FALSE(candidate->can_apply_live_performance_state_transfer_from(*source));
        CHECK_FALSE(candidate->apply_live_performance_state_transfer_from(*source));
        CHECK(candidate->frame_position() == timelineBefore);
        CHECK(candidate->monotonic_frame_position() == monotonicBefore);
        REQUIRE(candidate->render(candidateLeft.data(), candidateRight.data(), 16));
        REQUIRE(baseline->render(sourceLeft.data(), sourceRight.data(), 16));
        for (std::size_t index = 0; index < candidateLeft.size(); ++index) {
            CHECK(candidateLeft[index] == sourceLeft[index]);
            CHECK(candidateRight[index] == sourceRight[index]);
        }

        const PerformanceEvent noteOff{
            0, sourceTrack, 123, 1, PerformanceEventKind::noteOff, 0, 60, 0.0F, 0.0F};
        REQUIRE(source->render(sourceLeft.data(), sourceRight.data(), 1,
                               std::span<const PerformanceEvent>(&noteOff, 1)));
        CHECK(candidate->can_apply_live_performance_state_transfer_from(*source));
        CHECK(candidate->apply_live_performance_state_transfer_from(*source));
    }
}

TEST_CASE("track-scoped live release preserves arrangement voices and unrelated track sustain") {
    Project project = makeSynthProject(120.0,
        {makeNote("release.arrangement", MusicalTime{0, 1}, MusicalTime{8, 1}, 60)});
    Track otherTrack;
    otherTrack.id = "other.live.track";
    otherTrack.kind = TrackKind::instrument;
    otherTrack.order = 1;
    otherTrack.outputId = "test.master";
    otherTrack.deviceIds = {"other.live.synth"};
    project.tracks.push_back(otherTrack);
    project.devices.push_back(makeSynth("other.live.synth", 2468));

    constexpr std::array<std::string_view, 3> probeIds{
        "test.synth/voice/0/out", "test.synth/voice/1/out", "other.live.synth/voice/0/out"};
    EngineCompileOptions options;
    options.probeSources = probeIds;
    EngineConfig config;
    config.maxFrames = 16;
    auto engine = Engine::compile(project, config, options);
    REQUIRE(engine);
    std::array<ProbeHandle, probeIds.size()> handles{};
    for (std::size_t index = 0; index < probeIds.size(); ++index) {
        handles[index] = engine->find_probe(probeIds[index]);
        REQUIRE(handles[index]);
        REQUIRE(engine->subscribe_probe(handles[index]));
    }
    const TrackHandle testTrack = engine->find_track("test.voice");
    const TrackHandle other = engine->find_track(otherTrack.id);
    REQUIRE(testTrack);
    REQUIRE(other);

    const std::array<PerformanceEvent, 4> startEvents{{
        {0, testTrack, 0, 0, PerformanceEventKind::sustain, 1, 0, 0.0F, 1.0F},
        {0, other, 0, 1, PerformanceEventKind::sustain, 2, 0, 0.0F, 1.0F},
        {0, testTrack, 101, 2, PerformanceEventKind::noteOn, 1, 64, 0.9F, 0.0F},
        {0, other, 202, 3, PerformanceEventKind::noteOn, 2, 67, 0.8F, 0.0F},
    }};
    std::array<float, 16> left{}, right{};
    REQUIRE(engine->render(left.data(), right.data(), 16, startEvents));
    constexpr std::uint64_t kLiveTokenBit = 1ULL << 63U;
    auto samples = [&](std::size_t index) { return engine->probe_buffer(handles[index]).samples.back(); };
    CHECK(samples(0).active);
    CHECK((samples(0).voiceToken & kLiveTokenBit) == 0);
    CHECK(samples(1).active);
    CHECK((samples(1).voiceToken & kLiveTokenBit) != 0);
    CHECK(samples(2).active);
    CHECK((samples(2).voiceToken & kLiveTokenBit) != 0);

    const PerformanceEvent testNoteOff{
        0, testTrack, 101, 4, PerformanceEventKind::noteOff, 1, 64, 0.0F, 0.0F};
    REQUIRE(engine->render(left.data(), right.data(), 16,
                           std::span<const PerformanceEvent>(&testNoteOff, 1)));
    CHECK(samples(1).active); // held by this track's sustain
    const std::uint64_t timelineBefore = engine->frame_position();
    const std::uint64_t monotonicBefore = engine->monotonic_frame_position();
    REQUIRE(engine->release_live_performance_for_track(testTrack));
    CHECK(engine->frame_position() == timelineBefore);
    CHECK(engine->monotonic_frame_position() == monotonicBefore);
    CHECK_FALSE(engine->release_live_performance_for_track(TrackHandle{}));

    REQUIRE(engine->render(left.data(), right.data(), 16));
    CHECK(samples(0).active); // arrangement token remains
    CHECK((samples(0).voiceToken & kLiveTokenBit) == 0);
    CHECK_FALSE(samples(1).active); // only the selected track's live voice was released
    CHECK(samples(2).active);
    CHECK((samples(2).voiceToken & kLiveTokenBit) != 0);

    const PerformanceEvent otherNoteOff{
        0, other, 202, 5, PerformanceEventKind::noteOff, 2, 67, 0.0F, 0.0F};
    REQUIRE(engine->render(left.data(), right.data(), 1,
                           std::span<const PerformanceEvent>(&otherNoteOff, 1)));
    CHECK(samples(2).active); // the other track's sustain was not lifted
    const PerformanceEvent otherPedalUp{
        0, other, 0, 6, PerformanceEventKind::sustain, 2, 0, 0.0F, 0.0F};
    REQUIRE(engine->render(left.data(), right.data(), 1,
                           std::span<const PerformanceEvent>(&otherPedalUp, 1)));
    CHECK_FALSE(samples(2).active);
    CHECK(samples(0).active);
}

TEST_CASE("scheduled sampler ignores note-expression events and preserves independent pad bus output") {
    Project project;
    project.id = "engine.test.sampler.expression";
    project.name = "scheduled sampler expression routing";
    project.sampleRate = 48'000;
    project.tempoMap = {{MusicalTime{0, 1}, 120.0, {}}};
    Track master;
    master.id = "sampler.master";
    master.kind = TrackKind::master;
    master.order = 100;
    Track instrument;
    instrument.id = "sampler.instrument";
    instrument.kind = TrackKind::instrument;
    instrument.order = 0;
    instrument.outputId = master.id;
    instrument.deviceIds = {"sampler.device"};
    Track bus;
    bus.id = "sampler.bus";
    bus.kind = TrackKind::bus;
    bus.order = 1;
    bus.outputId = master.id;
    project.tracks = {master, instrument, bus};

    Asset asset;
    asset.id = "sampler.asset";
    asset.contentHash = "unit-test";
    asset.mediaType = "audio/wav";
    asset.uri = "memory:sampler-expression";
    asset.sampleRate = 48'000;
    asset.channels = 2;
    asset.frames = 128;
    project.assets.push_back(asset);

    Device sampler;
    sampler.id = "sampler.device";
    sampler.kind = "sampler";
    sampler.assetIds = {asset.id};
    SamplePad pad;
    pad.id = "sampler.pad";
    pad.key = 36;
    pad.assetId = asset.id;
    pad.startFrame = 0;
    pad.endFrame = 128;
    pad.rootKey = 36;
    pad.loop = true;
    pad.loopStartFrame = 0;
    pad.loopEndFrame = 128;
    pad.outputTrackId = bus.id;
    sampler.pads.push_back(pad);
    project.devices.push_back(sampler);

    Pattern pattern;
    pattern.id = "sampler.pattern";
    pattern.loopDuration = MusicalTime{4, 1};
    Note note = makeNote("sampler.note", MusicalTime{0, 1}, MusicalTime{2, 1}, 36);
    note.pressureExpression.push_back({MusicalTime{1, 6'000}, 0.8, {}});
    note.timbreExpression.push_back({MusicalTime{2, 6'000}, 0.6, {}});
    pattern.notes.push_back(note);
    project.patterns.push_back(pattern);
    Clip clip;
    clip.id = "sampler.clip";
    clip.trackId = instrument.id;
    clip.start = MusicalTime{0, 1};
    clip.length = MusicalTime{4, 1};
    clip.patternId = pattern.id;
    project.clips.push_back(clip);

    std::array<Stereo, 128> samples{};
    samples.fill({0.4F, 0.4F});
    const AudioAssetView assetView{asset.id, samples.data(), samples.size(), asset.sampleRate};
    EngineCompileOptions options;
    options.assets = std::span<const AudioAssetView>(&assetView, 1);
    EngineConfig config;
    config.maxFrames = 128;
    std::string error;
    auto engine = Engine::compile(project, config, options, &error);
    REQUIRE_MESSAGE(engine != nullptr, error);
    const TapHandle busTap = engine->find_tap(bus.id);
    REQUIRE(busTap);
    std::array<float, 128> left{}, right{};
    REQUIRE(engine->render(left.data(), right.data(), 128));
    const auto routed = engine->tap_buffer(busTap);
    REQUIRE(routed.size() == 128);
    CHECK(std::abs(routed[0].l) > 0.2F);
    CHECK(std::abs(routed[16].l) > 0.2F);
    CHECK(routed[16].l == doctest::Approx(routed[100].l).epsilon(1e-6));
    CHECK(routed[16].r == doctest::Approx(routed[100].r).epsilon(1e-6));
    CHECK(engine->frame_position() == 128);
}

TEST_CASE("sparse P1 synth preset retains P0 phase and bank-2 audio") {
    EngineConfig config;
    config.maxFrames = 256;
    auto engine = Engine::compile(makeLegacySparseSynthProject(), config);
    REQUIRE(engine);
    constexpr std::uint64_t frames = 384'000;
    const auto audio = render(*engine, frames, config.maxFrames);
    double peak = 0.0;
    long double energy = 0.0L;
    for (const Stereo sample : audio) {
        peak = std::max(peak, static_cast<double>(
            std::max(std::abs(sample.l), std::abs(sample.r))));
        energy += static_cast<long double>(sample.l) * sample.l +
                  static_cast<long double>(sample.r) * sample.r;
    }
    const double rms = std::sqrt(static_cast<double>(energy /
        (2.0L * static_cast<long double>(frames))));
    CHECK(peak == doctest::Approx(0.681067).epsilon(1.0e-5));
    CHECK(rms == doctest::Approx(0.214809).epsilon(1.0e-5));
}
TEST_CASE("legacy sparse P1 noise voice preserves P0 chained seed PCM") {
    Project project = makeLegacySparseSynthProject();
    project.devices.front().parameters["waveform"] = 4.0;
    project.devices.front().parameters["oscillator2_level"] = 0.0;
    EngineConfig config;
    config.maxFrames = 256;
    auto engine = Engine::compile(project, config);
    REQUIRE(engine);
    const auto audio = render(*engine, 384'000, config.maxFrames);
    constexpr std::array<Stereo, 8> expected{{
        {0.031221583F, -0.015923321F},
        {0.25116336F, 0.18958302F},
        {0.10072907F, 0.10207229F},
        {-0.23183066F, -0.252477F},
        {-0.001303859F, 0.0049107894F},
        {-0.059101842F, -0.020772532F},
        {0.21665192F, 0.19468237F},
        {-0.17205317F, -0.1987979F},
    }};
    for (std::size_t index = 0; index < expected.size(); ++index) {
        CHECK(audio[index].l == doctest::Approx(expected[index].l).epsilon(1.0e-6));
        CHECK(audio[index].r == doctest::Approx(expected[index].r).epsilon(1.0e-6));
    }
    double peak = 0.0;
    long double energy = 0.0L;
    for (const Stereo sample : audio) {
        peak = std::max(peak, static_cast<double>(
            std::max(std::abs(sample.l), std::abs(sample.r))));
        energy += static_cast<long double>(sample.l) * sample.l +
                  static_cast<long double>(sample.r) * sample.r;
    }
    const double rms = std::sqrt(static_cast<double>(energy /
        (2.0L * static_cast<long double>(audio.size()))));
    CHECK(peak == doctest::Approx(0.489351).epsilon(1.0e-5));
    CHECK(rms == doctest::Approx(0.143166).epsilon(1.0e-5));
}


TEST_CASE("legacy oscillator-2 followers track playback automation, gestures, seek and loop restore") {
    Project project = makeLegacySparseSynthProject();
    Automation unisonAutomation;
    unisonAutomation.id = "diag.unison.automation";
    unisonAutomation.target = {"diag.synth", "unison"};
    unisonAutomation.interpolation = "linear";
    unisonAutomation.points = {{MusicalTime{0, 1}, 3.0, {}},
                               {MusicalTime{4, 1}, 5.0, {}}};
    project.automation.push_back(unisonAutomation);
    EngineConfig config;
    config.maxFrames = 128;
    config.controlEventCapacity = 8;
    auto engine = Engine::compile(project, config);
    REQUIRE(engine);
    const ParameterHandle unison = engine->find_parameter("diag.synth", "unison");
    const ParameterHandle osc2Unison = engine->find_parameter("diag.synth", "osc2_unison");
    REQUIRE(unison);
    REQUIRE(osc2Unison);
    CHECK(engine->parameter_target(unison) == doctest::Approx(3.0));
    CHECK(engine->parameter_target(osc2Unison) == doctest::Approx(3.0));
    REQUIRE(engine->seek(48'000));
    CHECK(engine->parameter_target(unison) == doctest::Approx(4.0).epsilon(1.0e-5));
    CHECK(engine->parameter_target(osc2Unison) == doctest::Approx(
        engine->parameter_target(unison)).epsilon(1.0e-7));

    std::array<float, 128> left{}, right{};
    REQUIRE(engine->enqueue_parameter(unison, 0, 6.0));
    REQUIRE(engine->render(left.data(), right.data(), 1));
    CHECK(engine->parameter_target(osc2Unison) == doctest::Approx(6.0));
    REQUIRE(engine->enqueue_release_override(unison, 1));
    REQUIRE(engine->render(left.data(), right.data(), 1));
    CHECK(engine->parameter_target(osc2Unison) == doctest::Approx(
        engine->parameter_target(unison)).epsilon(1.0e-7));

    REQUIRE(engine->enqueue_parameter(osc2Unison, 2, 9.0));
    REQUIRE(engine->render(left.data(), right.data(), 1));
    CHECK(engine->parameter_target(osc2Unison) == doctest::Approx(9.0));
    CHECK(std::abs(engine->parameter_target(unison) - 9.0) > 0.5);
    REQUIRE(engine->enqueue_release_override(osc2Unison, 3));
    REQUIRE(engine->render(left.data(), right.data(), 1));
    CHECK(engine->parameter_target(osc2Unison) == doctest::Approx(
        engine->parameter_target(unison)).epsilon(1.0e-7));

    REQUIRE(engine->seek(48'000));
    CHECK(engine->parameter_target(osc2Unison) == doctest::Approx(
        engine->parameter_target(unison)).epsilon(1.0e-7));
    REQUIRE(engine->set_loop({48'000, 48'128, LoopMode::restartFromPreRoll}));
    (void)render(*engine, 256, 128);
    CHECK(engine->frame_position() == 48'000);
    CHECK(engine->parameter_target(osc2Unison) == doctest::Approx(
        engine->parameter_target(unison)).epsilon(1.0e-7));

    Project explicitBank2 = makeLegacySparseSynthProject();
    explicitBank2.devices.front().parameters["osc2_unison"] = 11.0;
    explicitBank2.devices.front().parameters["osc2_detune_cents"] = 27.0;
    explicitBank2.devices.front().parameters["osc2_stereo_width"] = 0.9;
    auto explicitEngine = Engine::compile(explicitBank2, config);
    REQUIRE(explicitEngine);
    CHECK(explicitEngine->parameter_target(explicitEngine->find_parameter("diag.synth", "unison")) ==
          doctest::Approx(3.0));
    CHECK(explicitEngine->parameter_target(explicitEngine->find_parameter("diag.synth", "osc2_unison")) ==
          doctest::Approx(11.0));
    CHECK(explicitEngine->parameter_target(explicitEngine->find_parameter("diag.synth", "osc2_detune_cents")) ==
          doctest::Approx(27.0));
    CHECK(explicitEngine->parameter_target(explicitEngine->find_parameter("diag.synth", "osc2_stereo_width")) ==
          doctest::Approx(0.9));

    auto committed = Engine::compile(makeLegacySparseSynthProject(), config);
    REQUIRE(committed);
    const ParameterHandle committedParent = committed->find_parameter("diag.synth", "unison");
    const ParameterHandle committedChild = committed->find_parameter("diag.synth", "osc2_unison");
    REQUIRE(committedParent);
    REQUIRE(committedChild);
    std::array<float, 128> committedLeft{}, committedRight{};
    REQUIRE(committed->enqueue_base_parameter(committedParent, 0, 9.0));
    REQUIRE(committed->render(committedLeft.data(), committedRight.data(), 1));
    CHECK(committed->parameter_target(committedParent) == doctest::Approx(9.0));
    CHECK(committed->parameter_target(committedChild) == doctest::Approx(9.0));
    REQUIRE(committed->seek(0));
    CHECK(committed->parameter_target(committedParent) == doctest::Approx(9.0));
    CHECK(committed->parameter_target(committedChild) == doctest::Approx(9.0));
}
TEST_CASE("P2c probes expose only predeclared device, envelope, filter, and compressor signals") {
    SidechainFixture fixture = makeSidechainProject(true);
    Track* chord = findTrack(fixture.project, "test.chord");
    REQUIRE(chord != nullptr);
    chord->deviceIds.push_back("test.compressor");
    Device compressor;
    compressor.id = "test.compressor";
    compressor.kind = "compressor";
    compressor.parameters = {{"threshold_db", -60.0}, {"ratio", 20.0},
                             {"attack_ms", 0.1}, {"release_ms", 50.0}, {"makeup_db", 0.0}};
    fixture.project.devices.push_back(std::move(compressor));

    constexpr std::array<std::string_view, 9> ids{
        "test.chord", "test.filter/in", "test.filter", "test.envelope",
        "test.envelope/out", "test.compressor/in", "test.compressor/out",
        "test.compressor/gain_reduction_db", "test.gain/gain_reduction_db"};
    EngineCompileOptions options;
    options.assets = std::span<const AudioAssetView>(&fixture.assetView, 1);
    options.probeSources = ids;
    EngineConfig config;
    config.maxFrames = 64;
    std::string error;
    auto engine = Engine::compile(fixture.project, config, options, &error);
    REQUIRE_MESSAGE(engine != nullptr, error);
    CHECK(engine->probe_supported("test.saw.synth/voice/0/out"));
    CHECK_FALSE(engine->find_probe("test.saw.synth/voice/0/out"));
    CHECK_FALSE(engine->probe_supported("test.compressor/voice/0/out"));

    constexpr std::array<std::string_view, 1> unsupported{"test.filter/voice/0/out"};
    EngineCompileOptions invalidOptions = options;
    invalidOptions.probeSources = unsupported;
    auto invalid = Engine::compile(fixture.project, config, invalidOptions, &error);
    CHECK_FALSE(invalid);
    CHECK(error.find("unsupported probe source") != std::string::npos);
    EngineConfig oversizedConfig = config;
    oversizedConfig.maxFrames = 1'000'000;
    auto oversized = Engine::compile(fixture.project, oversizedConfig, options, &error);
    CHECK_FALSE(oversized);
    CHECK(error.find("probe request exceeds") != std::string::npos);

    std::array<ProbeHandle, ids.size()> handles{};
    for (std::size_t index = 0; index < ids.size(); ++index) {
        handles[index] = engine->find_probe(ids[index]);
        REQUIRE(handles[index]);
        const ProbeBlockView before = engine->probe_buffer(handles[index]);
        CHECK_FALSE(before.subscribed);
        CHECK(before.frameCount == 0);
        CHECK(before.samples.empty());
        REQUIRE(engine->subscribe_probe(handles[index]));
        ProbeSample pending{};
        CHECK(engine->probe_sample(handles[index], 0, pending) == ProbeSampleStatus::unavailable);
    }

    std::array<float, 64> left{}, right{};
    REQUIRE(engine->render(left.data(), right.data(), 64));
    for (std::size_t index = 0; index < ids.size(); ++index) {
        const ProbeBlockView block = engine->probe_buffer(handles[index]);
        CHECK(block.sourceId == ids[index]);
        CHECK(block.kind == ((index == 4 || index >= 7) ? ProbeValueKind::scalar
                                                        : ProbeValueKind::stereo));
        CHECK(block.subscribed);
        CHECK(block.frameCount == 64);
        CHECK(block.samples.size() == 64);
        CHECK(block.firstTimelineFrame == 0);
        CHECK(block.firstMonotonicFrame == 0);
        CHECK(block.blockSequence == 1);
        CHECK(block.droppedFrames == 0);
        REQUIRE(!block.samples.empty());
        CHECK(block.samples[0].timelineFrame == 0);
        CHECK(block.samples[0].monotonicFrame == 0);
    }
    for (const std::size_t index : {0U, 1U, 2U, 3U, 5U, 6U}) {
        long double energy = 0.0L;
        for (const ProbeSample& sample : engine->probe_buffer(handles[index]).samples)
            energy += static_cast<long double>(sample.stereo.l) * sample.stereo.l +
                      static_cast<long double>(sample.stereo.r) * sample.stereo.r;
        CHECK(energy > 1.0e-5L);
    }
    CHECK(engine->probe_buffer(handles[4]).samples.back().value > 0.0F);
    CHECK(engine->probe_buffer(handles[7]).samples.back().value > 0.0F);
    CHECK(std::isfinite(engine->probe_buffer(handles[8]).samples.back().value));

    ProbeSample exact{};
    CHECK(engine->probe_sample(handles[0], 17, exact) == ProbeSampleStatus::available);
    CHECK(exact.timelineFrame == 17);
    CHECK(exact.monotonicFrame == 17);
    CHECK(engine->probe_sample(handles[0], 64, exact) == ProbeSampleStatus::stale);
    CHECK(engine->probe_sample(ProbeHandle{}, 17, exact) == ProbeSampleStatus::invalidHandle);

    // Reading the prior block synchronously causes no loss; leaving one block unread is reported.
    REQUIRE(engine->render(left.data(), right.data(), 64));
    for (std::size_t index = 0; index < ids.size(); ++index) {
        if (index == 7) continue;
        const ProbeBlockView block = engine->probe_buffer(handles[index]);
        CHECK(block.blockSequence == 2);
        CHECK(block.firstMonotonicFrame == 64);
        CHECK(block.firstTimelineFrame == 64);
        CHECK(block.droppedFrames == 0);
    }
    REQUIRE(engine->render(left.data(), right.data(), 64));
    for (std::size_t index = 0; index < ids.size(); ++index) {
        const ProbeBlockView block = engine->probe_buffer(handles[index]);
        CHECK(block.blockSequence == 3);
        CHECK(block.firstMonotonicFrame == 128);
        CHECK(block.firstTimelineFrame == 128);
        CHECK(block.droppedFrames == (index == 7 ? 64U : 0U));
    }
    REQUIRE(engine->unsubscribe_probe(handles[1]));
    REQUIRE(engine->render(left.data(), right.data(), 4));
    CHECK_FALSE(engine->probe_buffer(handles[1]).subscribed);
    CHECK(engine->probe_buffer(handles[1]).samples.empty());
    CHECK(engine->probe_sample(handles[1], 128, exact) == ProbeSampleStatus::unsubscribed);
}

TEST_CASE("P2c per-voice probes include final audio, pitch, phase lanes, and modulation contributions") {
    Project project = makeSynthProject(120.0,
        {makeNote("test.probe.note", MusicalTime{0, 1}, MusicalTime{8, 1}, 60)});
    Device& synth = project.devices.front();
    synth.parameters["waveform"] = 2.0;
    synth.parameters["oscillator2_level"] = 0.25;
    synth.parameters["oscillator2_waveform"] = 3.0;
    synth.parameters["sub_level"] = 0.25;
    synth.parameters["filter_enabled"] = 1.0;
    synth.parameters["filter_cutoff_hz"] = 2'400.0;
    synth.parameters["env2_sustain"] = 1.0;
    synth.parameters["mod_velocity_pitch_semitones"] = 7.0;

    constexpr std::array<std::string_view, 21> ids{
        "test.synth/voice/0/out", "test.synth/voice/0/osc1",
        "test.synth/voice/0/osc2", "test.synth/voice/0/sub",
        "test.synth/voice/0/filter-in", "test.synth/voice/0/filter-out",
        "test.synth/voice/0/envelope", "test.synth/voice/0/envelope2",
        "test.synth/voice/0/output-peak", "test.synth/voice/0/pitch",
        "test.synth/voice/0/frequency-hz", "test.synth/voice/0/target-frequency-hz",
        "test.synth/voice/0/phase", "test.synth/voice/0/osc1/phase/0",
        "test.synth/voice/0/osc1/phase/1", "test.synth/voice/0/osc2/phase/0",
        "test.synth/voice/0/sub/phase", "test.synth/voice/0/voice-lfo1/phase",
        "test.synth/voice/0/voice-lfo2/phase",
        "test.synth/voice/0/modulation/pitch_semitones", "master"};
    EngineCompileOptions options;
    options.probeSources = ids;
    EngineConfig config;
    config.maxFrames = 16;
    std::string error;
    auto engine = Engine::compile(project, config, options, &error);
    REQUIRE_MESSAGE(engine != nullptr, error);
    auto baseline = Engine::compile(project, config);
    REQUIRE(baseline != nullptr);
    CHECK(engine->probe_supported("test.synth/voice/0/osc2/phase/15"));
    CHECK_FALSE(engine->find_probe("test.synth/voice/0/osc2/phase/15"));
    CHECK_FALSE(engine->probe_supported("test.synth/voice/0/modulation/not_a_destination"));

    std::array<ProbeHandle, ids.size()> handles{};
    for (std::size_t index = 0; index < ids.size(); ++index) {
        handles[index] = engine->find_probe(ids[index]);
        REQUIRE(handles[index]);
        CHECK_FALSE(engine->probe_buffer(handles[index]).subscribed);
    }

    std::array<float, 16> left{}, right{}, baselineLeft{}, baselineRight{};
    REQUIRE(engine->render(left.data(), right.data(), 16));
    REQUIRE(baseline->render(baselineLeft.data(), baselineRight.data(), 16));
    for (std::size_t index = 0; index < 16; ++index) {
        CHECK(left[index] == doctest::Approx(baselineLeft[index]).epsilon(1.0e-7));
        CHECK(right[index] == doctest::Approx(baselineRight[index]).epsilon(1.0e-7));
    }
    for (const ProbeHandle handle : handles)
        CHECK_FALSE(engine->probe_buffer(handle).subscribed);

    REQUIRE(engine->reset());
    REQUIRE(baseline->reset());
    for (const ProbeHandle handle : handles) REQUIRE(engine->subscribe_probe(handle));
    REQUIRE(engine->render(left.data(), right.data(), 16));
    REQUIRE(baseline->render(baselineLeft.data(), baselineRight.data(), 16));
    for (std::size_t index = 0; index < 16; ++index) {
        CHECK(left[index] == doctest::Approx(baselineLeft[index]).epsilon(1.0e-7));
        CHECK(right[index] == doctest::Approx(baselineRight[index]).epsilon(1.0e-7));
    }
    const auto probe = [&](std::size_t index) { return engine->probe_buffer(handles[index]); };
    for (std::size_t index = 0; index < ids.size(); ++index) {
        const ProbeBlockView block = probe(index);
        CHECK(block.frameCount == 16);
        REQUIRE(block.samples.size() == 16);
        CHECK(block.kind == ((index >= 6 && index <= 19) ? ProbeValueKind::scalar
                                                         : ProbeValueKind::stereo));
        for (const ProbeSample& sample : block.samples) {
            CHECK(sample.active);
            if (index < 20) {
                CHECK(sample.voiceToken != 0);
                CHECK(sample.channel == 0);
                CHECK(sample.pitch == 60);
            }
        }
    }
    long double voiceOutputEnergy = 0.0L;
    for (std::size_t index = 0; index < 16; ++index) {
        const Stereo voiceOutput = probe(0).samples[index].stereo;
        CHECK(voiceOutput.l == doctest::Approx(left[index]).epsilon(1.0e-6));
        CHECK(voiceOutput.r == doctest::Approx(right[index]).epsilon(1.0e-6));
        voiceOutputEnergy += static_cast<long double>(voiceOutput.l) * voiceOutput.l +
                             static_cast<long double>(voiceOutput.r) * voiceOutput.r;
    }
    CHECK(voiceOutputEnergy > 1.0e-5L);
    CHECK(probe(7).samples.back().value > 0.0F);
    CHECK(probe(8).samples.back().value > 0.0F);
    CHECK(probe(9).samples.back().value == doctest::Approx(60.0));
    CHECK(probe(10).samples.back().value > probe(11).samples.back().value);
    CHECK(probe(11).samples.back().value == doctest::Approx(261.625565).epsilon(1.0e-5));
    CHECK(probe(12).samples.back().value ==
          doctest::Approx(probe(13).samples.back().value).epsilon(1.0e-7));
    for (const std::size_t index : {13U, 14U, 15U, 16U, 17U, 18U}) {
        CHECK(probe(index).samples.back().value >= 0.0F);
        CHECK(probe(index).samples.back().value < 1.0F);
    }
    CHECK(probe(19).samples.back().value == doctest::Approx(7.0).epsilon(1.0e-5));
}

TEST_CASE("P2c probe timestamps remain graph-clock exact across loop wraps") {
    Project project = makeSynthProject(120.0,
        {makeNote("test.loop.probe", MusicalTime{0, 1}, MusicalTime{8, 1}, 48)});
    constexpr std::array<std::string_view, 1> ids{"test.synth/voice/0/out"};
    EngineCompileOptions options;
    options.probeSources = ids;
    EngineConfig config;
    config.maxFrames = 16;
    auto engine = Engine::compile(project, config, options);
    REQUIRE(engine != nullptr);
    const ProbeHandle handle = engine->find_probe(ids[0]);
    REQUIRE(handle);
    REQUIRE(engine->subscribe_probe(handle));
    REQUIRE(engine->set_loop({0, 5, LoopMode::restartFromPreRoll}));
    std::array<float, 16> left{}, right{};
    REQUIRE(engine->render(left.data(), right.data(), 16));
    const ProbeBlockView block = engine->probe_buffer(handle);
    REQUIRE(block.samples.size() == 16);
    CHECK(block.blockSequence == 1);
    CHECK(block.firstTimelineFrame == 0);
    CHECK(block.firstMonotonicFrame == 0);
    for (std::size_t index = 0; index < block.samples.size(); ++index) {
        CHECK(block.samples[index].monotonicFrame == index);
        CHECK(block.samples[index].timelineFrame == index % 5);
        CHECK(block.samples[index].active);
        CHECK(block.samples[index].voiceToken != 0);
    }
    CHECK(engine->monotonic_frame_position() == 16);
    CHECK(engine->frame_position() == 1);
    ProbeSample sample{};
    CHECK(engine->probe_sample(handle, 6, sample) == ProbeSampleStatus::available);
    CHECK(sample.monotonicFrame == 6);
    CHECK(sample.timelineFrame == 1);
}

TEST_CASE("Engine graph lifecycle snapshot counts failed builds, checkpoints, moves, and concurrent cleanup") {
    const EngineGraphLifecycleSnapshot before = Engine::process_graph_lifecycle_snapshot();
    Project project = makeSynthProject(120.0,
        {makeNote("test.lifecycle.note", MusicalTime{0, 1}, MusicalTime{8, 1}, 60)});
    EngineConfig config;
    config.maxFrames = 16;

    constexpr std::array<std::string_view, 1> badIds{"test.synth/voice/99/out"};
    EngineCompileOptions badOptions;
    badOptions.probeSources = badIds;
    std::string error;
    auto failed = Engine::compile(project, config, badOptions, &error);
    CHECK_FALSE(failed);
    CHECK(error.find("unsupported probe source") != std::string::npos);
    const EngineGraphLifecycleSnapshot afterFailure = Engine::process_graph_lifecycle_snapshot();
    CHECK(afterFailure.liveGraphs == before.liveGraphs);
    CHECK(afterFailure.totalCreated == before.totalCreated + 1);
    CHECK(afterFailure.totalDestroyed == before.totalDestroyed + 1);

    {
        auto first = Engine::compile(project, config);
        auto second = Engine::compile(project, config);
        REQUIRE(first != nullptr);
        REQUIRE(second != nullptr);
        const EngineGraphLifecycleSnapshot beforeMove = Engine::process_graph_lifecycle_snapshot();
        Engine moved(std::move(*first));
        CHECK(Engine::process_graph_lifecycle_snapshot().liveGraphs == beforeMove.liveGraphs);
        REQUIRE(moved.set_loop({0, 8, LoopMode::restartFromPreRoll}));
        const EngineGraphLifecycleSnapshot withCheckpoint = Engine::process_graph_lifecycle_snapshot();
        CHECK(withCheckpoint.liveGraphs == beforeMove.liveGraphs + 1);
        CHECK(withCheckpoint.totalCreated == beforeMove.totalCreated + 1);
        moved.clear_loop();
        const EngineGraphLifecycleSnapshot afterCheckpointRelease =
            Engine::process_graph_lifecycle_snapshot();
        CHECK(afterCheckpointRelease.liveGraphs == beforeMove.liveGraphs);
        CHECK(afterCheckpointRelease.totalDestroyed == beforeMove.totalDestroyed + 1);

        const EngineGraphLifecycleSnapshot beforeAssignment = Engine::process_graph_lifecycle_snapshot();
        moved = std::move(*second);
        const EngineGraphLifecycleSnapshot afterAssignment = Engine::process_graph_lifecycle_snapshot();
        CHECK(afterAssignment.totalCreated == beforeAssignment.totalCreated);
        CHECK(afterAssignment.totalDestroyed == beforeAssignment.totalDestroyed + 1);
        CHECK(afterAssignment.liveGraphs == beforeAssignment.liveGraphs - 1);
    }
    const EngineGraphLifecycleSnapshot afterMoves = Engine::process_graph_lifecycle_snapshot();
    CHECK(afterMoves.liveGraphs == before.liveGraphs);
    CHECK(afterMoves.totalCreated - before.totalCreated ==
          afterMoves.totalDestroyed - before.totalDestroyed);
    CHECK(afterMoves.liveGraphs == afterMoves.totalCreated - afterMoves.totalDestroyed);

    const EngineGraphLifecycleSnapshot concurrentBefore =
        Engine::process_graph_lifecycle_snapshot();
    std::atomic<bool> candidateReady{};
    std::atomic<bool> releaseCandidate{};
    std::atomic<bool> candidateSucceeded{};
    std::thread worker([&] {
        auto candidate = Engine::compile(project, config);
        candidateSucceeded.store(candidate != nullptr, std::memory_order_release);
        candidateReady.store(true, std::memory_order_release);
        while (!releaseCandidate.load(std::memory_order_acquire))
            std::this_thread::yield();
        candidate.reset();
    });
    while (!candidateReady.load(std::memory_order_acquire)) std::this_thread::yield();
    const EngineGraphLifecycleSnapshot concurrentLive =
        Engine::process_graph_lifecycle_snapshot();
    CHECK(candidateSucceeded.load(std::memory_order_acquire));
    CHECK(concurrentLive.liveGraphs == concurrentBefore.liveGraphs + 1);
    CHECK(concurrentLive.totalCreated == concurrentBefore.totalCreated + 1);
    CHECK(concurrentLive.totalDestroyed == concurrentBefore.totalDestroyed);
    releaseCandidate.store(true, std::memory_order_release);
    worker.join();
    const EngineGraphLifecycleSnapshot concurrentAfter =
        Engine::process_graph_lifecycle_snapshot();
    CHECK(concurrentAfter.liveGraphs == concurrentBefore.liveGraphs);
    CHECK(concurrentAfter.totalCreated - concurrentBefore.totalCreated ==
          concurrentAfter.totalDestroyed - concurrentBefore.totalDestroyed);
}

TEST_CASE("Engine reports isolated synth, sampler and routed drum faults once") {
    constexpr std::uint32_t sampleRate = 48'000;
    constexpr float largestFinite = std::numeric_limits<float>::max();
    std::array<Stereo, 8> wavetable{};
    wavetable.fill({largestFinite, largestFinite});
    std::vector<Stereo> pcm(32, Stereo{largestFinite, largestFinite});

    Project project = makeSynthProject(
        120.0, {makeNote("fault.note", MusicalTime{0, 1}, MusicalTime{4, 1}, 60)});
    project.assets.push_back({"fault.wavetable", "fault-wave-hash", "audio/wav",
                              "memory:fault.wavetable", sampleRate, 2, wavetable.size(), {}});
    project.assets.push_back({"fault.pcm", "fault-pcm-hash", "audio/wav",
                              "memory:fault.pcm", sampleRate, 2, pcm.size(), {}});
    const std::array<AudioAssetView, 2> assetViews{{
        {"fault.wavetable", wavetable.data(), wavetable.size(), sampleRate},
        {"fault.pcm", pcm.data(), pcm.size(), sampleRate},
    }};

    Track laneBus;
    laneBus.id = "fault.lane.bus";
    laneBus.name = "Fault lane bus";
    laneBus.kind = TrackKind::bus;
    laneBus.order = 2;
    laneBus.outputId = "test.master";
    project.tracks.push_back(laneBus);

    Track cleanTrack;
    cleanTrack.id = "fault.clean.track";
    cleanTrack.name = "Unaffected source";
    cleanTrack.kind = TrackKind::instrument;
    cleanTrack.order = 1;
    cleanTrack.outputId = "test.master";
    cleanTrack.deviceIds = {"fault.clean.synth"};
    project.tracks.push_back(cleanTrack);

    const auto makeFaultPad = [&pcm](std::string id, std::string outputTrackId = {}) {
        Device device;
        device.id = std::move(id);
        device.kind = device.id == "fault.drums" ? "drums" : "sampler";
        device.assetIds = {"fault.pcm"};
        SamplePad pad;
        pad.id = device.id + ".pad";
        pad.key = 60;
        pad.assetId = "fault.pcm";
        pad.endFrame = pcm.size();
        pad.gain = 4.0; // finite control; max-finite PCM overflows in the audio path
        pad.outputTrackId = std::move(outputTrackId);
        device.pads.push_back(std::move(pad));
        return device;
    };
    project.devices.push_back(makeFaultPad("fault.sampler"));
    project.devices.push_back(makeFaultPad("fault.drums", "fault.lane.bus"));
    project.devices.push_back(makeSynth("fault.clean.synth", 67890));

    Track* instrumentTrack = nullptr;
    for (Track& track : project.tracks)
        if (track.id == "test.voice") instrumentTrack = &track;
    REQUIRE(instrumentTrack != nullptr);
    instrumentTrack->deviceIds.push_back("fault.sampler");
    instrumentTrack->deviceIds.push_back("fault.drums");

    Device* synth = findDevice(project, "test.synth");
    REQUIRE(synth != nullptr);
    synth->parameters["waveform"] = 5.0;
    synth->parameters["osc1_level"] = 2.0; // finite control
    synth->assetIds = {"fault.wavetable"};
    Clip cleanClip;
    cleanClip.id = "fault.clean.clip";
    cleanClip.trackId = "fault.clean.track";
    cleanClip.start = MusicalTime{0, 1};
    cleanClip.length = MusicalTime{4, 1};
    cleanClip.patternId = "fault.clean.pattern";
    Pattern cleanPattern;
    cleanPattern.id = "fault.clean.pattern";
    cleanPattern.loopDuration = MusicalTime{4, 1};
    cleanPattern.notes = {makeNote("fault.clean.note", MusicalTime{0, 1},
                                   MusicalTime{4, 1}, 64)};
    project.patterns.push_back(std::move(cleanPattern));
    project.clips.push_back(cleanClip);

    EngineCompileOptions options;
    options.assets = assetViews;
    EngineConfig config;
    config.maxFrames = 64;
    config.faultEventCapacity = 8;
    std::string error;
    auto engine = Engine::compile(project, config, options, &error);
    REQUIRE_MESSAGE(engine != nullptr, error);
    const auto output = render(*engine, config.maxFrames, config.maxFrames);
    CHECK(std::any_of(output.begin(), output.end(), [](Stereo sample) {
        return std::abs(sample.l) > 0.0F;
    }));
    CHECK(std::any_of(output.begin(), output.end(), [](Stereo sample) {
        return std::abs(sample.r) > 0.0F;
    }));
    auto repeated = Engine::compile(project, config, options, &error);
    REQUIRE_MESSAGE(repeated != nullptr, error);
    const auto repeatedOutput = render(*repeated, config.maxFrames, config.maxFrames);
    CHECK(std::equal(output.begin(), output.end(), repeatedOutput.begin(),
                     [](Stereo left, Stereo right) {
                         return left.l == right.l && left.r == right.r;
                     }));

    std::array<bool, 3> seen{};
    bool cleanSourceReported = false;
    std::size_t faultCount = 0;
    EngineFault fault;
    while (engine->consume_fault(fault)) {
        ++faultCount;
        CHECK(fault.device);
        CHECK(fault.code == 2U); // non_finite_output
        const std::string_view id = engine->device_id(fault.device);
        if (id == "test.synth") seen[0] = true;
        else if (id == "fault.sampler") seen[1] = true;
        else if (id == "fault.drums") seen[2] = true;
        else if (id == "fault.clean.synth") cleanSourceReported = true;
    }
    CHECK(faultCount == 3U);
    CHECK(seen[0]);
    CHECK(seen[1]);
    CHECK(seen[2]);
    CHECK(engine->dropped_faults() == 0U);
    CHECK_FALSE(cleanSourceReported);

    config.faultEventCapacity = 1;
    auto bounded = Engine::compile(project, config, options, &error);
    REQUIRE_MESSAGE(bounded != nullptr, error);
    (void)render(*bounded, 1, config.maxFrames);
    CHECK(bounded->dropped_faults() == 2U);
    CHECK(bounded->consume_fault(fault));
    CHECK_FALSE(bounded->consume_fault(fault));
    (void)render(*bounded, config.maxFrames, config.maxFrames);
    CHECK(bounded->dropped_faults() == 2U);
    CHECK_FALSE(bounded->consume_fault(fault));
}

TEST_CASE("Synth mono faults remove only the failed held note and are not copied") {
    constexpr double sampleRate = 48'000.0;
    constexpr float largestFinite = std::numeric_limits<float>::max();
    constexpr NoteToken priorToken = 0x101U;
    constexpr NoteToken badToken = 0x102U;
    constexpr NoteToken laterToken = 0x103U;

    Synthesizer synth{SynthConfig{sampleRate, 16, 777}};
    SynthParameters parameters = synth.parameters();
    parameters.playMode = SynthPlayMode::mono;
    parameters.waveform = SynthWaveform::wavetable;
    parameters.oscillator1PhaseRandom = false;
    parameters.oscillator1PhaseStart = 0.0F;
    parameters.oscillator1PhaseRetrigger = true;
    parameters.unison = 1;
    parameters.oscillator2Unison = 1;
    parameters.oscillator2Level = 0.0F;
    parameters.subEnabled = false;
    parameters.subLevel = 0.0F;
    parameters.attackMs = 0.0F;
    parameters.releaseMs = 0.0F;
    parameters.envelope2ReleaseMs = 0.0F;
    synth.setParameters(parameters);

    std::array<float, 8> wavetable{};
    wavetable[0] = largestFinite;
    wavetable[1] = -largestFinite;
    const SynthWavetableLevel level{
        std::span<const float>(wavetable.data(), wavetable.size()), 4};
    const SynthWavetableView view{std::span<const SynthWavetableLevel>(&level, 1)};
    REQUIRE(synth.bind_wavetable(0, view));

    synth.noteOnWithSeed(0, priorToken, 48, 1.0F, 11);
    synth.noteOnWithSeed(0, badToken, 60, 1.0F, 12);
    const Stereo isolated = synth.renderSample();
    CHECK(isolated.l == 0.0F);
    CHECK(isolated.r == 0.0F);
    CHECK(synth.inspect().nonFiniteOutputSeen);
    CHECK(synth.inspect().faulted);
    CHECK(synth.inspect().activeVoices == 1U);
    CHECK(synth.inspectVoice(0).token == priorToken);

    Synthesizer copied{SynthConfig{sampleRate, 16, 777}};
    copied.copy_state_from(synth);
    CHECK(copied.consume_fault_code() == EffectFaultCode::none);
    CHECK(synth.consume_fault_code() == EffectFaultCode::non_finite_output);
    CHECK(synth.consume_fault_code() == EffectFaultCode::none);

    parameters.waveform = SynthWaveform::sine;
    synth.setParameters(parameters);
    const Stereo resumed = synth.renderSample();
    CHECK(std::isfinite(resumed.l));
    CHECK(std::isfinite(resumed.r));
    synth.noteOff(priorToken, 0);
    CHECK(synth.inspect().activeVoices == 0U);

    synth.noteOnWithSeed(0, laterToken, 72, 1.0F, 13);
    synth.noteOff(laterToken, 0);
    CHECK(synth.inspect().activeVoices == 0U);
    CHECK(synth.consume_fault_code() == EffectFaultCode::none);
}

TEST_CASE("Engine rejects faulted private restart-from-pre-roll checkpoints") {
    constexpr std::uint32_t sampleRate = 48'000;
    constexpr float largestFinite = std::numeric_limits<float>::max();
    std::vector<Stereo> pcm(32, Stereo{largestFinite, largestFinite});
    Project project = makeSynthProject(
        120.0, {makeNote("preRoll.note", MusicalTime{0, 1}, MusicalTime{4, 1}, 60)});
    project.assets.push_back({"preRoll.fault.pcm", "preRoll-fault-hash", "audio/wav",
                              "memory:preRoll.fault.pcm", sampleRate, 2, pcm.size(), {}});
    const AudioAssetView asset{
        "preRoll.fault.pcm", pcm.data(), pcm.size(), sampleRate};
    Device sampler;
    sampler.id = "preRoll.fault.sampler";
    sampler.kind = "sampler";
    sampler.assetIds = {"preRoll.fault.pcm"};
    SamplePad pad;
    pad.id = "preRoll.fault.pad";
    pad.key = 60;
    pad.assetId = "preRoll.fault.pcm";
    pad.endFrame = pcm.size();
    pad.gain = 4.0;
    sampler.pads.push_back(pad);
    project.devices.push_back(std::move(sampler));
    project.tracks[1].deviceIds.push_back("preRoll.fault.sampler");

    EngineCompileOptions options;
    options.assets = std::span<const AudioAssetView>(&asset, 1);
    EngineConfig config;
    config.maxFrames = 64;
    config.faultEventCapacity = 1;
    std::string error;
    auto engine = Engine::compile(project, config, options, &error);
    REQUIRE_MESSAGE(engine != nullptr, error);

    // No main-graph render occurred; only the private checkpoint pre-roll sees the fault.
    CHECK_FALSE(engine->set_loop({16, 32, LoopMode::restartFromPreRoll}));
    EngineFault fault;
    CHECK_FALSE(engine->consume_fault(fault));
    CHECK(engine->dropped_faults() == 0U);

    config.faultEventCapacity = 0;
    auto overflowing = Engine::compile(project, config, options, &error);
    REQUIRE_MESSAGE(overflowing != nullptr, error);
    CHECK_FALSE(overflowing->set_loop({16, 32, LoopMode::restartFromPreRoll}));
    CHECK_FALSE(overflowing->consume_fault(fault));
    CHECK(overflowing->dropped_faults() == 0U);
}
