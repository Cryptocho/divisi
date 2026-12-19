#include <divisi/synth.hpp>

#include "../catalog/synth_parameters_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>

namespace divisi {
namespace {
[[nodiscard]] float clampValue(float value, float low, float high, float fallback) noexcept {
    return std::isfinite(value) ? std::clamp(value, low, high) : fallback;
}
[[nodiscard]] bool asBool(double value) noexcept { return std::isfinite(value) && value >= 0.5; }
[[nodiscard]] SynthWaveform waveformValue(SynthWaveform value) noexcept {
    return static_cast<std::uint8_t>(value) <= static_cast<std::uint8_t>(SynthWaveform::wavetable)
        ? value : SynthWaveform::saw;
}
[[nodiscard]] SynthDetuneDistribution distributionValue(SynthDetuneDistribution value) noexcept {
    return static_cast<std::uint8_t>(value) <= static_cast<std::uint8_t>(SynthDetuneDistribution::random)
        ? value : SynthDetuneDistribution::linear;
}
[[nodiscard]] SynthLfoWaveform lfoWaveformValue(SynthLfoWaveform value) noexcept {
    return static_cast<std::uint8_t>(value) <= static_cast<std::uint8_t>(SynthLfoWaveform::square)
        ? value : SynthLfoWaveform::sine;
}
} // namespace

void Synthesizer::setParameters(const SynthParameters& input) noexcept {
    const SynthPlayMode previousMode = parameters_.playMode;
    parameters_.level = clampValue(input.level, 0.0F, 2.0F, 0.72F);
    parameters_.unison = static_cast<std::uint8_t>(std::clamp<unsigned>(input.unison, 1U, 16U));
    parameters_.detuneCents = clampValue(input.detuneCents, 0.0F, 100.0F, 22.0F);
    parameters_.stereoWidth = clampValue(input.stereoWidth, 0.0F, 1.0F, 0.82F);
    parameters_.attackMs = clampValue(input.attackMs, 0.0F, 10000.0F, 24.0F);
    parameters_.decayMs = clampValue(input.decayMs, 0.0F, 10000.0F, 180.0F);
    parameters_.sustain = clampValue(input.sustain, 0.0F, 1.0F, 0.78F);
    parameters_.releaseMs = clampValue(input.releaseMs, 0.0F, 30000.0F, 420.0F);
    parameters_.subLevel = clampValue(input.subLevel, 0.0F, 1.0F, 0.28F);
    parameters_.subOctaves = clampValue(input.subOctaves, 0.0F, 4.0F, 1.0F);
    parameters_.pitchEnvSemitones = clampValue(input.pitchEnvSemitones, -48.0F, 48.0F, 0.0F);
    parameters_.pitchEnvDecayMs = clampValue(input.pitchEnvDecayMs, 0.0F, 2000.0F, 120.0F);
    parameters_.oscillator2Level = clampValue(input.oscillator2Level, 0.0F, 1.0F, 0.22F);
    parameters_.waveform = waveformValue(input.waveform);
    parameters_.oscillator2Waveform = waveformValue(input.oscillator2Waveform);
    parameters_.oscillator1Level = clampValue(input.oscillator1Level, 0.0F, 2.0F, 1.0F);
    parameters_.oscillator1Pan = clampValue(input.oscillator1Pan, -1.0F, 1.0F, 0.0F);
    parameters_.oscillator1PhaseStart = clampValue(input.oscillator1PhaseStart, 0.0F, 1.0F, 0.0F);
    parameters_.oscillator1PhaseRandom = input.oscillator1PhaseRandom;
    parameters_.oscillator1PhaseRetrigger = input.oscillator1PhaseRetrigger;
    parameters_.oscillator1VolumeSpread = clampValue(input.oscillator1VolumeSpread, 0.0F, 1.0F, 0.0F);
    parameters_.oscillator1DetuneDistribution = distributionValue(input.oscillator1DetuneDistribution);
    parameters_.oscillator1DriftCents = clampValue(input.oscillator1DriftCents, 0.0F, 10.0F, 0.0F);
    parameters_.oscillator1DriftHz = clampValue(input.oscillator1DriftHz, 0.0F, 5.0F, 0.25F);
    parameters_.wavetableIndex = std::min<std::uint8_t>(input.wavetableIndex, 15U);
    parameters_.oscillator2Unison = static_cast<std::uint8_t>(std::clamp<unsigned>(input.oscillator2Unison, 1U, 16U));
    parameters_.oscillator2DetuneCents = clampValue(input.oscillator2DetuneCents, 0.0F, 100.0F, 22.0F);
    parameters_.oscillator2StereoWidth = clampValue(input.oscillator2StereoWidth, 0.0F, 1.0F, 0.82F);
    parameters_.oscillator2Pan = clampValue(input.oscillator2Pan, -1.0F, 1.0F, 0.0F);
    parameters_.oscillator2PhaseStart = clampValue(input.oscillator2PhaseStart, 0.0F, 1.0F, 0.0F);
    parameters_.oscillator2PhaseRandom = input.oscillator2PhaseRandom;
    parameters_.oscillator2PhaseRetrigger = input.oscillator2PhaseRetrigger;
    parameters_.oscillator2VolumeSpread = clampValue(input.oscillator2VolumeSpread, 0.0F, 1.0F, 0.0F);
    parameters_.oscillator2DetuneDistribution = distributionValue(input.oscillator2DetuneDistribution);
    parameters_.oscillator2DriftCents = clampValue(input.oscillator2DriftCents, 0.0F, 10.0F, 0.0F);
    parameters_.oscillator2DriftHz = clampValue(input.oscillator2DriftHz, 0.0F, 5.0F, 0.25F);
    parameters_.oscillator2WavetableIndex = std::min<std::uint8_t>(input.oscillator2WavetableIndex, 15U);
    parameters_.envelope2AttackMs = clampValue(input.envelope2AttackMs, 0.0F, 10000.0F, 0.0F);
    parameters_.envelope2DecayMs = clampValue(input.envelope2DecayMs, 0.0F, 10000.0F, 0.0F);
    parameters_.envelope2Sustain = clampValue(input.envelope2Sustain, 0.0F, 1.0F, 0.0F);
    parameters_.envelope2ReleaseMs = clampValue(input.envelope2ReleaseMs, 0.0F, 30000.0F, 200.0F);
    for (std::size_t i = 0; i < 2; ++i) {
        parameters_.lfo[i].rateHz = clampValue(input.lfo[i].rateHz, 0.01F, 20.0F, 1.0F);
        parameters_.lfo[i].tempoSync = input.lfo[i].tempoSync;
        parameters_.lfo[i].periodBeats = clampValue(input.lfo[i].periodBeats, 0.0625F, 32.0F, 1.0F);
        parameters_.lfo[i].waveform = lfoWaveformValue(input.lfo[i].waveform);
        parameters_.lfo[i].voiceSync = input.lfo[i].voiceSync;
    }
    parameters_.filterEnabled = input.filterEnabled;
    parameters_.filterCutoffHz = clampValue(input.filterCutoffHz, 10.0F, 20000.0F, 12000.0F);
    parameters_.filterResonance = clampValue(input.filterResonance, 0.1F, 18.0F, 0.70710678F);
    parameters_.filterMode = static_cast<FilterMode>(std::min<std::uint8_t>(static_cast<std::uint8_t>(input.filterMode), 4U));
    parameters_.filterDriveDb = clampValue(input.filterDriveDb, 0.0F, 36.0F, 0.0F);
    parameters_.filterOversample = input.filterOversample;
    parameters_.subEnabled = input.subEnabled;
    parameters_.subBypassFilter = input.subBypassFilter;
    parameters_.playMode = static_cast<SynthPlayMode>(std::min<std::uint8_t>(static_cast<std::uint8_t>(input.playMode), 2U));
    parameters_.glideMs = clampValue(input.glideMs, 0.0F, 2000.0F, 0.0F);
    parameters_.pitchBendRange = clampValue(input.pitchBendRange, 0.0F, 48.0F, 2.0F);
    for (std::size_t i = 0; i < parameters_.macros.size(); ++i)
        parameters_.macros[i] = clampValue(input.macros[i], 0.0F, 1.0F, 0.5F);
    for (std::size_t source = 0; source < kSynthModSourceCount; ++source)
        for (std::size_t destination = 0; destination < kSynthModDestinationCount; ++destination)
            parameters_.modulationDepths[source][destination] = clampValue(
                input.modulationDepths[source][destination],
                static_cast<float>(detail::synth_modulation_destination_min(destination)),
                static_cast<float>(detail::synth_modulation_destination_max(destination)), 0.0F);
    refreshOscillatorRatios();
    for (std::size_t i = 0; i < maxVoices_; ++i) {
        if (voices_[i].active) {
            voices_[i].filter.set_cutoff(parameters_.filterCutoffHz);
            voices_[i].filter.set_resonance(parameters_.filterResonance);
            voices_[i].filter.set_mode(parameters_.filterMode);
            (void)voices_[i].filter.set_parameter(ParameterId::filter_drive_db, parameters_.filterDriveDb);
            (void)voices_[i].filter.set_parameter(ParameterId::filter_oversample, parameters_.filterOversample ? 1.0F : 0.0F);
        }
    }
    if (previousMode != parameters_.playMode) updateMonoTop(false);
}

SynthParameters Synthesizer::parameters() const noexcept { return parameters_; }

void Synthesizer::setParameter(SynthParameter id, double value) noexcept {
    using P = SynthParameter;
    const SynthPlayMode previousMode = parameters_.playMode;
    const float v = std::isfinite(value) ? static_cast<float>(std::clamp(value, -1000000.0, 1000000.0)) : 0.0F;
    const auto discrete = static_cast<long>(std::lround(v));
    bool refresh = false;
    switch (id) {
    case SynthParameter::level: parameters_.level = clampValue(v, 0, 2, 0.72F); break;
    case SynthParameter::unison: parameters_.unison = static_cast<std::uint8_t>(std::clamp(discrete, 1L, 16L)); refresh = true; break;
    case SynthParameter::detuneCents: parameters_.detuneCents = clampValue(v, 0, 100, 22); refresh = true; break;
    case SynthParameter::stereoWidth: parameters_.stereoWidth = clampValue(v, 0, 1, 0.82F); refresh = true; break;
    case SynthParameter::attackMs: parameters_.attackMs = clampValue(v, 0, 10000, 24); break;
    case SynthParameter::decayMs: parameters_.decayMs = clampValue(v, 0, 10000, 180); break;
    case SynthParameter::sustain: parameters_.sustain = clampValue(v, 0, 1, 0.78F); break;
    case SynthParameter::releaseMs: parameters_.releaseMs = clampValue(v, 0, 30000, 420); break;
    case SynthParameter::subLevel: parameters_.subLevel = clampValue(v, 0, 1, 0.28F); break;
    case SynthParameter::subOctaves: parameters_.subOctaves = clampValue(v, 0, 4, 1); refresh = true; break;
    case SynthParameter::oscillator2Level: parameters_.oscillator2Level = clampValue(v, 0, 1, 0.22F); break;
    case SynthParameter::waveform: parameters_.waveform = static_cast<SynthWaveform>(std::clamp(discrete, 0L, 5L)); break;
    case SynthParameter::oscillator2Waveform: parameters_.oscillator2Waveform = static_cast<SynthWaveform>(std::clamp(discrete, 0L, 5L)); break;
    case SynthParameter::pitchEnvSemitones: parameters_.pitchEnvSemitones = clampValue(v, -48, 48, 0); break;
    case SynthParameter::pitchEnvDecayMs: parameters_.pitchEnvDecayMs = clampValue(v, 0, 2000, 120); break;
    case SynthParameter::oscillator1Level: parameters_.oscillator1Level = clampValue(v, 0, 2, 1); break;
    case SynthParameter::oscillator1Pan: parameters_.oscillator1Pan = clampValue(v, -1, 1, 0); refresh = true; break;
    case SynthParameter::oscillator1PhaseStart: parameters_.oscillator1PhaseStart = clampValue(v, 0, 1, 0); break;
    case SynthParameter::oscillator1PhaseRandom: parameters_.oscillator1PhaseRandom = asBool(v); break;
    case SynthParameter::oscillator1PhaseRetrigger: parameters_.oscillator1PhaseRetrigger = asBool(v); break;
    case SynthParameter::oscillator1VolumeSpread: parameters_.oscillator1VolumeSpread = clampValue(v, 0, 1, 0); refresh = true; break;
    case SynthParameter::oscillator1DetuneDistribution: parameters_.oscillator1DetuneDistribution = static_cast<SynthDetuneDistribution>(std::clamp(discrete, 0L, 2L)); refresh = true; break;
    case SynthParameter::oscillator1DriftCents: parameters_.oscillator1DriftCents = clampValue(v, 0, 10, 0); break;
    case SynthParameter::oscillator1DriftHz: parameters_.oscillator1DriftHz = clampValue(v, 0, 5, 0.25F); break;
    case SynthParameter::wavetableIndex: parameters_.wavetableIndex = static_cast<std::uint8_t>(std::clamp(discrete, 0L, 15L)); break;
    case SynthParameter::oscillator2Unison: parameters_.oscillator2Unison = static_cast<std::uint8_t>(std::clamp(discrete, 1L, 16L)); refresh = true; break;
    case SynthParameter::oscillator2DetuneCents: parameters_.oscillator2DetuneCents = clampValue(v, 0, 100, 22); refresh = true; break;
    case SynthParameter::oscillator2StereoWidth: parameters_.oscillator2StereoWidth = clampValue(v, 0, 1, 0.82F); refresh = true; break;
    case SynthParameter::oscillator2Pan: parameters_.oscillator2Pan = clampValue(v, -1, 1, 0); refresh = true; break;
    case SynthParameter::oscillator2PhaseStart: parameters_.oscillator2PhaseStart = clampValue(v, 0, 1, 0); break;
    case SynthParameter::oscillator2PhaseRandom: parameters_.oscillator2PhaseRandom = asBool(v); break;
    case SynthParameter::oscillator2PhaseRetrigger: parameters_.oscillator2PhaseRetrigger = asBool(v); break;
    case SynthParameter::oscillator2VolumeSpread: parameters_.oscillator2VolumeSpread = clampValue(v, 0, 1, 0); refresh = true; break;
    case SynthParameter::oscillator2DetuneDistribution: parameters_.oscillator2DetuneDistribution = static_cast<SynthDetuneDistribution>(std::clamp(discrete, 0L, 2L)); refresh = true; break;
    case SynthParameter::oscillator2DriftCents: parameters_.oscillator2DriftCents = clampValue(v, 0, 10, 0); break;
    case SynthParameter::oscillator2DriftHz: parameters_.oscillator2DriftHz = clampValue(v, 0, 5, 0.25F); break;
    case SynthParameter::oscillator2WavetableIndex: parameters_.oscillator2WavetableIndex = static_cast<std::uint8_t>(std::clamp(discrete, 0L, 15L)); break;
    case SynthParameter::envelope2AttackMs: parameters_.envelope2AttackMs = clampValue(v, 0, 10000, 0); break;
    case SynthParameter::envelope2DecayMs: parameters_.envelope2DecayMs = clampValue(v, 0, 10000, 0); break;
    case SynthParameter::envelope2Sustain: parameters_.envelope2Sustain = clampValue(v, 0, 1, 0); break;
    case SynthParameter::envelope2ReleaseMs: parameters_.envelope2ReleaseMs = clampValue(v, 0, 30000, 200); break;
    case SynthParameter::lfo1RateHz: parameters_.lfo[0].rateHz = clampValue(v, 0.01F, 20, 1); break;
    case SynthParameter::lfo1TempoSync: parameters_.lfo[0].tempoSync = asBool(v); break;
    case SynthParameter::lfo1PeriodBeats: parameters_.lfo[0].periodBeats = clampValue(v, 0.0625F, 32, 1); break;
    case SynthParameter::lfo1Waveform: parameters_.lfo[0].waveform = static_cast<SynthLfoWaveform>(std::clamp(discrete, 0L, 3L)); break;
    case SynthParameter::lfo1VoiceSync: parameters_.lfo[0].voiceSync = asBool(v); break;
    case SynthParameter::lfo2RateHz: parameters_.lfo[1].rateHz = clampValue(v, 0.01F, 20, 1); break;
    case SynthParameter::lfo2TempoSync: parameters_.lfo[1].tempoSync = asBool(v); break;
    case SynthParameter::lfo2PeriodBeats: parameters_.lfo[1].periodBeats = clampValue(v, 0.0625F, 32, 1); break;
    case SynthParameter::lfo2Waveform: parameters_.lfo[1].waveform = static_cast<SynthLfoWaveform>(std::clamp(discrete, 0L, 3L)); break;
    case SynthParameter::lfo2VoiceSync: parameters_.lfo[1].voiceSync = asBool(v); break;
    case SynthParameter::filterEnabled: parameters_.filterEnabled = asBool(v); break;
    case SynthParameter::filterCutoffHz: parameters_.filterCutoffHz = clampValue(v, 10, 20000, 12000); break;
    case SynthParameter::filterResonance: parameters_.filterResonance = clampValue(v, 0.1F, 18, 0.70710678F); break;
    case SynthParameter::filterMode: parameters_.filterMode = static_cast<FilterMode>(std::clamp(discrete, 0L, 4L)); break;
    case SynthParameter::filterDriveDb: parameters_.filterDriveDb = clampValue(v, 0, 36, 0); break;
    case SynthParameter::filterOversample: parameters_.filterOversample = asBool(v); break;
    case SynthParameter::subEnabled: parameters_.subEnabled = asBool(v); break;
    case SynthParameter::subBypassFilter: parameters_.subBypassFilter = asBool(v); break;
    case SynthParameter::playMode: parameters_.playMode = static_cast<SynthPlayMode>(std::clamp(discrete, 0L, 2L)); break;
    case SynthParameter::glideMs: parameters_.glideMs = clampValue(v, 0, 2000, 0); break;
    case SynthParameter::pitchBendRange: parameters_.pitchBendRange = clampValue(v, 0, 48, 2); break;
    case SynthParameter::macro1: case SynthParameter::macro2: case SynthParameter::macro3: case SynthParameter::macro4:
    case SynthParameter::macro5: case SynthParameter::macro6: case SynthParameter::macro7: case SynthParameter::macro8: {
        const auto index = static_cast<std::size_t>(static_cast<std::uint32_t>(id) - static_cast<std::uint32_t>(SynthParameter::macro1));
        parameters_.macros[index] = clampValue(v, 0, 1, 0.5F); break;
    }
    default: {
        const std::uint32_t raw = static_cast<std::uint32_t>(id);
        const std::uint32_t base = static_cast<std::uint32_t>(SynthParameter::modulationDepthBase);
        const std::uint32_t count = static_cast<std::uint32_t>(kSynthModSourceCount * kSynthModDestinationCount);
        if (raw >= base && raw < base + count) {
            const std::size_t index = raw - base;
            const std::size_t source = index / kSynthModDestinationCount;
            const std::size_t destination = index % kSynthModDestinationCount;
            parameters_.modulationDepths[source][destination] = clampValue(
                v, static_cast<float>(detail::synth_modulation_destination_min(destination)),
                static_cast<float>(detail::synth_modulation_destination_max(destination)), 0);
        }
        break;
    }
    }
    if (refresh) refreshOscillatorRatios();
    if (id == P::filterResonance || id == P::filterMode || id == P::filterDriveDb ||
        id == P::filterOversample || id == P::filterCutoffHz) {
        for (std::size_t i = 0; i < maxVoices_; ++i) {
            if (!voices_[i].active) continue;
            if (id == P::filterResonance) voices_[i].filter.set_resonance(parameters_.filterResonance);
            else if (id == P::filterMode) voices_[i].filter.set_mode(parameters_.filterMode);
            else if (id == P::filterDriveDb)
                (void)voices_[i].filter.set_parameter(ParameterId::filter_drive_db, parameters_.filterDriveDb);
            else if (id == P::filterOversample)
                (void)voices_[i].filter.set_parameter(ParameterId::filter_oversample, parameters_.filterOversample ? 1.0F : 0.0F);
            else voices_[i].filter.set_cutoff(parameters_.filterCutoffHz);
        }
    }
    if (previousMode != parameters_.playMode) updateMonoTop(false);
}

double Synthesizer::parameter(SynthParameter id) const noexcept {
    switch (id) {
    case SynthParameter::level: return parameters_.level;
    case SynthParameter::unison: return parameters_.unison;
    case SynthParameter::detuneCents: return parameters_.detuneCents;
    case SynthParameter::stereoWidth: return parameters_.stereoWidth;
    case SynthParameter::attackMs: return parameters_.attackMs;
    case SynthParameter::decayMs: return parameters_.decayMs;
    case SynthParameter::sustain: return parameters_.sustain;
    case SynthParameter::releaseMs: return parameters_.releaseMs;
    case SynthParameter::subLevel: return parameters_.subLevel;
    case SynthParameter::subOctaves: return parameters_.subOctaves;
    case SynthParameter::oscillator2Level: return parameters_.oscillator2Level;
    case SynthParameter::waveform: return static_cast<double>(parameters_.waveform);
    case SynthParameter::oscillator2Waveform: return static_cast<double>(parameters_.oscillator2Waveform);
    case SynthParameter::pitchEnvSemitones: return parameters_.pitchEnvSemitones;
    case SynthParameter::pitchEnvDecayMs: return parameters_.pitchEnvDecayMs;
    case SynthParameter::oscillator1Level: return parameters_.oscillator1Level;
    case SynthParameter::oscillator1Pan: return parameters_.oscillator1Pan;
    case SynthParameter::oscillator1PhaseStart: return parameters_.oscillator1PhaseStart;
    case SynthParameter::oscillator1PhaseRandom: return parameters_.oscillator1PhaseRandom;
    case SynthParameter::oscillator1PhaseRetrigger: return parameters_.oscillator1PhaseRetrigger;
    case SynthParameter::oscillator1VolumeSpread: return parameters_.oscillator1VolumeSpread;
    case SynthParameter::oscillator1DetuneDistribution: return static_cast<double>(parameters_.oscillator1DetuneDistribution);
    case SynthParameter::oscillator1DriftCents: return parameters_.oscillator1DriftCents;
    case SynthParameter::oscillator1DriftHz: return parameters_.oscillator1DriftHz;
    case SynthParameter::wavetableIndex: return parameters_.wavetableIndex;
    case SynthParameter::oscillator2Unison: return parameters_.oscillator2Unison;
    case SynthParameter::oscillator2DetuneCents: return parameters_.oscillator2DetuneCents;
    case SynthParameter::oscillator2StereoWidth: return parameters_.oscillator2StereoWidth;
    case SynthParameter::oscillator2Pan: return parameters_.oscillator2Pan;
    case SynthParameter::oscillator2PhaseStart: return parameters_.oscillator2PhaseStart;
    case SynthParameter::oscillator2PhaseRandom: return parameters_.oscillator2PhaseRandom;
    case SynthParameter::oscillator2PhaseRetrigger: return parameters_.oscillator2PhaseRetrigger;
    case SynthParameter::oscillator2VolumeSpread: return parameters_.oscillator2VolumeSpread;
    case SynthParameter::oscillator2DetuneDistribution: return static_cast<double>(parameters_.oscillator2DetuneDistribution);
    case SynthParameter::oscillator2DriftCents: return parameters_.oscillator2DriftCents;
    case SynthParameter::oscillator2DriftHz: return parameters_.oscillator2DriftHz;
    case SynthParameter::oscillator2WavetableIndex: return parameters_.oscillator2WavetableIndex;
    case SynthParameter::envelope2AttackMs: return parameters_.envelope2AttackMs;
    case SynthParameter::envelope2DecayMs: return parameters_.envelope2DecayMs;
    case SynthParameter::envelope2Sustain: return parameters_.envelope2Sustain;
    case SynthParameter::envelope2ReleaseMs: return parameters_.envelope2ReleaseMs;
    case SynthParameter::lfo1RateHz: return parameters_.lfo[0].rateHz;
    case SynthParameter::lfo1TempoSync: return parameters_.lfo[0].tempoSync;
    case SynthParameter::lfo1PeriodBeats: return parameters_.lfo[0].periodBeats;
    case SynthParameter::lfo1Waveform: return static_cast<double>(parameters_.lfo[0].waveform);
    case SynthParameter::lfo1VoiceSync: return parameters_.lfo[0].voiceSync;
    case SynthParameter::lfo2RateHz: return parameters_.lfo[1].rateHz;
    case SynthParameter::lfo2TempoSync: return parameters_.lfo[1].tempoSync;
    case SynthParameter::lfo2PeriodBeats: return parameters_.lfo[1].periodBeats;
    case SynthParameter::lfo2Waveform: return static_cast<double>(parameters_.lfo[1].waveform);
    case SynthParameter::lfo2VoiceSync: return parameters_.lfo[1].voiceSync;
    case SynthParameter::filterEnabled: return parameters_.filterEnabled;
    case SynthParameter::filterCutoffHz: return parameters_.filterCutoffHz;
    case SynthParameter::filterResonance: return parameters_.filterResonance;
    case SynthParameter::filterMode: return static_cast<double>(parameters_.filterMode);
    case SynthParameter::filterDriveDb: return parameters_.filterDriveDb;
    case SynthParameter::filterOversample: return parameters_.filterOversample;
    case SynthParameter::subEnabled: return parameters_.subEnabled;
    case SynthParameter::subBypassFilter: return parameters_.subBypassFilter;
    case SynthParameter::playMode: return static_cast<double>(parameters_.playMode);
    case SynthParameter::glideMs: return parameters_.glideMs;
    case SynthParameter::pitchBendRange: return parameters_.pitchBendRange;
    case SynthParameter::macro1: case SynthParameter::macro2: case SynthParameter::macro3: case SynthParameter::macro4:
    case SynthParameter::macro5: case SynthParameter::macro6: case SynthParameter::macro7: case SynthParameter::macro8:
        return parameters_.macros[static_cast<std::size_t>(static_cast<std::uint32_t>(id) - static_cast<std::uint32_t>(SynthParameter::macro1))];
    default: {
        const std::uint32_t raw = static_cast<std::uint32_t>(id);
        const std::uint32_t base = static_cast<std::uint32_t>(SynthParameter::modulationDepthBase);
        const std::uint32_t count = static_cast<std::uint32_t>(kSynthModSourceCount * kSynthModDestinationCount);
        if (raw >= base && raw < base + count) {
            const std::size_t index = raw - base;
            return parameters_.modulationDepths[index / kSynthModDestinationCount][index % kSynthModDestinationCount];
        }
        return 0.0;
    }
    }
}

void Synthesizer::refreshOscillatorRatios() noexcept {
    if (!panTableReady_) {
        for (std::size_t i = 0; i < kSynthPanTableSize; ++i) {
            const float position = 2.0F * static_cast<float>(i) /
                                   static_cast<float>(kSynthPanTableSize - 1U) - 1.0F;
            const float angle = (position + 1.0F) * (std::numbers::pi_v<float> * 0.25F);
            panTable_[i] = {std::cos(angle), std::sin(angle)};
        }
        panTableReady_ = true;
    }
    const std::array<std::uint8_t, 2> counts{parameters_.unison, parameters_.oscillator2Unison};
    const std::array<float, 2> detunes{parameters_.detuneCents, parameters_.oscillator2DetuneCents};
    const std::array<float, 2> widths{parameters_.stereoWidth, parameters_.oscillator2StereoWidth};
    const std::array<float, 2> pans{parameters_.oscillator1Pan, parameters_.oscillator2Pan};
    const std::array<float, 2> spreads{parameters_.oscillator1VolumeSpread, parameters_.oscillator2VolumeSpread};
    const std::array<SynthDetuneDistribution, 2> distributions{
        parameters_.oscillator1DetuneDistribution, parameters_.oscillator2DetuneDistribution};
    for (std::size_t bank = 0; bank < 2; ++bank) {
        const std::size_t count = counts[bank];
        unisonGain_[bank] = 1.0F / std::sqrt(static_cast<float>(count));
        for (std::size_t lane = 0; lane < kSynthMaxUnison; ++lane) {
            float position = lane < count && count > 1
                ? 2.0F * static_cast<float>(lane) / static_cast<float>(count - 1U) - 1.0F : 0.0F;
            if (distributions[bank] == SynthDetuneDistribution::centerWeighted)
                position = std::copysign(position * position, position);
            else if (distributions[bank] == SynthDetuneDistribution::random) {
                std::uint64_t random = 0xD1A1515EEDULL ^ (bank * 0x9E3779B97F4A7C15ULL) ^ lane;
                random ^= random >> 30U; random *= 0xBF58476D1CE4E5B9ULL;
                random ^= random >> 27U; random *= 0x94D049BB133111EBULL; random ^= random >> 31U;
                position = static_cast<float>(static_cast<double>(random >> 40U) * (2.0 / 16777215.0) - 1.0);
            }
            detuneRatios_[bank][lane] = std::exp2(position * detunes[bank] / 1200.0F);
            lanePosition_[bank][lane] = position;
            const float pan = std::clamp(pans[bank] + position * widths[bank], -1.0F, 1.0F);
            const float panIndex = (pan + 1.0F) * (static_cast<float>(kSynthPanTableSize - 1U) * 0.5F);
            const std::size_t panTableIndex = std::min<std::size_t>(
                static_cast<std::size_t>(panIndex), kSynthPanTableSize - 2U);
            const float panFraction = panIndex - static_cast<float>(panTableIndex);
            const Stereo panA = panTable_[panTableIndex];
            const Stereo panB = panTable_[panTableIndex + 1U];
            panLeft_[bank][lane] = panA.l + panFraction * (panB.l - panA.l);
            panRight_[bank][lane] = panA.r + panFraction * (panB.r - panA.r);
            laneGain_[bank][lane] = 1.0F - spreads[bank] * std::abs(position);
        }
    }
    for (std::size_t v = 0; v < maxVoices_; ++v) {
        Voice& voice = voices_[v];
        if (!voice.active) continue;
        const float subRatio = std::exp2(-parameters_.subOctaves);
        voice.subIncrement = std::clamp(static_cast<float>(voice.frequencyHz / sampleRate_) * subRatio, 0.0F, 0.45F);
        const std::array<std::uint8_t, 2> currentCounts{parameters_.unison, parameters_.oscillator2Unison};
        for (std::size_t bank = 0; bank < 2; ++bank)
            for (std::size_t lane = 0; lane < currentCounts[bank]; ++lane)
                voice.increment[bank][lane] = std::clamp(static_cast<float>(voice.frequencyHz / sampleRate_) * detuneRatios_[bank][lane], 0.0F, 0.45F);
    }
}

} // namespace divisi
