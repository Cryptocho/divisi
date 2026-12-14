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
    reference.set_legacy_bipolar_modulation(true);
    tapped.set_legacy_bipolar_modulation(true);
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

TEST_CASE("selective performance migration preserves held PCM, pedal, and arrangement voices") {
    constexpr NoteToken liveMask = 0x8000000000000000ULL;
    constexpr NoteToken liveToken = liveMask | 0x1234ULL;
    constexpr NoteToken arrangementToken = 0x1234ULL;
    const SynthConfig config{48000.0, 4, 0xC001D00DULL};
    SynthParameters oldParameters{};
    oldParameters.level = 0.82F;
    oldParameters.attackMs = 0.0F;
    oldParameters.decayMs = 0.0F;
    oldParameters.sustain = 0.68F;
    oldParameters.releaseMs = 20.0F;
    oldParameters.unison = 3;
    oldParameters.oscillator2Unison = 2;
    oldParameters.filterEnabled = true;
    oldParameters.filterCutoffHz = 3300.0F;
    oldParameters.filterResonance = 1.2F;
    oldParameters.filterDriveDb = 4.0F;
    oldParameters.subBypassFilter = false;
    SynthParameters newParameters = oldParameters;

    Synthesizer source(config);
    Synthesizer reference(config);
    Synthesizer candidate(config);
    source.setParameters(oldParameters);
    reference.setParameters(oldParameters);
    candidate.setParameters(newParameters);
    source.noteOn(2, liveToken, 60, 0.83F);
    reference.noteOn(2, liveToken, 60, 0.83F);
    source.set_sustain_pedal(2, true);
    reference.set_sustain_pedal(2, true);
    source.noteOff(liveToken, 2);
    reference.noteOff(liveToken, 2);
    candidate.noteOn(1, arrangementToken, 48, 0.74F);
    std::array<Stereo, 128> sourcePreroll{};
    std::array<Stereo, 128> referencePreroll{};
    std::array<Stereo, 128> candidatePreroll{};
    source.render(sourcePreroll.data(), static_cast<std::uint32_t>(sourcePreroll.size()));
    reference.render(referencePreroll.data(), static_cast<std::uint32_t>(referencePreroll.size()));
    candidate.render(candidatePreroll.data(), static_cast<std::uint32_t>(candidatePreroll.size()));
    candidate.enable_taps(true);
    reference.enable_taps(true);

    CHECK(candidate.can_copy_performance_voices_from(source, liveMask, liveMask));
    CHECK(candidate.copy_performance_voices_from(source, liveMask, liveMask));
    CHECK(candidate.inspect().activeVoices == 2);
    CHECK(candidate.inspectVoice(0).token == arrangementToken);
    CHECK(candidate.inspectVoice(1).token == liveToken);
    CHECK(candidate.inspectVoice(1).sustained);
    CHECK_FALSE(candidate.inspectVoice(1).keyDown);
    CHECK(candidate.parameters().level == doctest::Approx(newParameters.level));
    CHECK(candidate.parameters().unison == newParameters.unison);

    candidate.set_sustain_pedal(2, false);
    reference.set_sustain_pedal(2, false);
    CHECK(candidate.inspectVoice(1).stage == SynthEnvelopeStage::release);
    for (int frame = 0; frame < 128; ++frame) {
        const Stereo expected = reference.renderSample();
        (void)candidate.renderSample();
        const SynthVoiceInfo live = candidate.inspectVoice(1);
        CHECK(live.active);
        CHECK(live.voiceOutputTap.l == expected.l);
        CHECK(live.voiceOutputTap.r == expected.r);
    }
    CHECK(candidate.inspectVoice(0).active);
    CHECK(candidate.inspectVoice(1).active);
    for (int frame = 0; frame < 1024; ++frame) {
        (void)reference.renderSample();
        (void)candidate.renderSample();
    }
    CHECK_FALSE(candidate.inspectVoice(1).active);
    CHECK(candidate.inspectVoice(0).active);
    CHECK(candidate.inspectVoice(0).token == arrangementToken);
    CHECK(candidate.inspect().activeVoices == 1);
}

