#include <divisi/synth.hpp>

#include <doctest/doctest.h>

#include <array>
#include <cmath>
#include <limits>
#include <numbers>

namespace {
using namespace divisi;

[[nodiscard]] float amplitudeAt(const Stereo* samples, std::size_t count, double sampleRate,
                                double frequencyHz) {
    double real = 0.0;
    double imaginary = 0.0;
    for (std::size_t i = 0; i < count; ++i) {
        const double angle = 2.0 * std::numbers::pi * frequencyHz * static_cast<double>(i) / sampleRate;
        real += static_cast<double>(samples[i].l) * std::cos(angle);
        imaginary -= static_cast<double>(samples[i].l) * std::sin(angle);
    }
    return static_cast<float>(2.0 * std::hypot(real, imaginary) / static_cast<double>(count));
}

[[nodiscard]] float wrapPhase(float phase) {
    return phase >= 1.0F ? phase - 1.0F : phase;
}
} // namespace

TEST_CASE("synth uses bounded polyBLEP saws with less folded harmonic energy than a naive saw") {
    constexpr std::size_t frameCount = 8192;
    constexpr double sampleRate = 48000.0;
    constexpr std::uint8_t midiNote = 100;
    constexpr unsigned harmonic = 17;
    Synthesizer synth({sampleRate, 1, 0xBADC0FFEEULL});
    SynthParameters params{};
    params.level = 1.0F;
    params.unison = 1;
    params.detuneCents = 0.0F;
    params.stereoWidth = 0.0F;
    params.attackMs = 0.0F;
    params.decayMs = 0.0F;
    params.sustain = 1.0F;
    params.releaseMs = 0.0F;
    params.subLevel = 0.0F;
    params.oscillator2Level = 0.0F;
    params.waveform = SynthWaveform::saw;
    synth.setParameters(params);
    synth.noteOn(1, midiNote, 1.0F);
    const float initialPhase = synth.inspectVoice(0).phase;
    std::array<Stereo, frameCount> output{};
    synth.render(output.data(), static_cast<std::uint32_t>(output.size()));

    const double fundamental = 440.0 * std::exp2((static_cast<double>(midiNote) - 69.0) / 12.0);
    const double foldedFrequency = std::abs(std::remainder(fundamental * harmonic, sampleRate));
    float phase = initialPhase;
    const float increment = static_cast<float>(fundamental / sampleRate);
    double naiveReal = 0.0;
    double naiveImaginary = 0.0;
    for (std::size_t i = 0; i < frameCount; ++i) {
        const double angle = 2.0 * std::numbers::pi * foldedFrequency * static_cast<double>(i) / sampleRate;
        const double value = (2.0 * static_cast<double>(phase) - 1.0) * 0.7071067811865475;
        naiveReal += value * std::cos(angle);
        naiveImaginary -= value * std::sin(angle);
        phase = wrapPhase(phase + increment);
    }
    const float naiveAlias = static_cast<float>(2.0 * std::hypot(naiveReal, naiveImaginary) /
                                                 static_cast<double>(frameCount));
    const float bandLimitedAlias = amplitudeAt(output.data(), output.size(), sampleRate, foldedFrequency);
    CHECK(naiveAlias > 0.001F);
    CHECK(bandLimitedAlias < naiveAlias * 0.90F);
    CHECK_FALSE(synth.inspect().nonFiniteOutputSeen);
}

TEST_CASE("rendering is deterministic across blocks, resets, and copied loop state") {
    const SynthConfig config{48000.0, 4, 0x1234FEDCBAULL};
    Synthesizer whole(config);
    Synthesizer chunked(config);
    SynthParameters params{};
    params.waveform = SynthWaveform::noise;
    params.oscillator2Waveform = SynthWaveform::noise;
    params.unison = 5;
    params.attackMs = 3.0F;
    params.decayMs = 28.0F;
    params.sustain = 0.4F;
    params.releaseMs = 80.0F;
    whole.setParameters(params);
    chunked.setParameters(params);
    whole.noteOn(42, 60, 0.8F);
    chunked.noteOn(42, 60, 0.8F);

    std::array<Stereo, 257> oneBlock{};
    std::array<Stereo, 257> manyBlocks{};
    whole.render(oneBlock.data(), static_cast<std::uint32_t>(oneBlock.size()));
    chunked.render(manyBlocks.data(), 128);
    chunked.render(manyBlocks.data() + 128, 129);
    for (std::size_t i = 0; i < oneBlock.size(); ++i) {
        CHECK(oneBlock[i].l == manyBlocks[i].l);
        CHECK(oneBlock[i].r == manyBlocks[i].r);
    }

    Synthesizer cloned(config);
    cloned.copy_state_from(whole);
    std::array<Stereo, 128> originalNext{};
    std::array<Stereo, 128> cloneNext{};
    whole.render(originalNext.data(), 128);
    cloned.render(cloneNext.data(), 128);
    for (std::size_t i = 0; i < originalNext.size(); ++i) {
        CHECK(originalNext[i].l == cloneNext[i].l);
        CHECK(originalNext[i].r == cloneNext[i].r);
    }

    whole.reset();
    whole.noteOn(42, 60, 0.8F);
    std::array<Stereo, 257> afterReset{};
    whole.render(afterReset.data(), static_cast<std::uint32_t>(afterReset.size()));
    for (std::size_t i = 0; i < oneBlock.size(); ++i) {
        CHECK(oneBlock[i].l == afterReset[i].l);
        CHECK(oneBlock[i].r == afterReset[i].r);
    }
}

