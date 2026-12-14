#include <divisi/synth.hpp>

#include <doctest/doctest.h>

#include <array>
#include <cmath>
#include <cstdint>

using namespace divisi;

TEST_CASE("synth catalog resolves every stable key and separates global from per-note ports") {
    const auto parameters = synthParameterSpecs();
    CHECK(parameters.size() == 160);
    SynthParameter parameter{};
    CHECK(synth_parameter_id("unison", parameter));
    CHECK(parameter == SynthParameter::unison);
    CHECK(synth_parameter_key(parameter) == "unison");
    CHECK(synth_parameter_id("osc2_unison", parameter));
    CHECK(parameter == SynthParameter::oscillator2Unison);
    CHECK(synth_parameter_id("filter_drive_db", parameter));
    CHECK(parameter == SynthParameter::filterDriveDb);
    CHECK(synth_parameter_id("mod_env1_pitch_semitones", parameter));
    CHECK(static_cast<std::uint32_t>(parameter) ==
          static_cast<std::uint32_t>(SynthParameter::modulationDepthBase));
    CHECK(synth_parameter_key(parameter) == "mod_env1_pitch_semitones");
    CHECK_FALSE(synth_parameter_id("not-a-synth-key", parameter));

    const auto sources = synth_modulation_source_specs();
    const auto global = synth_global_modulation_source_specs();
    CHECK(sources.size() == 18);
    CHECK(global.size() == 10);
    CHECK(sources[0].key == "env1");
    CHECK(sources[0].scope == SynthModScope::per_note);
    CHECK(sources[2].key == "lfo1");
    CHECK(sources[2].scope == SynthModScope::global);
    CHECK(global[0].key == "lfo1");
    CHECK(global[2].key == "macro1");
    SynthModSource sourceId{};
    CHECK(synth_modulation_source_id("voice_lfo2", sourceId));
    CHECK(sourceId == SynthModSource::voiceLfo2);
}

TEST_CASE("internal modulation depth, note expression and global tempo LFO are observable") {
    Synthesizer synth({48000.0, 4, 12345});
    SynthParameters parameters{};
    parameters.attackMs = 0.0F;
    parameters.decayMs = 0.0F;
    parameters.sustain = 1.0F;
    parameters.envelope2AttackMs = 0.0F;
    parameters.envelope2DecayMs = 0.0F;
    parameters.envelope2Sustain = 0.6F;
    parameters.modulationDepths[0][static_cast<std::size_t>(SynthModDestination::pitchSemitones)] = 12.0F;
    synth.setParameters(parameters);
    SynthParameter depth{};
    REQUIRE(synth_parameter_id("mod_env1_pitch_semitones", depth));
    CHECK(synth.parameter(depth) == doctest::Approx(12.0));
    synth.noteOn(3, 1001, 60, 0.8F);
    CHECK(synth.modulation_source_value(SynthModSource::env1, 1001) == doctest::Approx(1.0F));
    CHECK(synth.modulation_source_value(SynthModSource::env2, 1001) == doctest::Approx(0.6F));
    synth.set_note_expression(1001, 100.0F, 0.75F, 0.25F);
    CHECK(synth.modulation_source_value(SynthModSource::pressure, 1001) == doctest::Approx(0.75F));
    CHECK(synth.modulation_source_value(SynthModSource::timbre, 1001) == doctest::Approx(0.25F));
    std::array<Stereo, 1> firstSample{};
    synth.render(firstSample.data(), 1);
    CHECK(synth.modulation_source_value(SynthModSource::env1, 1001) == doctest::Approx(1.0F));
    CHECK(synth.inspectVoice(0).modulationContributions[0] == doctest::Approx(12.0F));
    CHECK(synth.inspectVoice(0).frequencyHz == doctest::Approx(
          440.0F * std::exp2((60.0F - 69.0F + 13.0F) / 12.0F)).epsilon(1e-4));

    synth.set_macro(0, 0.73F);
    CHECK(synth.modulation_source_value(SynthModSource::macro1) == doctest::Approx(0.73F));
    synth.setParameter(SynthParameter::lfo1TempoSync, 1.0);
    synth.setParameter(SynthParameter::lfo1PeriodBeats, 1.0);
    synth.set_sync_context(120.0, 0.25);
    CHECK(synth.modulation_source_value(SynthModSource::lfo1) == doctest::Approx(1.0F).epsilon(1e-5));
    const float before = synth.modulation_source_value(SynthModSource::lfo1);
    synth.set_sync_context(120.0, 0.25);
    CHECK(synth.modulation_source_value(SynthModSource::lfo1) == doctest::Approx(before));

    Synthesizer clone({48000.0, 4, 12345});
    clone.copy_state_from(synth);
    std::array<Stereo, 64> a{};
    std::array<Stereo, 64> b{};
    synth.render(a.data(), 64);
    clone.render(b.data(), 64);
    for (std::size_t i = 0; i < a.size(); ++i) {
        CHECK(a[i].l == b[i].l);
        CHECK(a[i].r == b[i].r);
    }
}