TEST_CASE("performance migration replaces matching tokens and is idempotent") {
    constexpr NoteToken liveMask = 0x8000000000000000ULL;
    constexpr NoteToken liveToken = liveMask | 0x55ULL;
    constexpr NoteToken staleToken = liveMask | 0x99ULL;
    constexpr NoteToken arrangementToken = 7;
    const SynthConfig config{48000.0, 3, 0x515151ULL};
    SynthParameters sourceParameters{};
    sourceParameters.level = 0.91F;
    SynthParameters targetParameters{};
    targetParameters.level = 0.36F;
    targetParameters.attackMs = 0.0F;
    targetParameters.decayMs = 0.0F;
    targetParameters.sustain = 1.0F;
    Synthesizer source(config);
    Synthesizer candidate(config);
    source.setParameters(sourceParameters);
    candidate.setParameters(targetParameters);
    source.noteOn(2, liveToken, 70, 0.78F);
    candidate.noteOn(1, arrangementToken, 47, 0.67F);
    candidate.noteOn(0, staleToken, 58, 0.9F);
    candidate.set_sustain_pedal(0, true);
    std::array<Stereo, 32> sourcePreroll{};
    std::array<Stereo, 32> candidatePreroll{};
    source.render(sourcePreroll.data(), static_cast<std::uint32_t>(sourcePreroll.size()));
    candidate.render(candidatePreroll.data(), static_cast<std::uint32_t>(candidatePreroll.size()));
    const SynthVoiceInfo arrangementBefore = candidate.inspectVoice(0);

    CHECK(candidate.can_copy_performance_voices_from(source, liveMask, liveMask));
    CHECK(candidate.copy_performance_voices_from(source, liveMask, liveMask));
    CHECK(candidate.inspect().activeVoices == 2);
    CHECK(candidate.inspectVoice(0).token == arrangementToken);
    CHECK(candidate.inspectVoice(0).phase == arrangementBefore.phase);
    CHECK(candidate.inspectVoice(1).token == liveToken);
    CHECK(candidate.inspectVoice(1).token != staleToken);
    CHECK(candidate.parameters().level == doctest::Approx(targetParameters.level));

    Synthesizer afterFirstCopy(config);
    afterFirstCopy.copy_state_from(candidate);
    CHECK(candidate.can_copy_performance_voices_from(source, liveMask, liveMask));
    CHECK(candidate.copy_performance_voices_from(source, liveMask, liveMask));
    std::array<Stereo, 32> repeated{};
    std::array<Stereo, 32> baseline{};
    candidate.render(repeated.data(), static_cast<std::uint32_t>(repeated.size()));
    afterFirstCopy.render(baseline.data(), static_cast<std::uint32_t>(baseline.size()));
    for (std::size_t i = 0; i < repeated.size(); ++i) {
        CHECK(repeated[i].l == baseline[i].l);
        CHECK(repeated[i].r == baseline[i].r);
    }
    CHECK(candidate.parameters().level == doctest::Approx(targetParameters.level));

    Synthesizer emptySource(config);
    CHECK(candidate.can_copy_performance_voices_from(emptySource, liveMask, liveMask));
    CHECK(candidate.copy_performance_voices_from(emptySource, liveMask, liveMask));
    CHECK(candidate.inspect().activeVoices == 1);
    CHECK(candidate.inspectVoice(0).token == arrangementToken);
    candidate.noteOn(0, 31, 52, 0.7F);
    candidate.noteOff(31, 0);
    const SynthVoiceInfo pedalCheck = candidate.inspectVoice(1);
    CHECK(pedalCheck.token == 31);
    CHECK_FALSE(pedalCheck.sustained);
    CHECK(pedalCheck.stage == SynthEnvelopeStage::release);
}

