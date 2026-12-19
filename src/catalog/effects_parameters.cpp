#include <divisi/effects.hpp>

#include <array>
#include <string>
#include <string_view>
#include <utility>

namespace divisi {
namespace {
constexpr std::array<EffectDescriptor, 13> descriptors{{
    {EffectKind::envelope, "envelope", "Envelope Follower"},
    {EffectKind::filter, "filter", "State Variable Filter"},
    {EffectKind::gain, "gain", "Gain / Sidechain Depth"},
    {EffectKind::saturation, "saturation", "Soft Saturation"},
    {EffectKind::reverb, "reverb", "Algorithmic Reverb"},
    {EffectKind::equalizer, "equalizer", "Parametric EQ"},
    {EffectKind::compressor, "compressor", "Compressor"},
    {EffectKind::delay, "delay", "Tempo Delay"},
    {EffectKind::limiter, "limiter", "Peak Limiter"},
    {EffectKind::stereo_width, "stereo_width", "Stereo Width"},
    {EffectKind::lfo, "lfo", "Global LFO"},
    {EffectKind::macro, "macro", "Global Macro"},
    {EffectKind::mastering, "mastering", "Mastering"},
}};

constexpr std::array<std::pair<ParameterId, std::string_view>, 27> mastering_keys{{
    {ParameterId::mastering_threshold_dbfs, "threshold_dbfs"},
    {ParameterId::mastering_ratio, "ratio"},
    {ParameterId::mastering_attack_ms, "attack_ms"},
    {ParameterId::mastering_release_ms, "release_ms"},
    {ParameterId::mastering_maximum_reduction_db, "maximum_reduction_db"},
    {ParameterId::mastering_width, "width"},
    {ParameterId::mastering_low_mono_hz, "low_mono_hz"},
    {ParameterId::mastering_low_mono_amount, "low_mono_amount"},
    {ParameterId::mastering_band1_enabled, "band1_enabled"},
    {ParameterId::mastering_band1_center_hz, "band1_center_hz"},
    {ParameterId::mastering_band1_gain_db, "band1_gain_db"},
    {ParameterId::mastering_band1_q, "band1_q"},
    {ParameterId::mastering_band1_threshold_dbfs, "band1_threshold_dbfs"},
    {ParameterId::mastering_band1_dynamic_range_db, "band1_dynamic_range_db"},
    {ParameterId::mastering_band2_enabled, "band2_enabled"},
    {ParameterId::mastering_band2_center_hz, "band2_center_hz"},
    {ParameterId::mastering_band2_gain_db, "band2_gain_db"},
    {ParameterId::mastering_band2_q, "band2_q"},
    {ParameterId::mastering_band2_threshold_dbfs, "band2_threshold_dbfs"},
    {ParameterId::mastering_band2_dynamic_range_db, "band2_dynamic_range_db"},
    {ParameterId::mastering_band3_enabled, "band3_enabled"},
    {ParameterId::mastering_band3_center_hz, "band3_center_hz"},
    {ParameterId::mastering_band3_gain_db, "band3_gain_db"},
    {ParameterId::mastering_band3_q, "band3_q"},
    {ParameterId::mastering_band3_threshold_dbfs, "band3_threshold_dbfs"},
    {ParameterId::mastering_band3_dynamic_range_db, "band3_dynamic_range_db"},
    {ParameterId::mastering_bypass, "bypass"},
}};

const std::array<ParamSpec, 3> envelope_params{{
    {"attack_ms", "Attack", "ms", 0.1, 500.0, 2.0, true, false, false, ParamMapping::logarithmic, ParamValueType::continuous, 0.0},
    {"release_ms", "Release", "ms", 1.0, 5000.0, 150.0, true, false, false, ParamMapping::logarithmic, ParamValueType::continuous, 0.0},
    {"out", "Envelope Output", "linear", 0.0, 1.0, 0.0, false, false, true, ParamMapping::linear, ParamValueType::continuous, 0.0},
}};
const std::array<ParamSpec, 8> filter_params{{
    {"cutoff", "Cutoff", "Hz", 10.0, 20000.0, 12000.0, true, false, false, ParamMapping::logarithmic, ParamValueType::continuous, 10.0},
    {"resonance", "Resonance", "Q", 0.1, 20.0, 0.70710678, true, false, false, ParamMapping::logarithmic, ParamValueType::continuous, 5.0},
    {"mode", "Mode", "enum", 0.0, 4.0, 0.0, true, false, false, ParamMapping::linear, ParamValueType::discrete, 0.0},
    {"depth_octaves", "Envelope Depth", "octave", -8.0, 4.0, 0.0, true, false, false, ParamMapping::linear, ParamValueType::continuous, 0.0},
    {"attack_ms", "Envelope Attack", "ms", 0.1, 500.0, 2.0, true, false, false, ParamMapping::logarithmic, ParamValueType::continuous, 0.0},
    {"release_ms", "Envelope Release", "ms", 1.0, 5000.0, 150.0, true, false, false, ParamMapping::logarithmic, ParamValueType::continuous, 0.0},
    {"drive_db", "Drive", "dB", 0.0, 36.0, 0.0, true, false, false, ParamMapping::linear, ParamValueType::continuous, 0.0},
    {"oversample", "2x Oversampling", "bool", 0.0, 1.0, 0.0, true, false, false, ParamMapping::linear, ParamValueType::toggle, 0.0},
}};
const std::array<ParamSpec, 4> gain_params{{
    {"gain_db", "Gain", "dB", -60.0, 24.0, 0.0, true, false, false, ParamMapping::linear, ParamValueType::continuous, 5.0},
    {"depth_db", "Envelope Depth", "dB", -60.0, 0.0, 0.0, true, false, false, ParamMapping::linear, ParamValueType::continuous, 0.0},
    {"attack_ms", "Envelope Attack", "ms", 0.1, 500.0, 2.0, true, false, false, ParamMapping::logarithmic, ParamValueType::continuous, 0.0},
    {"release_ms", "Envelope Release", "ms", 1.0, 5000.0, 150.0, true, false, false, ParamMapping::logarithmic, ParamValueType::continuous, 0.0},
}};
const std::array<ParamSpec, 3> saturation_params{{
    {"drive_db", "Drive", "dB", 0.0, 36.0, 0.0, true, false, false, ParamMapping::linear, ParamValueType::continuous, 5.0},
    {"mix", "Mix", "%", 0.0, 1.0, 1.0, true, false, false, ParamMapping::linear, ParamValueType::continuous, 5.0},
    {"oversample", "2x Oversampling", "bool", 0.0, 1.0, 0.0, true, false, false, ParamMapping::linear, ParamValueType::toggle, 0.0},
}};
const std::array<ParamSpec, 3> reverb_params{{
    {"room_size", "Room Size", "linear", 0.0, 1.0, 0.72, true, false, false, ParamMapping::linear, ParamValueType::continuous, 10.0},
    {"damping", "Damping", "linear", 0.0, 1.0, 0.25, true, false, false, ParamMapping::linear, ParamValueType::continuous, 10.0},
    {"wet", "Wet", "%", 0.0, 1.0, 0.25, true, false, false, ParamMapping::linear, ParamValueType::continuous, 5.0},
}};
const std::array<ParamSpec, 3> equalizer_params{{
    {"frequency", "Frequency", "Hz", 10.0, 20000.0, 1000.0, true, false, false, ParamMapping::logarithmic, ParamValueType::continuous, 10.0},
    {"gain_db", "Gain", "dB", -24.0, 24.0, 0.0, true, false, false, ParamMapping::linear, ParamValueType::continuous, 5.0},
    {"q", "Q", "ratio", 0.1, 18.0, 0.70710678, true, false, false, ParamMapping::logarithmic, ParamValueType::continuous, 5.0},
}};
const std::array<ParamSpec, 5> compressor_params{{
    {"threshold_db", "Threshold", "dB", -60.0, 0.0, -18.0, true, false, false, ParamMapping::linear, ParamValueType::continuous, 5.0},
    {"ratio", "Ratio", "ratio", 1.0, 20.0, 4.0, true, false, false, ParamMapping::logarithmic, ParamValueType::continuous, 0.0},
    {"attack_ms", "Attack", "ms", 0.1, 200.0, 10.0, true, false, false, ParamMapping::logarithmic, ParamValueType::continuous, 0.0},
    {"release_ms", "Release", "ms", 1.0, 2000.0, 100.0, true, false, false, ParamMapping::logarithmic, ParamValueType::continuous, 0.0},
    {"makeup_db", "Makeup", "dB", -24.0, 24.0, 0.0, true, false, false, ParamMapping::linear, ParamValueType::continuous, 5.0},
}};
const std::array<ParamSpec, 6> delay_params{{
    {"time_ms", "Time", "ms", 1.0, 2000.0, 500.0, true, false, false, ParamMapping::logarithmic, ParamValueType::continuous, 0.0},
    {"feedback", "Feedback", "linear", 0.0, 0.95, 0.35, true, false, false, ParamMapping::linear, ParamValueType::continuous, 5.0},
    {"wet", "Wet", "%", 0.0, 1.0, 0.25, true, false, false, ParamMapping::linear, ParamValueType::continuous, 5.0},
    {"ping_pong", "Ping Pong", "bool", 0.0, 1.0, 0.0, true, false, false, ParamMapping::linear, ParamValueType::toggle, 0.0},
    {"sync", "Tempo Sync", "bool", 0.0, 1.0, 0.0, true, false, false, ParamMapping::linear, ParamValueType::toggle, 0.0},
    {"division_beats", "Beat Division", "quarter-note beats", 0.0625, 16.0, 1.0, true, false, false, ParamMapping::logarithmic, ParamValueType::continuous, 0.0},
}};
const std::array<ParamSpec, 2> limiter_params{{
    {"ceiling_db", "Ceiling", "dB", -24.0, 0.0, -1.0, true, false, false, ParamMapping::linear, ParamValueType::continuous, 1.0},
    {"lookahead_frames", "Lookahead", "frames", 0.0, 2048.0, 0.0, false, true, false, ParamMapping::linear, ParamValueType::discrete, 0.0},
}};
const std::array<ParamSpec, 1> width_params{{
    {"width", "Width", "ratio", 0.0, 2.0, 1.0, true, false, false, ParamMapping::linear, ParamValueType::continuous, 5.0},
}};

[[nodiscard]] std::array<ParamSpec, 39> make_lfo_params() {
    std::array<ParamSpec, 39> result{};
    result[0] = {"enabled", "Enabled", "bool", 0.0, 1.0, 0.0, true, false, false,
                 ParamMapping::linear, ParamValueType::toggle, 0.0};
    result[1] = {"sync", "Tempo Sync", "bool", 0.0, 1.0, 0.0, true, false, false,
                 ParamMapping::linear, ParamValueType::toggle, 0.0};
    result[2] = {"rate_hz", "Rate", "Hz", 0.01, 40.0, 1.0, true, false, false,
                 ParamMapping::logarithmic, ParamValueType::continuous, 0.0};
    result[3] = {"division_beats", "Beat Division", "quarter-note beats", 0.0625, 16.0, 1.0,
                 true, false, false, ParamMapping::logarithmic, ParamValueType::continuous, 0.0};
    result[4] = {"shape", "Shape", "enum", 0.0, 5.0, 0.0, true, false, false,
                 ParamMapping::linear, ParamValueType::discrete, 0.0};
    result[5] = {"phase_degrees", "Phase", "degree", 0.0, 360.0, 0.0, true, false, false,
                 ParamMapping::linear, ParamValueType::continuous, 0.0};
    result[6] = {"out", "LFO Output", "normalized", 0.0, 1.0, 0.0, false, false, true,
                 ParamMapping::linear, ParamValueType::continuous, 0.0};
    for (std::size_t i = 0; i < 32; ++i) {
        std::string key{"curve_00"};
        key[6] = static_cast<char>('0' + i / 10);
        key[7] = static_cast<char>('0' + i % 10);
        result[7 + i] = {std::move(key), "Curve Point", "normalized", 0.0, 1.0, 0.5,
                         false, true, false, ParamMapping::linear, ParamValueType::continuous, 0.0};
    }
    return result;
}
const std::array<ParamSpec, 39> lfo_params = make_lfo_params();
const std::array<ParamSpec, 2> macro_params{{
    {"value", "Macro Value", "normalized", 0.0, 1.0, 0.0, true, false, false,
     ParamMapping::linear, ParamValueType::continuous, 5.0},
    {"out", "Macro Output", "normalized", 0.0, 1.0, 0.0, false, false, true,
     ParamMapping::linear, ParamValueType::continuous, 0.0},
}};
const std::array<ParamSpec, 27> mastering_params{{
    {"threshold_dbfs", "Threshold", "dBFS", -24.0, 0.0, -6.0, true, false, false, ParamMapping::linear, ParamValueType::continuous, 5.0},
    {"ratio", "Ratio", "ratio", 1.0, 4.0, 1.0, true, false, false, ParamMapping::logarithmic, ParamValueType::continuous, 5.0},
    {"attack_ms", "Attack", "ms", 0.1, 100.0, 5.0, true, false, false, ParamMapping::logarithmic, ParamValueType::continuous, 5.0},
    {"release_ms", "Release", "ms", 5.0, 1000.0, 100.0, true, false, false, ParamMapping::logarithmic, ParamValueType::continuous, 5.0},
    {"maximum_reduction_db", "Maximum Reduction", "dB", 0.0, 12.0, 0.0, true, false, false, ParamMapping::linear, ParamValueType::continuous, 5.0},
    {"width", "Width", "ratio", 0.0, 2.0, 1.0, true, false, false, ParamMapping::linear, ParamValueType::continuous, 5.0},
    {"low_mono_hz", "Low Mono Corner", "Hz", 20.0, 500.0, 120.0, true, false, false, ParamMapping::logarithmic, ParamValueType::continuous, 10.0},
    {"low_mono_amount", "Low Mono Amount", "ratio", 0.0, 1.0, 0.0, true, false, false, ParamMapping::linear, ParamValueType::continuous, 5.0},
    {"band1_enabled", "Band 1 Enabled", "bool", 0.0, 1.0, 0.0, true, false, false, ParamMapping::linear, ParamValueType::toggle, 0.0},
    {"band1_center_hz", "Band 1 Center", "Hz", 20.0, 20000.0, 100.0, true, false, false, ParamMapping::logarithmic, ParamValueType::continuous, 10.0},
    {"band1_gain_db", "Band 1 Gain", "dB", -6.0, 6.0, 0.0, true, false, false, ParamMapping::linear, ParamValueType::continuous, 5.0},
    {"band1_q", "Band 1 Q", "ratio", 0.25, 4.0, 0.70710678, true, false, false, ParamMapping::logarithmic, ParamValueType::continuous, 5.0},
    {"band1_threshold_dbfs", "Band 1 Threshold", "dBFS", -60.0, 0.0, -18.0, true, false, false, ParamMapping::linear, ParamValueType::continuous, 5.0},
    {"band1_dynamic_range_db", "Band 1 Dynamic Range", "dB", -6.0, 6.0, 0.0, true, false, false, ParamMapping::linear, ParamValueType::continuous, 5.0},
    {"band2_enabled", "Band 2 Enabled", "bool", 0.0, 1.0, 0.0, true, false, false, ParamMapping::linear, ParamValueType::toggle, 0.0},
    {"band2_center_hz", "Band 2 Center", "Hz", 20.0, 20000.0, 1000.0, true, false, false, ParamMapping::logarithmic, ParamValueType::continuous, 10.0},
    {"band2_gain_db", "Band 2 Gain", "dB", -6.0, 6.0, 0.0, true, false, false, ParamMapping::linear, ParamValueType::continuous, 5.0},
    {"band2_q", "Band 2 Q", "ratio", 0.25, 4.0, 0.70710678, true, false, false, ParamMapping::logarithmic, ParamValueType::continuous, 5.0},
    {"band2_threshold_dbfs", "Band 2 Threshold", "dBFS", -60.0, 0.0, -18.0, true, false, false, ParamMapping::linear, ParamValueType::continuous, 5.0},
    {"band2_dynamic_range_db", "Band 2 Dynamic Range", "dB", -6.0, 6.0, 0.0, true, false, false, ParamMapping::linear, ParamValueType::continuous, 5.0},
    {"band3_enabled", "Band 3 Enabled", "bool", 0.0, 1.0, 0.0, true, false, false, ParamMapping::linear, ParamValueType::toggle, 0.0},
    {"band3_center_hz", "Band 3 Center", "Hz", 20.0, 20000.0, 8000.0, true, false, false, ParamMapping::logarithmic, ParamValueType::continuous, 10.0},
    {"band3_gain_db", "Band 3 Gain", "dB", -6.0, 6.0, 0.0, true, false, false, ParamMapping::linear, ParamValueType::continuous, 5.0},
    {"band3_q", "Band 3 Q", "ratio", 0.25, 4.0, 0.70710678, true, false, false, ParamMapping::logarithmic, ParamValueType::continuous, 5.0},
    {"band3_threshold_dbfs", "Band 3 Threshold", "dBFS", -60.0, 0.0, -18.0, true, false, false, ParamMapping::linear, ParamValueType::continuous, 5.0},
    {"band3_dynamic_range_db", "Band 3 Dynamic Range", "dB", -6.0, 6.0, 0.0, true, false, false, ParamMapping::linear, ParamValueType::continuous, 5.0},
    {"bypass", "Bypass", "bool", 0.0, 1.0, 0.0, true, false, false, ParamMapping::linear, ParamValueType::toggle, 0.0},
}};
constexpr std::array<ModulationSourceSpec, 3> modulation_sources{{
    {EffectKind::envelope, ParameterId::envelope_out, "out", "Envelope", "normalized", 0.0, 1.0},
    {EffectKind::lfo, ParameterId::lfo_out, "out", "LFO", "normalized", 0.0, 1.0},
    {EffectKind::macro, ParameterId::macro_out, "out", "Macro", "normalized", 0.0, 1.0},
}};

[[nodiscard]] std::span<const ParamSpec> params_for(EffectKind kind) noexcept {
    switch (kind) {
    case EffectKind::envelope: return envelope_params;
    case EffectKind::filter: return filter_params;
    case EffectKind::gain: return gain_params;
    case EffectKind::saturation: return saturation_params;
    case EffectKind::reverb: return reverb_params;
    case EffectKind::equalizer: return equalizer_params;
    case EffectKind::compressor: return compressor_params;
    case EffectKind::delay: return delay_params;
    case EffectKind::limiter: return limiter_params;
    case EffectKind::stereo_width: return width_params;
    case EffectKind::lfo: return lfo_params;
    case EffectKind::macro: return macro_params;
    case EffectKind::mastering: return mastering_params;
    }
    return {};
}

[[nodiscard]] bool resolve_key(EffectKind kind, std::string_view key, ParameterId& result) noexcept {
    switch (kind) {
    case EffectKind::envelope:
        if (key == "attack_ms") result = ParameterId::envelope_attack_ms;
        else if (key == "release_ms") result = ParameterId::envelope_release_ms;
        else if (key == "out") result = ParameterId::envelope_out;
        else return false;
        return true;
    case EffectKind::filter:
        if (key == "cutoff") result = ParameterId::filter_cutoff;
        else if (key == "resonance") result = ParameterId::filter_resonance;
        else if (key == "mode") result = ParameterId::filter_mode;
        else if (key == "depth_octaves") result = ParameterId::filter_depth_octaves;
        else if (key == "attack_ms") result = ParameterId::filter_attack_ms;
        else if (key == "release_ms") result = ParameterId::filter_release_ms;
        else if (key == "drive_db") result = ParameterId::filter_drive_db;
        else if (key == "oversample") result = ParameterId::filter_oversample;
        else return false;
        return true;
    case EffectKind::gain:
        if (key == "gain_db") result = ParameterId::gain_gain_db;
        else if (key == "depth_db") result = ParameterId::gain_depth_db;
        else if (key == "attack_ms") result = ParameterId::gain_attack_ms;
        else if (key == "release_ms") result = ParameterId::gain_release_ms;
        else return false;
        return true;
    case EffectKind::saturation:
        if (key == "drive_db") result = ParameterId::saturation_drive_db;
        else if (key == "mix") result = ParameterId::saturation_mix;
        else if (key == "oversample") result = ParameterId::saturation_oversample;
        else return false;
        return true;
    case EffectKind::reverb:
        if (key == "room_size") result = ParameterId::reverb_room_size;
        else if (key == "damping") result = ParameterId::reverb_damping;
        else if (key == "wet") result = ParameterId::reverb_wet;
        else return false;
        return true;
    case EffectKind::equalizer:
        if (key == "frequency") result = ParameterId::equalizer_frequency;
        else if (key == "gain_db") result = ParameterId::equalizer_gain_db;
        else if (key == "q") result = ParameterId::equalizer_q;
        else return false;
        return true;
    case EffectKind::compressor:
        if (key == "threshold_db") result = ParameterId::compressor_threshold_db;
        else if (key == "ratio") result = ParameterId::compressor_ratio;
        else if (key == "attack_ms") result = ParameterId::compressor_attack_ms;
        else if (key == "release_ms") result = ParameterId::compressor_release_ms;
        else if (key == "makeup_db") result = ParameterId::compressor_makeup_db;
        else return false;
        return true;
    case EffectKind::delay:
        if (key == "time_ms") result = ParameterId::delay_time_ms;
        else if (key == "feedback") result = ParameterId::delay_feedback;
        else if (key == "wet") result = ParameterId::delay_wet;
        else if (key == "ping_pong") result = ParameterId::delay_ping_pong;
        else if (key == "sync") result = ParameterId::delay_sync;
        else if (key == "division_beats") result = ParameterId::delay_division_beats;
        else return false;
        return true;
    case EffectKind::limiter:
        if (key == "ceiling_db") result = ParameterId::limiter_ceiling_db;
        else if (key == "lookahead_frames") result = ParameterId::limiter_lookahead_frames;
        else return false;
        return true;
    case EffectKind::stereo_width:
        if (key == "width") result = ParameterId::stereo_width;
        else return false;
        return true;
    case EffectKind::lfo:
        if (key == "enabled") result = ParameterId::lfo_enabled;
        else if (key == "sync") result = ParameterId::lfo_sync;
        else if (key == "rate_hz") result = ParameterId::lfo_rate_hz;
        else if (key == "division_beats") result = ParameterId::lfo_division_beats;
        else if (key == "shape") result = ParameterId::lfo_shape;
        else if (key == "phase_degrees") result = ParameterId::lfo_phase_degrees;
        else if (key == "out") result = ParameterId::lfo_out;
        else if (key.size() == 8 && key.substr(0, 6) == "curve_" &&
                 key[6] >= '0' && key[6] <= '9' && key[7] >= '0' && key[7] <= '9') {
            const unsigned index = static_cast<unsigned>(key[6] - '0') * 10U +
                                   static_cast<unsigned>(key[7] - '0');
            if (index >= 32U) return false;
            result = static_cast<ParameterId>(0x0b20U + index);
            return true;
        } else return false;
        return true;
    case EffectKind::macro:
        if (key == "value") result = ParameterId::macro_value;
        else if (key == "out") result = ParameterId::macro_out;
        else return false;
        return true;
    case EffectKind::mastering:
        for (const auto& [id, name] : mastering_keys) {
            if (key == name) {
                result = id;
                return true;
            }
        }
        return false;
    }
    return false;
}
} // namespace
std::span<const EffectDescriptor> effect_catalog() noexcept { return descriptors; }
std::span<const ParamSpec> effect_parameters(EffectKind kind) noexcept { return params_for(kind); }
std::span<const ModulationSourceSpec> modulation_source_catalog() noexcept { return modulation_sources; }
bool parameter_id(EffectKind kind, std::string_view key, ParameterId& result) noexcept {
    for (const ParamSpec& spec : params_for(kind)) {
        if (spec.key == key) return resolve_key(kind, key, result);
    }
    return false;
}
bool parameter_id(std::string_view key, ParameterId& result) noexcept {
    bool found = false;
    ParameterId candidate{ParameterId::envelope_attack_ms};
    for (const auto& desc : descriptors) {
        ParameterId current{ParameterId::envelope_attack_ms};
        if (!parameter_id(desc.kind, key, current)) continue;
        if (found && current != candidate) return false;
        found = true;
        candidate = current;
    }
    if (found) result = candidate;
    return found;
}
std::string_view parameter_key(ParameterId id) noexcept {
    for (const auto& desc : descriptors) {
        for (const ParamSpec& spec : params_for(desc.kind)) {
            ParameterId resolved{ParameterId::envelope_attack_ms};
            if (resolve_key(desc.kind, spec.key, resolved) && resolved == id) return spec.key;
        }
    }
    return {};
}
} // namespace divisi
