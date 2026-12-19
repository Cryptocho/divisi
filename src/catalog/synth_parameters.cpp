#include <divisi/synth.hpp>

#include "synth_parameters_internal.hpp"

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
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
} // namespace

double detail::synth_modulation_destination_min(std::size_t destination) noexcept {
    return destinationMin(destination);
}

double detail::synth_modulation_destination_max(std::size_t destination) noexcept {
    return destinationMax(destination);
}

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
} // namespace divisi