TEST_CASE("modern modulation keeps unipolar sources neutral and centers LFO, keytrack, and macros") {
    const SynthConfig config{48000.0, 4, 0xA11CE};
    SynthParameters parameters{};
    parameters.attackMs = 1000.0F;
    parameters.sustain = 1.0F;
    parameters.envelope2AttackMs = 1000.0F;
    parameters.envelope2Sustain = 1.0F;
    // Source rows: env1, env2, lfo1, lfo2, voice LFOs, velocity, keytrack,
    // pressure, timbre, then macros.
    parameters.modulationDepths[0][0] = 2.0F;
    parameters.modulationDepths[1][1] = 2.0F;
    parameters.modulationDepths[2][4] = 1.0F;
    parameters.modulationDepths[2][2] = 1.0F;
    parameters.modulationDepths[6][4] = 1.0F;
    parameters.modulationDepths[7][0] = 1.0F;
    parameters.modulationDepths[8][2] = 1.0F;
    parameters.modulationDepths[9][3] = 1.0F;
    parameters.modulationDepths[10][1] = 1.0F;
    parameters.modulationDepths[11][3] = 1.0F;

    Synthesizer neutral(config);
    neutral.setParameters(parameters);
    neutral.noteOn(1, 63, 0.001F);
    (void)neutral.renderSample();
    const SynthVoiceInfo zero = neutral.inspectVoice(0);
    CHECK(zero.modulationSources[0] == doctest::Approx(0.0F).epsilon(1e-6));
    CHECK(zero.modulationSources[1] == doctest::Approx(0.0F).epsilon(1e-6));
    CHECK(zero.modulationSources[6] == doctest::Approx(0.001F).epsilon(1e-6));
    CHECK(zero.modulationSources[8] == doctest::Approx(0.0F).epsilon(1e-6));
    CHECK(zero.modulationSources[9] == doctest::Approx(0.0F).epsilon(1e-6));
    CHECK(zero.modulationContributions[0] == doctest::Approx(-1.0F / 127.0F).epsilon(0.001));
    CHECK(zero.modulationContributions[1] == doctest::Approx(0.0F).epsilon(0.001));
    CHECK(zero.modulationContributions[2] == doctest::Approx(0.5F).epsilon(1e-6));
    CHECK(zero.modulationContributions[3] == doctest::Approx(0.5F).epsilon(1e-6));
    CHECK(zero.modulationContributions[4] == doctest::Approx(0.001F).epsilon(1e-6));

    Synthesizer modern(config);
    modern.setParameters(parameters);
    modern.noteOn(2, 63, 0.8F);
    modern.set_note_expression(2, 0.0F, 0.75F, 0.25F);
    (void)modern.renderSample();
    const SynthVoiceInfo current = modern.inspectVoice(0);
    CHECK(current.modulationContributions[0] == doctest::Approx(-1.0F / 127.0F).epsilon(1e-6));
    CHECK(current.modulationContributions[2] == doctest::Approx(1.25F).epsilon(1e-6));
    CHECK(current.modulationContributions[3] == doctest::Approx(0.75F).epsilon(1e-6));
    CHECK(current.modulationContributions[4] == doctest::Approx(0.8F).epsilon(1e-6));

    Synthesizer legacy(config);
    legacy.set_legacy_bipolar_modulation(true);
    legacy.setParameters(parameters);
    legacy.noteOn(3, 63, 0.8F);
    legacy.set_note_expression(3, 0.0F, 0.75F, 0.25F);
    (void)legacy.renderSample();
    const SynthVoiceInfo old = legacy.inspectVoice(0);
    CHECK(old.modulationContributions[0] == doctest::Approx(-2.0F - 1.0F / 127.0F).epsilon(1e-6));
    CHECK(old.modulationContributions[1] == doctest::Approx(-2.0F).epsilon(0.001));
    CHECK(old.modulationContributions[2] == doctest::Approx(1.25F).epsilon(1e-6));
    CHECK(old.modulationContributions[3] == doctest::Approx(0.75F).epsilon(1e-6));
    CHECK(old.modulationContributions[4] == doctest::Approx(0.6F).epsilon(1e-6));

    legacy.reset();
    legacy.noteOn(4, 63, 0.8F);
    (void)legacy.renderSample();
    CHECK(legacy.inspectVoice(0).modulationContributions[4] == doctest::Approx(0.6F).epsilon(1e-6));
    Synthesizer restored(config);
    restored.copy_state_from(legacy);
    restored.noteOn(5, 63, 0.8F);
    (void)restored.renderSample();
    CHECK(restored.inspectVoice(1).modulationContributions[4] == doctest::Approx(0.6F).epsilon(0.001));
}