TEST_CASE("ADSR, numeric note tokens, sustain pedal, and deterministic voice stealing") {
    Synthesizer synth({48000.0, 2, 77});
    SynthParameters params{};
    params.attackMs = 0.0F;
    params.decayMs = 0.0F;
    params.sustain = 0.5F;
    params.releaseMs = 1.0F;
    synth.setParameters(params);
    synth.noteOn(10, 60, 1.0F);
    synth.noteOn(20, 64, 1.0F);
    CHECK(synth.inspect().activeVoices == 2);
    CHECK(synth.inspectVoice(0).stage == SynthEnvelopeStage::sustain);
    CHECK(synth.inspectVoice(0).envelope == doctest::Approx(0.5F));

    synth.setSustainPedal(true);
    synth.noteOff(10);
    CHECK(synth.inspectVoice(0).sustained);
    CHECK_FALSE(synth.inspectVoice(0).keyDown);
    synth.setSustainPedal(false);
    CHECK(synth.inspectVoice(0).stage == SynthEnvelopeStage::release);
    CHECK(synth.inspect().releasingVoices == 1);

    synth.noteOn(30, 67, 1.0F);
    CHECK(synth.inspect().activeVoices == 2);
    CHECK(synth.inspect().stolenVoices == 1);
    CHECK(synth.inspectVoice(0).token == 30);
    CHECK(synth.inspectVoice(1).token == 20);

    synth.allNotesOff(false);
    std::array<Stereo, 128> tail{};
    synth.render(tail.data(), static_cast<std::uint32_t>(tail.size()));
    CHECK(synth.inspect().activeVoices == 0);
    synth.noteOn(99, 69, 0.0F);
    CHECK(synth.inspect().activeVoices == 0);
}

TEST_CASE("Sub stays centered and independent of unison width; peak is observable") {
    Synthesizer narrow({48000.0, 2, 91});
    Synthesizer wide({48000.0, 2, 91});
    SynthParameters params{};
    params.unison = 1;
    params.stereoWidth = 1.0F;
    params.attackMs = 0.0F;
    params.decayMs = 0.0F;
    params.sustain = 1.0F;
    params.oscillator2Level = 0.0F;
    params.subLevel = 0.8F;
    narrow.setParameters(params);
    wide.setParameters(params);
    narrow.noteOn(5, 36, 1.0F);
    wide.noteOn(5, 36, 1.0F);
    std::array<Stereo, 128> centered{};
    narrow.render(centered.data(), static_cast<std::uint32_t>(centered.size()));
    for (const Stereo sample : centered) {
        CHECK(sample.l == doctest::Approx(sample.r));
    }
    params.unison = 16;
    params.detuneCents = 100.0F;
    wide.setParameters(params);
    std::array<Stereo, 128> spread{};
    wide.render(spread.data(), static_cast<std::uint32_t>(spread.size()));
    CHECK(narrow.inspect().subPeak == doctest::Approx(wide.inspect().subPeak));
    CHECK(narrow.inspect().activeVoices == 1);
    CHECK(narrow.inspectVoice(0).midiNote == 36);
    CHECK(narrow.inspectVoice(0).frequencyHz == doctest::Approx(65.4064F).epsilon(1e-4));
}

