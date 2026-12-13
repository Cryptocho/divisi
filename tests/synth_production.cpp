#include <divisi/synth.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>

using namespace divisi;

TEST_CASE("P2 synth preserves the established P1 default render metrics") {
    Synthesizer synth({48000.0, 16, 0x13579BDFULL});
    std::array<Stereo, 2048> samples{};
    synth.noteOn(11, 48, 0.83F);
    synth.noteOn(12, 55, 0.91F);
    synth.noteOn(13, 60, 0.76F);
    synth.noteOn(14, 64, 0.88F);
    synth.render(samples.data(), 1024);
    synth.noteOff(11);
    synth.noteOff(12);
    synth.noteOff(13);
    synth.noteOff(14);
    synth.render(samples.data() + 1024, 1024);
    double energyLeft = 0.0;
    double energyRight = 0.0;
    float peakLeft = 0.0F;
    float peakRight = 0.0F;
    for (const Stereo sample : samples) {
        energyLeft += static_cast<double>(sample.l) * sample.l;
        energyRight += static_cast<double>(sample.r) * sample.r;
        peakLeft = std::max(peakLeft, std::abs(sample.l));
        peakRight = std::max(peakRight, std::abs(sample.r));
    }
    CHECK(std::sqrt(energyLeft / samples.size()) == doctest::Approx(0.36110275831).epsilon(0.001));
    CHECK(std::sqrt(energyRight / samples.size()) == doctest::Approx(0.344820912).epsilon(0.001));
    CHECK(peakLeft == doctest::Approx(1.39549636841).epsilon(0.001));
    CHECK(peakRight == doctest::Approx(1.32907152176).epsilon(0.001));
}