TEST_CASE("performance migration preflight rejects insufficient slots, pedal collisions, and sample-rate mismatch atomically") {
    constexpr NoteToken liveMask = 0x8000000000000000ULL;
    constexpr NoteToken liveA = liveMask | 0x11ULL;
    constexpr NoteToken liveB = liveMask | 0x22ULL;
    const SynthConfig smallConfig{48000.0, 2, 0x717171ULL};
    Synthesizer twoLives(smallConfig);
    twoLives.noteOn(1, liveA, 60, 0.8F);
    twoLives.noteOn(2, liveB, 64, 0.8F);
    Synthesizer fullCandidate(smallConfig);
    fullCandidate.noteOn(1, 11, 48, 0.7F);
    fullCandidate.noteOn(2, liveMask | 0x33ULL, 55, 0.7F);
    Synthesizer fullBefore(smallConfig);
    fullBefore.copy_state_from(fullCandidate);
    CHECK_FALSE(fullCandidate.can_copy_performance_voices_from(twoLives, liveMask, liveMask));
    CHECK_FALSE(fullCandidate.copy_performance_voices_from(twoLives, liveMask, liveMask));
    std::array<Stereo, 64> fullActual{};
    std::array<Stereo, 64> fullExpected{};
    fullCandidate.render(fullActual.data(), static_cast<std::uint32_t>(fullActual.size()));
    fullBefore.render(fullExpected.data(), static_cast<std::uint32_t>(fullExpected.size()));
    for (std::size_t i = 0; i < fullActual.size(); ++i) {
        CHECK(fullActual[i].l == fullExpected[i].l);
        CHECK(fullActual[i].r == fullExpected[i].r);
    }

    Synthesizer pedalSource({48000.0, 2, 0x818181ULL});
    Synthesizer pedalCandidate({48000.0, 2, 0x818181ULL});
    pedalSource.noteOn(0, liveA, 60, 0.8F);
    pedalSource.set_sustain_pedal(0, true);
    pedalCandidate.noteOn(0, 12, 48, 0.7F);
    Synthesizer pedalBefore({48000.0, 2, 0x818181ULL});
    pedalBefore.copy_state_from(pedalCandidate);
    CHECK_FALSE(pedalCandidate.can_copy_performance_voices_from(pedalSource, liveMask, liveMask));
    CHECK_FALSE(pedalCandidate.copy_performance_voices_from(pedalSource, liveMask, liveMask));
    std::array<Stereo, 64> pedalActual{};
    std::array<Stereo, 64> pedalExpected{};
    pedalCandidate.render(pedalActual.data(), static_cast<std::uint32_t>(pedalActual.size()));
    pedalBefore.render(pedalExpected.data(), static_cast<std::uint32_t>(pedalExpected.size()));
    for (std::size_t i = 0; i < pedalActual.size(); ++i) {
        CHECK(pedalActual[i].l == pedalExpected[i].l);
        CHECK(pedalActual[i].r == pedalExpected[i].r);
    }

    Synthesizer rateSource({48000.0, 1, 0x919191ULL});
    Synthesizer rateCandidate({44100.0, 2, 0x919191ULL});
    rateSource.noteOn(0, liveA, 60, 0.8F);
    rateCandidate.noteOn(0, 13, 48, 0.7F);
    Synthesizer rateBefore({44100.0, 2, 0x919191ULL});
    rateBefore.copy_state_from(rateCandidate);
    CHECK_FALSE(rateCandidate.can_copy_performance_voices_from(rateSource, liveMask, liveMask));
    CHECK_FALSE(rateCandidate.copy_performance_voices_from(rateSource, liveMask, liveMask));
    std::array<Stereo, 32> rateActual{};
    std::array<Stereo, 32> rateExpected{};
    rateCandidate.render(rateActual.data(), static_cast<std::uint32_t>(rateActual.size()));
    rateBefore.render(rateExpected.data(), static_cast<std::uint32_t>(rateExpected.size()));
    for (std::size_t i = 0; i < rateActual.size(); ++i) {
        CHECK(rateActual[i].l == rateExpected[i].l);
        CHECK(rateActual[i].r == rateExpected[i].r);
    }
}

TEST_CASE("empty performance migration is a bitwise no-op") {
    constexpr NoteToken liveMask = 0x8000000000000000ULL;
    const SynthConfig targetConfig{48000.0, 2, 0xA1A1A1ULL};
    Synthesizer emptySource({44100.0, 2, 0xA1A1A1ULL});
    Synthesizer candidate(targetConfig);
    candidate.noteOn(1, 25, 55, 0.9F);
    std::array<Stereo, 32> preroll{};
    candidate.render(preroll.data(), static_cast<std::uint32_t>(preroll.size()));
    Synthesizer before(targetConfig);
    before.copy_state_from(candidate);
    CHECK(candidate.can_copy_performance_voices_from(emptySource, liveMask, liveMask));
    CHECK(candidate.copy_performance_voices_from(emptySource, liveMask, liveMask));
    std::array<Stereo, 64> actual{};
    std::array<Stereo, 64> expected{};
    candidate.render(actual.data(), static_cast<std::uint32_t>(actual.size()));
    before.render(expected.data(), static_cast<std::uint32_t>(expected.size()));
    for (std::size_t i = 0; i < actual.size(); ++i) {
        CHECK(actual[i].l == expected[i].l);
        CHECK(actual[i].r == expected[i].r);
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