TEST_CASE("extreme controls and 128-frame maximum polyphony remain finite and inspectable") {
    Synthesizer synth({48000.0, 32, 123});
    SynthParameters params{};
    params.level = std::numeric_limits<float>::infinity();
    params.detuneCents = std::numeric_limits<float>::quiet_NaN();
    params.stereoWidth = 8.0F;
    params.unison = 255;
    params.attackMs = 0.0F;
    params.decayMs = 0.0F;
    params.sustain = 1.0F;
    params.releaseMs = 0.0F;
    params.pitchEnvSemitones = 48.0F;
    params.pitchEnvDecayMs = 0.0F;
    synth.setParameters(params);
    CHECK(synth.parameters().level == doctest::Approx(0.72F));
    CHECK(synth.parameters().detuneCents == doctest::Approx(22.0F));
    CHECK(synth.parameters().unison == 16);
    CHECK(synth.parameters().stereoWidth == doctest::Approx(1.0F));
    for (std::uint64_t i = 0; i < 32; ++i) {
        synth.noteOn(i + 1, 127, 1.0F);
    }
    std::array<Stereo, 128> block{};
    synth.render(block.data(), static_cast<std::uint32_t>(block.size()));
    for (const Stereo sample : block) {
        CHECK(std::isfinite(sample.l));
        CHECK(std::isfinite(sample.r));
    }
    const SynthInspection stats = synth.inspect();
    CHECK(stats.activeVoices == 32);
    CHECK(stats.renderedFrames == 128);
    CHECK(stats.outputPeak > 0.0F);
    CHECK_FALSE(stats.nonFiniteOutputSeen);
    synth.allNotesOff(true);
    CHECK(synth.inspect().activeVoices == 0);
    CHECK(synth.inspectVoice(31).active == false);
}

TEST_CASE("all oscillator modes and supported rate boundaries produce finite samples") {
    constexpr std::array<SynthWaveform, 5> waveforms{
        SynthWaveform::sine, SynthWaveform::triangle, SynthWaveform::saw,
        SynthWaveform::square, SynthWaveform::noise};
    for (std::size_t i = 0; i < waveforms.size(); ++i) {
        Synthesizer synth({48000.0, 1, 0xCAFEULL});
        SynthParameters params{};
        params.unison = 1;
        params.attackMs = 0.0F;
        params.decayMs = 0.0F;
        params.sustain = 1.0F;
        params.subLevel = 0.0F;
        params.oscillator2Level = 0.0F;
        params.waveform = waveforms[i];
        synth.setParameters(params);
        synth.noteOn(1, 60, 1.0F);
        std::array<Stereo, 128> block{};
        synth.render(block.data(), static_cast<std::uint32_t>(block.size()));
        for (const Stereo sample : block) {
            CHECK(std::isfinite(sample.l));
            CHECK(std::isfinite(sample.r));
        }
    }
    for (const double rate : {8000.0, 384000.0}) {
        Synthesizer synth({rate, 1, 7});
        synth.noteOn(1, 127, 1.0F);
        const Stereo sample = synth.renderSample();
        CHECK(std::isfinite(sample.l));
        CHECK(std::isfinite(sample.r));
        CHECK_FALSE(synth.inspect().nonFiniteOutputSeen);
    }
}

TEST_CASE("parameter catalog has stable device-local keys and enum values") {
    const auto specs = synthParameterSpecs();
    constexpr std::array<const char*, 15> keys{
        "level", "unison", "detune_cents", "stereo_width", "attack_ms", "decay_ms", "sustain",
        "release_ms", "sub_level", "sub_octaves", "oscillator2_level", "waveform",
        "oscillator2_waveform", "pitch_env_semitones", "pitch_env_decay_ms"};
    REQUIRE(specs.size() >= keys.size());
    for (std::size_t i = 0; i < keys.size(); ++i) {
        CHECK(specs[i].key == keys[i]);
    }
    CHECK(static_cast<unsigned>(SynthWaveform::sine) == 0);
    CHECK(static_cast<unsigned>(SynthWaveform::triangle) == 1);
    CHECK(static_cast<unsigned>(SynthWaveform::saw) == 2);
    CHECK(static_cast<unsigned>(SynthWaveform::square) == 3);
    CHECK(static_cast<unsigned>(SynthWaveform::noise) == 4);
    Synthesizer synth;
    synth.setParameter(SynthParameter::unison, 0.0);
    CHECK(synth.parameters().unison == 1);
    synth.setParameter(SynthParameter::waveform, 99.0);
    CHECK(synth.parameters().waveform == SynthWaveform::wavetable);
    CHECK_FALSE(synth.prepare({48000.0, 0, 1}));
    CHECK_FALSE(synth.prepare({48000.0, 33, 1}));
    CHECK_FALSE(synth.prepare({0.0, 4, 1}));
}