TEST_CASE("two oscillator banks have independent unison, stereo, detune, levels and taps") {
    Synthesizer synth({48000.0, 2, 0xABCDEFULL});
    SynthParameters parameters{};
    parameters.attackMs = 0.0F;
    parameters.decayMs = 0.0F;
    parameters.sustain = 1.0F;
    parameters.unison = 3;
    parameters.detuneCents = 8.0F;
    parameters.stereoWidth = 0.25F;
    parameters.oscillator1Level = 0.7F;
    parameters.oscillator2Unison = 11;
    parameters.oscillator2DetuneCents = 53.0F;
    parameters.oscillator2StereoWidth = 0.9F;
    parameters.oscillator2Level = 0.33F;
    parameters.oscillator2Waveform = SynthWaveform::square;
    synth.setParameters(parameters);
    CHECK(synth.parameters().unison == 3);
    CHECK(synth.parameters().oscillator2Unison == 11);
    CHECK(synth.parameters().detuneCents == doctest::Approx(8.0F));
    CHECK(synth.parameters().oscillator2DetuneCents == doctest::Approx(53.0F));
    synth.enable_taps(true);
    synth.noteOn(1, 60, 1.0F);
    std::array<Stereo, 128> block{};
    synth.render(block.data(), static_cast<std::uint32_t>(block.size()));
    const SynthVoiceInfo voice = synth.inspectVoice(0);
    CHECK(voice.active);
    CHECK(std::abs(voice.oscillator1Tap.l) + std::abs(voice.oscillator1Tap.r) > 0.0F);
    CHECK(std::abs(voice.oscillator2Tap.l) + std::abs(voice.oscillator2Tap.r) > 0.0F);
    CHECK(std::abs(voice.oscillator1Tap.l - voice.oscillator1Tap.r) != doctest::Approx(
          std::abs(voice.oscillator2Tap.l - voice.oscillator2Tap.r)));
}
TEST_CASE("subscribed final voice tap matches the one-voice mix without changing PCM") {
    constexpr SynthConfig config{48000.0, 1, 0xACED1234ULL};
    Synthesizer reference(config);
    Synthesizer tapped(config);
    SynthParameters parameters{};
    parameters.attackMs = 0.0F;
    parameters.decayMs = 0.0F;
    parameters.sustain = 1.0F;
    parameters.unison = 3;
    parameters.oscillator2Unison = 2;
    parameters.oscillator1DriftCents = 1.5F;
    parameters.oscillator1DriftHz = 0.7F;
    parameters.filterEnabled = true;
    parameters.filterCutoffHz = 1300.0F;
    parameters.filterResonance = 1.4F;
    parameters.subEnabled = true;
    parameters.subBypassFilter = false;
    parameters.modulationDepths[6][2] = 0.5F; // velocity -> oscillator1_level
    parameters.modulationDepths[6][0] = 2.0F; // velocity -> pitch_semitones
    reference.setParameters(parameters);
    tapped.setParameters(parameters);
    tapped.enable_taps(true);
    reference.noteOn(42, 60, 0.8F);
    tapped.noteOn(42, 60, 0.8F);
    reference.set_note_expression(42, 50.0F, 0.0F, 0.0F);
    tapped.set_note_expression(42, 50.0F, 0.0F, 0.0F);

    Stereo last{};
    for (int frame = 0; frame < 32; ++frame) {
        const Stereo expected = reference.renderSample();
        last = tapped.renderSample();
        CHECK(last.l == expected.l);
        CHECK(last.r == expected.r);
        const SynthVoiceInfo voice = tapped.inspectVoice(0);
        CHECK(voice.voiceOutputTap.l == last.l);
        CHECK(voice.voiceOutputTap.r == last.r);
        CHECK(voice.outputPeak == doctest::Approx(std::max(std::abs(last.l), std::abs(last.r))));
        CHECK(voice.frequencyHz > 0.0F);
        CHECK(voice.targetFrequencyHz == doctest::Approx(261.6255653F).epsilon(1e-6));
        const float expectedFrequencyHz = static_cast<float>(
            440.0 * std::exp2((60.0 - 69.0 + 1.7) / 12.0));
        CHECK(voice.frequencyHz == doctest::Approx(expectedFrequencyHz).epsilon(1e-5));
        CHECK(voice.envelope >= 0.0F);
        CHECK(voice.envelope <= 1.0F);
        CHECK(voice.envelope2 >= 0.0F);
        CHECK(voice.envelope2 <= 1.0F);
        CHECK(voice.phase == voice.oscillatorPhases[0][0]);
        CHECK(voice.modulationContributions[0] == doctest::Approx(1.2F).epsilon(1e-6));
        CHECK(voice.modulationContributions[2] == doctest::Approx(0.4F).epsilon(1e-6));
        CHECK(voice.subPhase >= 0.0F);
        CHECK(voice.subPhase < 1.0F);
        for (const auto& bank : voice.oscillatorPhases) {
            for (const float phase : bank) {
                CHECK(phase >= 0.0F);
                CHECK(phase < 1.0F);
            }
        }
        for (const float phase : voice.voiceLfoPhases) {
            CHECK(phase >= 0.0F);
            CHECK(phase < 1.0F);
        }
    }

    tapped.enable_taps(false);
    const SynthVoiceInfo cleared = tapped.inspectVoice(0);
    CHECK(cleared.voiceOutputTap.l == 0.0F);
    CHECK(cleared.voiceOutputTap.r == 0.0F);
    CHECK(cleared.filterInputTap.l == 0.0F);
    CHECK(cleared.filterOutputTap.r == 0.0F);
    for (int frame = 0; frame < 32; ++frame) {
        const Stereo expected = reference.renderSample();
        const Stereo actual = tapped.renderSample();
        CHECK(actual.l == expected.l);
        CHECK(actual.r == expected.r);
    }
}


TEST_CASE("Sub remains centered and bypasses filter independently of both oscillator banks") {
    Synthesizer dry({48000.0, 1, 91});
    Synthesizer filtered({48000.0, 1, 91});
    SynthParameters parameters{};
    parameters.attackMs = 0.0F;
    parameters.decayMs = 0.0F;
    parameters.sustain = 1.0F;
    parameters.oscillator1Level = 0.0F;
    parameters.oscillator2Level = 0.0F;
    parameters.subLevel = 0.8F;
    parameters.filterEnabled = false;
    dry.setParameters(parameters);
    parameters.filterEnabled = true;
    parameters.filterCutoffHz = 100.0F;
    parameters.filterResonance = 17.0F;
    parameters.filterMode = FilterMode::low_pass_24;
    parameters.filterDriveDb = 18.0F;
    parameters.filterOversample = true;
    parameters.subBypassFilter = true;
    filtered.setParameters(parameters);
    dry.noteOn(5, 36, 1.0F);
    filtered.noteOn(5, 36, 1.0F);
    std::array<Stereo, 128> dryBlock{};
    std::array<Stereo, 128> filteredBlock{};
    dry.render(dryBlock.data(), 128);
    filtered.render(filteredBlock.data(), 128);
    for (std::size_t i = 0; i < dryBlock.size(); ++i) {
        CHECK(dryBlock[i].l == doctest::Approx(dryBlock[i].r));
        CHECK(dryBlock[i].l == doctest::Approx(filteredBlock[i].l));
        CHECK(dryBlock[i].r == doctest::Approx(filteredBlock[i].r));
    }
    CHECK(filtered.inspect().faulted == false);
    CHECK(filtered.inspectVoice(0).effectiveCutoffHz == doctest::Approx(100.0F).epsilon(0.01));
}