TEST_CASE("neutral unipolar modulation is silent-preserving in modern renders but v1 remains audible") {
    const SynthConfig config{48000.0, 1, 0xB01D};
    SynthParameters plainParameters{};
    plainParameters.unison = 1;
    plainParameters.oscillator2Unison = 1;
    plainParameters.oscillator2Level = 0.0F;
    plainParameters.subEnabled = false;
    plainParameters.waveform = SynthWaveform::sine;
    plainParameters.attackMs = 0.0F;
    plainParameters.decayMs = 0.0F;
    plainParameters.sustain = 1.0F;
    plainParameters.oscillator1PhaseRandom = false;
    SynthParameters modulatedParameters = plainParameters;
    modulatedParameters.modulationDepths[8][0] = 12.0F; // zero pressure -> pitch

    Synthesizer plain(config);
    Synthesizer modern(config);
    Synthesizer legacy(config);
    plain.setParameters(plainParameters);
    modern.setParameters(modulatedParameters);
    legacy.setParameters(modulatedParameters);
    legacy.set_legacy_bipolar_modulation(true);
    plain.noteOn(9, 60, 0.8F);
    modern.noteOn(9, 60, 0.8F);
    legacy.noteOn(9, 60, 0.8F);
    std::array<Stereo, 128> plainPcm{};
    std::array<Stereo, 128> modernPcm{};
    std::array<Stereo, 128> legacyPcm{};
    plain.render(plainPcm.data(), static_cast<std::uint32_t>(plainPcm.size()));
    modern.render(modernPcm.data(), static_cast<std::uint32_t>(modernPcm.size()));
    legacy.render(legacyPcm.data(), static_cast<std::uint32_t>(legacyPcm.size()));
    bool legacyAudiblyDifferent = false;
    for (std::size_t frame = 0; frame < plainPcm.size(); ++frame) {
        CHECK(modernPcm[frame].l == plainPcm[frame].l);
        CHECK(modernPcm[frame].r == plainPcm[frame].r);
        legacyAudiblyDifferent = legacyAudiblyDifferent ||
            legacyPcm[frame].l != plainPcm[frame].l || legacyPcm[frame].r != plainPcm[frame].r;
    }
    CHECK(legacyAudiblyDifferent);
    CHECK(modern.inspectVoice(0).modulationContributions[0] == doctest::Approx(0.0F));
    CHECK(legacy.inspectVoice(0).modulationContributions[0] == doctest::Approx(-12.0F));
    CHECK(modern.inspectVoice(0).frequencyHz == doctest::Approx(261.6255653F).epsilon(1e-5));
    CHECK(legacy.inspectVoice(0).frequencyHz == doctest::Approx(130.8127827F).epsilon(1e-5));
}


TEST_CASE("legato voice stack glides between notes and restores held token") {
    Synthesizer synth({48000.0, 8, 99});
    SynthParameters parameters{};
    parameters.playMode = SynthPlayMode::legato;
    parameters.glideMs = 120.0F;
    parameters.attackMs = 250.0F;
    parameters.decayMs = 0.0F;
    parameters.sustain = 1.0F;
    parameters.releaseMs = 4.0F;
    synth.setParameters(parameters);
    synth.noteOn(2, 11, 48, 0.7F);
    std::array<Stereo, 128> block{};
    synth.render(block.data(), 128);
    const float firstEnvelope = synth.inspectVoice(0).envelope;
    const float oldFrequency = synth.inspectVoice(0).frequencyHz;
    synth.noteOn(2, 12, 72, 0.9F);
    CHECK(synth.inspect().activeVoices == 1);
    CHECK(synth.inspectVoice(0).token == 12);
    CHECK(synth.inspectVoice(0).targetFrequencyHz == doctest::Approx(523.251F).epsilon(1e-4));
    synth.render(block.data(), 128);
    CHECK(synth.inspectVoice(0).frequencyHz > oldFrequency);
    CHECK(synth.inspectVoice(0).frequencyHz < synth.inspectVoice(0).targetFrequencyHz);
    CHECK(synth.inspectVoice(0).envelope > firstEnvelope);
    synth.noteOff(12, 2);
    CHECK(synth.inspectVoice(0).token == 11);
    synth.noteOff(11, 2);
    CHECK(synth.inspectVoice(0).stage == SynthEnvelopeStage::release);
    synth.render(block.data(), 256);
    CHECK(synth.inspect().activeVoices == 0);
}

