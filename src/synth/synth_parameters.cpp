#include <divisi/synth.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>
#include <string>
#include <vector>
#include <utility>

namespace divisi {
namespace {
struct ParameterCatalog {
    std::vector<ParamSpec> specs;
    std::vector<SynthParameter> ids;
};

[[nodiscard]] ParamSpec spec(std::string key, std::string name, std::string unit,
                             double minimum, double maximum, double defaultValue,
                             ParamValueType type = ParamValueType::continuous,
                             ParamMapping mapping = ParamMapping::linear,
                             double smoothingMs = 0.0) {
    return {std::move(key), std::move(name), std::move(unit), minimum, maximum, defaultValue,
            true, false, false, mapping, type, smoothingMs};
}

[[nodiscard]] const std::array<std::string_view, kSynthModSourceCount>& sourceNames() noexcept {
    static constexpr std::array<std::string_view, kSynthModSourceCount> names{
        "env1", "env2", "lfo1", "lfo2", "voice_lfo1", "voice_lfo2", "velocity", "keytrack",
        "pressure", "timbre", "macro1", "macro2", "macro3", "macro4", "macro5", "macro6", "macro7", "macro8"};
    return names;
}
[[nodiscard]] const std::array<std::string_view, kSynthModDestinationCount>& destinationNames() noexcept {
    static constexpr std::array<std::string_view, kSynthModDestinationCount> names{
        "pitch_semitones", "filter_cutoff_octaves", "oscillator1_level", "oscillator2_level", "stereo_width"};
    return names;
}
[[nodiscard]] double destinationMin(std::size_t destination) noexcept {
    constexpr std::array<double, kSynthModDestinationCount> values{-48.0, -8.0, -1.0, -1.0, -1.0};
    return values[destination];
}
[[nodiscard]] double destinationMax(std::size_t destination) noexcept {
    constexpr std::array<double, kSynthModDestinationCount> values{48.0, 8.0, 1.0, 1.0, 1.0};
    return values[destination];
}
[[nodiscard]] std::string_view destinationUnit(std::size_t destination) noexcept {
    constexpr std::array<std::string_view, kSynthModDestinationCount> values{
        "semitones", "octaves", "normalized", "normalized", "normalized"};
    return values[destination];
}

[[nodiscard]] const ParameterCatalog& catalog() {
    static const ParameterCatalog value = [] {
        ParameterCatalog result;
        result.specs.reserve(180);
        result.ids.reserve(180);
        const auto add = [&](const char* key, const char* name, const char* unit, double low,
                             double high, double def, SynthParameter id,
                             ParamValueType type = ParamValueType::continuous,
                             ParamMapping mapping = ParamMapping::linear, double smoothing = 0.0) {
            result.specs.push_back(spec(key, name, unit, low, high, def, type, mapping, smoothing));
            result.ids.push_back(id);
        };
        using P = SynthParameter;
        const auto continuous = ParamValueType::continuous;
        const auto discrete = ParamValueType::discrete;
        const auto toggle = ParamValueType::toggle;
        add("level", "Level", "linear", 0, 2, 0.72, P::level, continuous, ParamMapping::linear, 5);
        add("unison", "Oscillator 1 unison", "voices", 1, 16, 7, P::unison, discrete);
        add("detune_cents", "Oscillator 1 detune", "cents", 0, 100, 22, P::detuneCents);
        add("stereo_width", "Oscillator 1 stereo width", "normalized", 0, 1, 0.82, P::stereoWidth);
        add("attack_ms", "Envelope 1 attack", "ms", 0, 10000, 24, P::attackMs);
        add("decay_ms", "Envelope 1 decay", "ms", 0, 10000, 180, P::decayMs);
        add("sustain", "Envelope 1 sustain", "normalized", 0, 1, 0.78, P::sustain);
        add("release_ms", "Envelope 1 release", "ms", 0, 30000, 420, P::releaseMs);
        add("sub_level", "Sub level", "linear", 0, 1, 0.28, P::subLevel);
        add("sub_octaves", "Sub octave offset", "octaves", 0, 4, 1, P::subOctaves);
        add("oscillator2_level", "Oscillator 2 level", "linear", 0, 1, 0.22, P::oscillator2Level);
        add("waveform", "Oscillator 1 waveform", "enum", 0, 5, 2, P::waveform, discrete);
        add("oscillator2_waveform", "Oscillator 2 waveform", "enum", 0, 5, 2, P::oscillator2Waveform, discrete);
        add("pitch_env_semitones", "Pitch envelope", "semitones", -48, 48, 0, P::pitchEnvSemitones);
        add("pitch_env_decay_ms", "Pitch envelope decay", "ms", 0, 2000, 120, P::pitchEnvDecayMs);

        add("osc1_level", "Oscillator 1 level", "linear", 0, 2, 1, P::oscillator1Level, continuous, ParamMapping::linear, 5);
        add("osc1_pan", "Oscillator 1 pan", "normalized", -1, 1, 0, P::oscillator1Pan, continuous, ParamMapping::linear, 5);
        add("phase_start", "Oscillator 1 phase start", "cycles", 0, 1, 0, P::oscillator1PhaseStart);
        add("phase_random", "Oscillator 1 deterministic random phase", "bool", 0, 1, 1, P::oscillator1PhaseRandom, toggle);
        add("phase_retrigger", "Oscillator 1 phase retrigger", "bool", 0, 1, 1, P::oscillator1PhaseRetrigger, toggle);
        add("volume_spread", "Oscillator 1 unison volume spread", "normalized", 0, 1, 0, P::oscillator1VolumeSpread);
        add("detune_distribution", "Oscillator 1 detune distribution", "enum", 0, 2, 0, P::oscillator1DetuneDistribution, discrete);
        add("drift_cents", "Oscillator 1 drift", "cents", 0, 10, 0, P::oscillator1DriftCents);
        add("drift_hz", "Oscillator 1 drift rate", "Hz", 0, 5, 0.25, P::oscillator1DriftHz);
        add("wavetable_index", "Oscillator 1 wavetable asset index", "index", 0, 15, 0, P::wavetableIndex, discrete);

        add("osc2_unison", "Oscillator 2 unison", "voices", 1, 16, 7, P::oscillator2Unison, discrete);
        add("osc2_detune_cents", "Oscillator 2 detune", "cents", 0, 100, 22, P::oscillator2DetuneCents);
        add("osc2_stereo_width", "Oscillator 2 stereo width", "normalized", 0, 1, 0.82, P::oscillator2StereoWidth);
        add("osc2_pan", "Oscillator 2 pan", "normalized", -1, 1, 0, P::oscillator2Pan, continuous, ParamMapping::linear, 5);
        add("osc2_phase_start", "Oscillator 2 phase start", "cycles", 0, 1, 0, P::oscillator2PhaseStart);
        add("osc2_phase_random", "Oscillator 2 deterministic random phase", "bool", 0, 1, 1, P::oscillator2PhaseRandom, toggle);
        add("osc2_phase_retrigger", "Oscillator 2 phase retrigger", "bool", 0, 1, 1, P::oscillator2PhaseRetrigger, toggle);
        add("osc2_volume_spread", "Oscillator 2 unison volume spread", "normalized", 0, 1, 0, P::oscillator2VolumeSpread);
        add("osc2_detune_distribution", "Oscillator 2 detune distribution", "enum", 0, 2, 0, P::oscillator2DetuneDistribution, discrete);
        add("osc2_drift_cents", "Oscillator 2 drift", "cents", 0, 10, 0, P::oscillator2DriftCents);
        add("osc2_drift_hz", "Oscillator 2 drift rate", "Hz", 0, 5, 0.25, P::oscillator2DriftHz);
        add("osc2_wavetable_index", "Oscillator 2 wavetable asset index", "index", 0, 15, 0, P::oscillator2WavetableIndex, discrete);

        add("env2_attack_ms", "Envelope 2 attack", "ms", 0, 10000, 0, P::envelope2AttackMs);
        add("env2_decay_ms", "Envelope 2 decay", "ms", 0, 10000, 0, P::envelope2DecayMs);
        add("env2_sustain", "Envelope 2 sustain", "normalized", 0, 1, 0, P::envelope2Sustain);
        add("env2_release_ms", "Envelope 2 release", "ms", 0, 30000, 200, P::envelope2ReleaseMs);

        const auto addLfo = [&](unsigned index, P rate, P sync, P period, P wave, P voice) {
            const std::string prefix = "lfo" + std::to_string(index) + "_";
            add((prefix + "rate_hz").c_str(), ("LFO " + std::to_string(index) + " rate").c_str(), "Hz", 0.01, 20, 1, rate, continuous, ParamMapping::logarithmic);
            add((prefix + "tempo_sync").c_str(), ("LFO " + std::to_string(index) + " tempo sync").c_str(), "bool", 0, 1, 0, sync, toggle);
            add((prefix + "period_beats").c_str(), ("LFO " + std::to_string(index) + " period").c_str(), "beats", 0.0625, 32, 1, period, continuous, ParamMapping::logarithmic);
            add((prefix + "waveform").c_str(), ("LFO " + std::to_string(index) + " waveform").c_str(), "enum", 0, 3, 0, wave, discrete);
            add((prefix + "voice_sync").c_str(), ("LFO " + std::to_string(index) + " voice scope").c_str(), "bool", 0, 1, 0, voice, toggle);
        };
        addLfo(1, P::lfo1RateHz, P::lfo1TempoSync, P::lfo1PeriodBeats, P::lfo1Waveform, P::lfo1VoiceSync);
        addLfo(2, P::lfo2RateHz, P::lfo2TempoSync, P::lfo2PeriodBeats, P::lfo2Waveform, P::lfo2VoiceSync);

        add("filter_enabled", "Synth filter enabled", "bool", 0, 1, 0, P::filterEnabled, toggle);
        add("filter_cutoff_hz", "Synth filter cutoff", "Hz", 10, 20000, 12000, P::filterCutoffHz, continuous, ParamMapping::logarithmic, 5);
        add("filter_resonance", "Synth filter resonance", "Q", 0.1, 18, 0.70710678, P::filterResonance, continuous, ParamMapping::logarithmic, 5);
        add("filter_mode", "Synth filter mode", "enum", 0, 4, 0, P::filterMode, discrete);
        add("filter_drive_db", "Synth filter drive", "dB", 0, 36, 0, P::filterDriveDb);
        add("filter_oversample", "Synth filter 2x oversampling", "bool", 0, 1, 0, P::filterOversample, toggle);
        add("sub_enabled", "Sub oscillator enabled", "bool", 0, 1, 1, P::subEnabled, toggle);
        add("sub_bypass_filter", "Sub bypasses synth filter", "bool", 0, 1, 1, P::subBypassFilter, toggle);
        add("play_mode", "Voice mode", "enum", 0, 2, 0, P::playMode, discrete);
        add("glide_ms", "Mono glide", "ms", 0, 2000, 0, P::glideMs);
        add("pitch_bend_range", "Pitch bend range", "semitones", 0, 48, 2, P::pitchBendRange);
        const std::array<P, 8> macroIds{P::macro1, P::macro2, P::macro3, P::macro4,
                                        P::macro5, P::macro6, P::macro7, P::macro8};
        for (std::size_t i = 0; i < macroIds.size(); ++i) {
            const std::string key = "macro" + std::to_string(i + 1);
            const std::string name = "Macro " + std::to_string(i + 1);
            add(key.c_str(), name.c_str(), "normalized", 0, 1, 0.5, macroIds[i], continuous, ParamMapping::linear, 5);
        }
        for (std::size_t source = 0; source < kSynthModSourceCount; ++source) {
            for (std::size_t destination = 0; destination < kSynthModDestinationCount; ++destination) {
                const std::string key = "mod_" + std::string(sourceNames()[source]) + "_" +
                                        std::string(destinationNames()[destination]);
                const std::string name = std::string(sourceNames()[source]) + " to " +
                                         std::string(destinationNames()[destination]);
                const auto raw = static_cast<std::uint32_t>(P::modulationDepthBase) +
                    static_cast<std::uint32_t>(source * kSynthModDestinationCount + destination);
                add(key.c_str(), name.c_str(), std::string(destinationUnit(destination)).c_str(),
                    destinationMin(destination), destinationMax(destination), 0.0, static_cast<P>(raw));
            }
        }
        return result;
    }();
    return value;
}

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

std::span<const ParamSpec> synthParameterSpecs() noexcept {
    const auto& entries = catalog().specs;
    return {entries.data(), entries.size()};
}

bool synth_parameter_id(std::string_view key, SynthParameter& result) noexcept {
    const ParameterCatalog& entries = catalog();
    for (std::size_t i = 0; i < entries.specs.size(); ++i) {
        if (entries.specs[i].key == key) {
            result = entries.ids[i];
            return true;
        }
    }
    return false;
}

std::string_view synth_parameter_key(SynthParameter parameter) noexcept {
    const ParameterCatalog& entries = catalog();
    for (std::size_t i = 0; i < entries.ids.size(); ++i) {
        if (entries.ids[i] == parameter) return entries.specs[i].key;
    }
    return {};
}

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
                input.modulationDepths[source][destination], static_cast<float>(destinationMin(destination)),
                static_cast<float>(destinationMax(destination)), 0.0F);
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
                v, static_cast<float>(destinationMin(destination)), static_cast<float>(destinationMax(destination)), 0);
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