TEST_CASE("per-voice SVF lowpass 24, drive and oversampling remain finite and observable") {
    Synthesizer synth({48000.0, 4, 0x9988ULL});
    SynthParameters parameters{};
    parameters.attackMs = 0.0F;
    parameters.decayMs = 0.0F;
    parameters.sustain = 1.0F;
    parameters.unison = 1;
    parameters.detuneCents = 0.0F;
    parameters.filterEnabled = true;
    parameters.filterMode = FilterMode::low_pass_24;
    parameters.filterCutoffHz = 800.0F;
    parameters.filterResonance = 10.0F;
    parameters.filterDriveDb = 12.0F;
    parameters.filterOversample = true;
    parameters.subBypassFilter = false;
    synth.setParameters(parameters);
    synth.enable_taps(true);
    synth.noteOn(88, 84, 1.0F);
    std::array<Stereo, 256> block{};
    synth.render(block.data(), static_cast<std::uint32_t>(block.size()));
    for (const Stereo sample : block) {
        CHECK(std::isfinite(sample.l));
        CHECK(std::isfinite(sample.r));
    }
    const SynthVoiceInfo voice = synth.inspectVoice(0);
    CHECK(voice.effectiveCutoffHz == doctest::Approx(800.0F).epsilon(0.01));
    CHECK(voice.filterInputPeak > 0.0F);
    CHECK(voice.filterOutputPeak > 0.0F);
    CHECK(synth.inspect().faulted == false);
}

TEST_CASE("wavetable binding uses immutable bandlimited mip levels and validates views") {
    constexpr std::size_t tableSize = 256;
    std::array<float, tableSize> sine{};
    for (std::size_t i = 0; i < sine.size(); ++i)
        sine[i] = std::sin(2.0 * 3.14159265358979323846 * static_cast<double>(i) / sine.size());
    const std::array<SynthWavetableLevel, 4> levels{{
        {sine, 64}, {sine, 16}, {sine, 4}, {sine, 1}}};
    Synthesizer synth({48000.0, 2, 3});
    CHECK(synth.bind_wavetable(0, SynthWavetableView{levels}));
    const std::array<SynthWavetableLevel, 2> unsorted{{{sine, 1}, {sine, 16}}};
    CHECK_FALSE(synth.bind_wavetable(1, SynthWavetableView{unsorted}));
    SynthParameters parameters{};
    parameters.waveform = SynthWaveform::wavetable;
    parameters.oscillator2Level = 0.0F;
    parameters.subLevel = 0.0F;
    parameters.unison = 1;
    parameters.attackMs = 0.0F;
    parameters.decayMs = 0.0F;
    parameters.sustain = 1.0F;
    synth.setParameters(parameters);
    synth.enable_taps(true);
    synth.noteOn(1, 60, 1.0F);
    std::array<Stereo, 128> block{};
    synth.render(block.data(), 128);
    CHECK(synth.inspectVoice(0).outputPeak > 0.0F);
    CHECK_FALSE(synth.inspect().nonFiniteOutputSeen);
}

TEST_CASE("128-frame stress render handles 32 voices, 16x2 unison and enabled filter") {
    Synthesizer synth({48000.0, 32, 0xCAFED00DULL});
    SynthParameters parameters{};
    parameters.unison = 16;
    parameters.oscillator2Unison = 16;
    parameters.detuneCents = 35.0F;
    parameters.oscillator2DetuneCents = 58.0F;
    parameters.filterEnabled = true;
    parameters.filterMode = FilterMode::low_pass_24;
    parameters.filterCutoffHz = 2400.0F;
    parameters.filterResonance = 2.0F;
    parameters.attackMs = 0.0F;
    parameters.decayMs = 0.0F;
    parameters.sustain = 1.0F;
    synth.setParameters(parameters);
    for (std::uint64_t i = 0; i < 32; ++i) synth.noteOn(i + 1, static_cast<std::uint8_t>(48 + i), 0.8F);
    std::array<Stereo, 128> block{};
    synth.render(block.data(), 128);
    CHECK(synth.inspect().activeVoices == 32);
    CHECK(synth.inspect().renderedFrames == 128);
    CHECK(synth.inspect().outputPeak > 0.0F);
    CHECK_FALSE(synth.inspect().faulted);
}