TEST_CASE("MIDI channels keep independent sustain state and note expression") {
    Synthesizer synth({48000.0, 4, 7});
    SynthParameters parameters{};
    parameters.attackMs = 0.0F;
    parameters.decayMs = 0.0F;
    parameters.sustain = 1.0F;
    parameters.releaseMs = 5.0F;
    synth.setParameters(parameters);
    synth.noteOn(0, 101, 60, 1.0F);
    synth.noteOn(1, 202, 64, 1.0F);
    synth.set_note_expression(101, -50.0F, 0.4F, 0.8F);
    CHECK(synth.inspectVoice(0).channel == 0);
    CHECK(synth.inspectVoice(1).channel == 1);
    CHECK(synth.inspectVoice(0).pressure == doctest::Approx(0.4F));
    CHECK(synth.inspectVoice(0).timbre == doctest::Approx(0.8F));
    synth.set_sustain_pedal(0, true);
    synth.noteOff(101, 0);
    synth.noteOff(202, 1);
    CHECK(synth.inspectVoice(0).sustained);
    CHECK_FALSE(synth.inspectVoice(1).sustained);
    CHECK(synth.inspect().releasingVoices == 1);
    synth.set_sustain_pedal(0, false);
    CHECK(synth.inspect().releasingVoices == 2);
    synth.all_notes_off(0, true);
    CHECK(synth.inspect().activeVoices == 1);
    synth.allNotesOff(true);
    CHECK(synth.inspect().activeVoices == 0);
}

TEST_CASE("explicit arrangement seed is full-width, token-independent, and retained by mono stack") {
    constexpr std::uint64_t stableSeed = 0xF123456789ABCDEFULL;
    SynthParameters parameters{};
    parameters.unison = 5;
    parameters.oscillator2Unison = 4;
    parameters.waveform = SynthWaveform::saw;
    parameters.oscillator2Waveform = SynthWaveform::noise;
    parameters.oscillator1DriftCents = 2.0F;
    parameters.oscillator2DriftCents = 3.0F;
    parameters.attackMs = 0.0F;
    parameters.decayMs = 0.0F;
    parameters.sustain = 1.0F;
    Synthesizer a({48000.0, 1, 1});
    Synthesizer b({48000.0, 1, 0xFFFFFFFFULL});
    a.setParameters(parameters);
    b.setParameters(parameters);
    a.noteOnWithSeed(0, 111, 60, 0.8F, stableSeed);
    b.noteOnWithSeed(0, 999, 60, 0.8F, stableSeed);
    std::array<Stereo, 256> outputA{};
    std::array<Stereo, 256> outputB{};
    a.render(outputA.data(), static_cast<std::uint32_t>(outputA.size()));
    b.render(outputB.data(), static_cast<std::uint32_t>(outputB.size()));
    for (std::size_t i = 0; i < outputA.size(); ++i) {
        CHECK(outputA[i].l == outputB[i].l);
        CHECK(outputA[i].r == outputB[i].r);
    }

    parameters.playMode = SynthPlayMode::mono;
    parameters.oscillator2Waveform = SynthWaveform::saw;
    Synthesizer mono({48000.0, 1, 5});
    Synthesizer reference({48000.0, 1, 5});
    mono.setParameters(parameters);
    reference.setParameters(parameters);
    mono.noteOnWithSeed(0, 1, 48, 0.7F, stableSeed);
    mono.noteOnWithSeed(0, 2, 72, 0.9F, stableSeed + 1U);
    mono.noteOff(2, 0);
    reference.noteOnWithSeed(0, 5000, 48, 0.7F, stableSeed);
    CHECK(mono.inspect().activeVoices == 1);
    CHECK(mono.inspectVoice(0).token == 1);
    CHECK(mono.inspectVoice(0).phase == doctest::Approx(reference.inspectVoice(0).phase));
}

TEST_CASE("explicit seed noise matches the P0 bank-then-lane golden sample") {
    // Independently derived from the P0 mixBits/xorshift noise path for stableSeed
    // 0xE9AC77D43210FEDC, bank 0, lane 0, then center-panned at unity gain.
    constexpr std::uint64_t stableSeed = 0xE9AC77D43210FEDCULL;
    constexpr float expected = -0.0418772772F;

    Synthesizer synth({48000.0, 1, 0xDEADBEEFULL});
    SynthParameters parameters{};
    parameters.level = 1.0F;
    parameters.oscillator1Level = 1.0F;
    parameters.oscillator2Level = 0.0F;
    parameters.unison = 1;
    parameters.stereoWidth = 0.0F;
    parameters.waveform = SynthWaveform::noise;
    parameters.subLevel = 0.0F;
    parameters.attackMs = 0.0F;
    parameters.decayMs = 0.0F;
    parameters.sustain = 1.0F;
    synth.setParameters(parameters);
    synth.noteOnWithSeed(0, 71, 60, 1.0F, stableSeed);
    const Stereo sample = synth.renderSample();
    CHECK(sample.l == doctest::Approx(expected).epsilon(1e-6));
    CHECK(sample.r == doctest::Approx(expected).epsilon(1e-6));
}
