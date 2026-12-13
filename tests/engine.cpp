#include <divisi/engine.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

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
    std::string error;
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
