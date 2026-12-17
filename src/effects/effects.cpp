#include <divisi/effects.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <numbers>
#include <string>
#include <utility>

namespace divisi {
namespace {

constexpr float pi = std::numbers::pi_v<float>;
constexpr float min_cutoff_hz = 10.0F;
constexpr float compressor_threshold_shortcut_margin_db = 0.01F;

[[nodiscard]] bool finite(float x) noexcept { return std::isfinite(x); }
[[nodiscard]] float clamp_finite(float x, float lo, float hi, float fallback) noexcept {
    return finite(x) ? std::clamp(x, lo, hi) : fallback;
}
[[nodiscard]] Stereo clean(Stereo x) noexcept {
    if (!finite(x.l)) x.l = 0.0F;
    if (!finite(x.r)) x.r = 0.0F;
    return x;
}
[[nodiscard]] float peak(Stereo x) noexcept {
    x = clean(x);
    return std::max(std::abs(x.l), std::abs(x.r));
}
[[nodiscard]] double safe_rate(double rate) noexcept {
    return std::isfinite(rate) && rate >= 8000.0 && rate <= 384000.0 ? rate : 48000.0;
}
[[nodiscard]] float coeff_for_ms(float ms, double rate) noexcept {
    const double samples = std::max(1.0, static_cast<double>(ms) * 0.001 * rate);
    return static_cast<float>(std::exp(-1.0 / samples));
}
[[nodiscard]] float db_to_gain(float db) noexcept { return std::pow(10.0F, db * 0.05F); }
[[nodiscard]] float interpolate(const std::array<float, 257>& table, float env) noexcept {
    const float p = std::clamp(env, 0.0F, 1.0F) * 256.0F;
    const auto i = static_cast<std::size_t>(p);
    if (i >= 256) return table[256];
    const float f = p - static_cast<float>(i);
    return table[i] + (table[i + 1] - table[i]) * f;
}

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

/// Immutable normalized cutoff lookup; tables are warmed during prepare.
[[nodiscard]] const std::array<float, 2049>& svf_g_table() noexcept {
    static const std::array<float, 2049> table = [] {
        std::array<float, 2049> result{};
        for (std::size_t i = 0; i < result.size(); ++i) {
            const float ratio = 0.49F * static_cast<float>(i) / static_cast<float>(result.size() - 1);
            result[i] = std::tan(pi * ratio);
        }
        return result;
    }();
    return table;
}
[[nodiscard]] float lookup_svf_g(float ratio) noexcept {
    const auto& table = svf_g_table();
    const float p = std::clamp(ratio, 0.0F, 0.49F) * (2048.0F / 0.49F);
    const auto i = static_cast<std::size_t>(p);
    if (i >= 2048) return table[2048];
    const float f = p - static_cast<float>(i);
    return table[i] + f * (table[i + 1] - table[i]);
}
[[nodiscard]] const std::array<float, 1025>& exp2_mod_table() noexcept {
    static const std::array<float, 1025> table = [] {
        std::array<float, 1025> result{};
        for (std::size_t i = 0; i < result.size(); ++i) {
            const float x = -8.0F + 12.0F * static_cast<float>(i) / 1024.0F;
            result[i] = std::exp2(x);
        }
        return result;
    }();
    return table;
}
[[nodiscard]] float lookup_exp2_mod(float x) noexcept {
    if (x == 0.0F) return 1.0F;
    const auto& table = exp2_mod_table();
    const float p = (std::clamp(x, -8.0F, 4.0F) + 8.0F) * (1024.0F / 12.0F);
    const auto i = std::min<std::size_t>(static_cast<std::size_t>(p), 1023);
    const float f = p - static_cast<float>(i);
    const float estimate = table[i] + (table[i + 1] - table[i]) * f;
    return x < 0.0F ? std::min(estimate, 1.0F) : std::max(estimate, 1.0F);
}
[[nodiscard]] const std::array<float, 2049>& lfo_sine_table() noexcept {
    static const std::array<float, 2049> table = [] {
        std::array<float, 2049> result{};
        for (std::size_t i = 0; i < result.size(); ++i) {
            const float phase = static_cast<float>(i) / 2048.0F;
            result[i] = 0.5F + 0.5F * std::sin(2.0F * pi * phase);
        }
        return result;
    }();
    return table;
}
[[nodiscard]] float lookup_lfo_sine(double phase) noexcept {
    const auto& table = lfo_sine_table();
    const float p = static_cast<float>(phase * 2048.0);
    const auto i = std::min<std::size_t>(static_cast<std::size_t>(p), 2047);
    const float fraction = p - static_cast<float>(i);
    return table[i] + (table[i + 1] - table[i]) * fraction;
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

void EnvelopeFollower::prepare(double sample_rate) noexcept {
    sample_rate_ = safe_rate(sample_rate);
    (void)exp2_mod_table();
    update_coefficients();
    reset();
}
void EnvelopeFollower::update_coefficients() noexcept {
    attack_coefficient_ = coeff_for_ms(attack_ms_, sample_rate_);
    release_coefficient_ = coeff_for_ms(release_ms_, sample_rate_);
}
bool EnvelopeFollower::set_parameter(ParameterId id, float value) noexcept {
    if (!finite(value)) return false;
    if (id == ParameterId::envelope_attack_ms) set_attack_ms(value);
    else if (id == ParameterId::envelope_release_ms) set_release_ms(value);
    else return false;
    return true;
}
void EnvelopeFollower::set_attack_ms(float value) noexcept {
    if (!finite(value)) return;
    attack_ms_ = std::clamp(value, 0.1F, 500.0F);
    update_coefficients();
}
void EnvelopeFollower::set_release_ms(float value) noexcept {
    if (!finite(value)) return;
    release_ms_ = std::clamp(value, 1.0F, 5000.0F);
    update_coefficients();
}
void EnvelopeFollower::reset() noexcept {
    envelope_ = 0.0F;
    clear_fault();
}
void EnvelopeFollower::copy_state_from(const EnvelopeFollower& other) noexcept { *this = other; }
float EnvelopeFollower::process_detector(float detector) noexcept {
    if (!finite(detector)) {
        flag_fault(EffectFaultCode::non_finite_input);
        detector = 0.0F;
    }
    detector = std::clamp(std::abs(detector), 0.0F, 16.0F);
    const float c = detector > envelope_ ? attack_coefficient_ : release_coefficient_;
    envelope_ = detector + c * (envelope_ - detector);
    if (!finite(envelope_) || envelope_ < 0.0F) {
        envelope_ = 0.0F;
        flag_fault(EffectFaultCode::non_finite_output);
    }
    return envelope_;
}
float EnvelopeFollower::normalized_output() const noexcept {
    return std::clamp(envelope_, 0.0F, 1.0F);
}
float EnvelopeFollower::process(Stereo input, const Stereo* sidechain) noexcept {
    if (!finite(input.l) || !finite(input.r) ||
        (sidechain && (!finite(sidechain->l) || !finite(sidechain->r))))
        flag_fault(EffectFaultCode::non_finite_input);
    return process_detector(peak(sidechain ? *sidechain : input));
}
Stereo EnvelopeFollower::process_audio(Stereo input, const Stereo* sidechain) noexcept {
    (void)process(input, sidechain);
    return clean(input);
}

void Filter::prepare(double sample_rate) noexcept {
    sample_rate_ = safe_rate(sample_rate);
    (void)svf_g_table();
    (void)exp2_mod_table();
    follower_.prepare(sample_rate_);
    update_coefficients(cutoff_hz_);
    reset();
}
bool Filter::set_parameter(ParameterId id, float value) noexcept {
    if (!finite(value)) return false;
    switch (id) {
    case ParameterId::filter_cutoff: set_cutoff(value); return true;
    case ParameterId::filter_resonance: set_resonance(value); return true;
    case ParameterId::filter_mode: set_mode(static_cast<FilterMode>(std::lround(std::clamp(value, 0.0F, 4.0F)))); return true;
    case ParameterId::filter_depth_octaves: set_modulation_depth(value); return true;
    case ParameterId::filter_attack_ms: follower_.set_attack_ms(value); return true;
    case ParameterId::filter_release_ms: follower_.set_release_ms(value); return true;
    case ParameterId::filter_drive_db: set_drive_db(value); return true;
    case ParameterId::filter_oversample: set_oversample(value >= 0.5F); return true;
    default: return false;
    }
}
void Filter::set_cutoff(float hz) noexcept {
    if (!finite(hz)) return;
    cutoff_hz_ = std::clamp(hz, min_cutoff_hz, 20000.0F);
    if (effective_cutoff_hz_ != cutoff_hz_) update_coefficients(cutoff_hz_);
}
void Filter::set_resonance(float q) noexcept {
    if (!finite(q)) return;
    resonance_ = std::clamp(q, 0.1F, 20.0F);
    update_coefficients(effective_cutoff_hz_);
}
void Filter::set_mode(FilterMode mode) noexcept {
    if (static_cast<unsigned>(mode) <= static_cast<unsigned>(FilterMode::low_pass_24)) mode_ = mode;
}
void Filter::set_drive_db(float db) noexcept {
    if (!finite(db)) return;
    drive_db_ = std::clamp(db, 0.0F, 36.0F);
    drive_ = db_to_gain(drive_db_);
    drive_normalizer_ = std::tanh(drive_);
}
void Filter::set_modulation_depth(float octaves) noexcept {
    if (finite(octaves)) depth_octaves_ = std::clamp(octaves, -8.0F, 4.0F);
}
void Filter::update_coefficients(float cutoff_hz) noexcept {
    const float max_hz = static_cast<float>(sample_rate_ * 0.49);
    const float target = std::clamp(cutoff_hz, min_cutoff_hz, std::min(20000.0F, max_hz));
    if (target == effective_cutoff_hz_ &&
        coefficient_resonance_ == resonance_ &&
        coefficient_sample_rate_ == sample_rate_ && g_ != 0.0F) return;
    effective_cutoff_hz_ = target;
    g_ = lookup_svf_g(effective_cutoff_hz_ / static_cast<float>(sample_rate_));
    k_ = 1.0F / resonance_;
    const float denominator = 1.0F + g_ * (g_ + k_);
    a1_ = 1.0F / denominator;
    a2_ = g_ * a1_;
    a3_ = g_ * a2_;
    coefficient_resonance_ = resonance_;
    coefficient_sample_rate_ = sample_rate_;
}
Stereo Filter::drive_input(Stereo input) noexcept {
    if (drive_db_ <= 0.0F) {
        drive_prev_l_ = input.l;
        drive_prev_r_ = input.r;
        return input;
    }
    const auto shape = [this](float x) noexcept { return std::tanh(x * drive_) / drive_normalizer_; };
    Stereo output{};
    if (oversample_) {
        output.l = 0.5F * (shape(0.5F * (drive_prev_l_ + input.l)) + shape(input.l));
        output.r = 0.5F * (shape(0.5F * (drive_prev_r_ + input.r)) + shape(input.r));
    } else {
        output = {shape(input.l), shape(input.r)};
    }
    drive_prev_l_ = input.l;
    drive_prev_r_ = input.r;
    if (!finite(output.l) || !finite(output.r)) {
        flag_fault(EffectFaultCode::non_finite_output);
        return {};
    }
    return output;
}
float Filter::process_one(float input, float& ic1, float& ic2, float& ic3, float& ic4,
                          float a1, float a2, float a3, float k) noexcept {
    const float v3 = input - ic2;
    const float v1 = a1 * ic1 + a2 * v3;
    const float v2 = ic2 + a2 * ic1 + a3 * v3;
    ic1 = 2.0F * v1 - ic1;
    ic2 = 2.0F * v2 - ic2;
    if (mode_ == FilterMode::low_pass_24) {
        const float second_v3 = v2 - ic4;
        const float second_v1 = a1 * ic3 + a2 * second_v3;
        const float second_v2 = ic4 + a2 * ic3 + a3 * second_v3;
        ic3 = 2.0F * second_v1 - ic3;
        ic4 = 2.0F * second_v2 - ic4;
        return second_v2;
    }
    switch (mode_) {
    case FilterMode::low_pass: return v2;
    case FilterMode::high_pass: return input - k * v1 - v2;
    case FilterMode::band_pass: return v1;
    case FilterMode::notch: return input - k * v1;
    case FilterMode::low_pass_24: return v2;
    }
    return v2;
}
Stereo Filter::process(Stereo input, const Stereo* sidechain) noexcept {
    if (!finite(input.l) || !finite(input.r) ||
        (sidechain && (!finite(sidechain->l) || !finite(sidechain->r))))
        flag_fault(EffectFaultCode::non_finite_input);
    input = clean(input);
    if (sidechain || depth_octaves_ != 0.0F) {
        const float env = follower_.process_detector(sidechain ? peak(*sidechain) : 0.0F);
        if (depth_octaves_ != 0.0F) {
            const float target = cutoff_hz_ * lookup_exp2_mod(depth_octaves_ * std::clamp(env, 0.0F, 1.0F));
            update_coefficients(target);
        }
    } else {
        (void)follower_.process_detector(0.0F);
    }
    input = drive_input(input);
    Stereo out{
        process_one(input.l, integrator1_l_, integrator2_l_, integrator3_l_, integrator4_l_, a1_, a2_, a3_, k_),
        process_one(input.r, integrator1_r_, integrator2_r_, integrator3_r_, integrator4_r_, a1_, a2_, a3_, k_),
    };
    if (!finite(out.l) || !finite(out.r)) {
        reset();
        flag_fault(EffectFaultCode::non_finite_output);
        return {};
    }
    return out;
}
Stereo Filter::process_modulated(Stereo input, float envelope) noexcept {
    if (!finite(input.l) || !finite(input.r) || !finite(envelope))
        flag_fault(EffectFaultCode::non_finite_input);
    const float env = clamp_finite(envelope, 0.0F, 1.0F, 0.0F);
    (void)follower_.process_detector(env);
    if (depth_octaves_ != 0.0F)
        update_coefficients(cutoff_hz_ * lookup_exp2_mod(depth_octaves_ * env));
    input = drive_input(clean(input));
    Stereo out{
        process_one(input.l, integrator1_l_, integrator2_l_, integrator3_l_, integrator4_l_, a1_, a2_, a3_, k_),
        process_one(input.r, integrator1_r_, integrator2_r_, integrator3_r_, integrator4_r_, a1_, a2_, a3_, k_),
    };
    if (!finite(out.l) || !finite(out.r)) {
        reset();
        flag_fault(EffectFaultCode::non_finite_output);
        return {};
    }
    return out;
}
void Filter::reset() noexcept {
    integrator1_l_ = integrator2_l_ = integrator3_l_ = integrator4_l_ = 0.0F;
    integrator1_r_ = integrator2_r_ = integrator3_r_ = integrator4_r_ = 0.0F;
    drive_prev_l_ = drive_prev_r_ = 0.0F;
    follower_.reset();
    clear_fault();
    update_coefficients(cutoff_hz_);
}
void Filter::copy_state_from(const Filter& other) noexcept { *this = other; }

void Gain::prepare(double sample_rate) noexcept {
    follower_.prepare(sample_rate);
    gain_linear_ = db_to_gain(gain_db_);
    update_gain_table();
    clear_fault();
}
bool Gain::set_parameter(ParameterId id, float value) noexcept {
    if (!finite(value)) return false;
    switch (id) {
    case ParameterId::gain_gain_db: set_gain_db(value); return true;
    case ParameterId::gain_depth_db: set_depth_db(value); return true;
    case ParameterId::gain_attack_ms: follower_.set_attack_ms(value); return true;
    case ParameterId::gain_release_ms: follower_.set_release_ms(value); return true;
    default: return false;
    }
}
void Gain::set_gain_db(float db) noexcept {
    if (!finite(db)) return;
    gain_db_ = std::clamp(db, -60.0F, 24.0F);
    gain_linear_ = db_to_gain(gain_db_);
}
void Gain::set_depth_db(float db) noexcept {
    if (!finite(db)) return;
    depth_db_ = std::clamp(db, -60.0F, 0.0F);
    update_gain_table();
}
void Gain::update_gain_table() noexcept {
    for (std::size_t i = 0; i < table_size; ++i) {
        const float env = static_cast<float>(i) / 256.0F;
        depth_table_[i] = db_to_gain(depth_db_ * env);
        reduction_table_[i] = -depth_db_ * env;
    }
}
Stereo Gain::apply(Stereo input, float envelope) noexcept {
    if (!finite(input.l) || !finite(input.r)) flag_fault(EffectFaultCode::non_finite_input);
    const float env = clamp_finite(envelope, 0.0F, 1.0F, 0.0F);
    const float depth = interpolate(depth_table_, env);
    gain_reduction_db_ = interpolate(reduction_table_, env);
    const float gain = gain_linear_ * depth;
    input = clean(input);
    const Stereo out{input.l * gain, input.r * gain};
    if (!finite(out.l) || !finite(out.r)) {
        flag_fault(EffectFaultCode::non_finite_output);
        return {};
    }
    return out;
}
Stereo Gain::process(Stereo input, const Stereo* sidechain) noexcept {
    if (sidechain && (!finite(sidechain->l) || !finite(sidechain->r)))
        flag_fault(EffectFaultCode::non_finite_input);
    const float env = follower_.process_detector(sidechain ? peak(*sidechain) : 0.0F);
    return apply(input, env);
}
Stereo Gain::process_modulated(Stereo input, float envelope) noexcept {
    if (!finite(envelope)) flag_fault(EffectFaultCode::non_finite_input);
    const float env = clamp_finite(envelope, 0.0F, 1.0F, 0.0F);
    (void)follower_.process_detector(env);
    return apply(input, env);
}
void Gain::reset() noexcept {
    follower_.reset();
    gain_reduction_db_ = 0.0F;
    clear_fault();
}
void Gain::copy_state_from(const Gain& other) noexcept { *this = other; }

void Saturation::prepare(double sample_rate) noexcept { (void)safe_rate(sample_rate); reset(); }
bool Saturation::set_parameter(ParameterId id, float value) noexcept {
    if (!finite(value)) return false;
    switch (id) {
    case ParameterId::saturation_drive_db: set_drive_db(value); return true;
    case ParameterId::saturation_mix: set_mix(value); return true;
    case ParameterId::saturation_oversample: set_oversample(value >= 0.5F); return true;
    default: return false;
    }
}
void Saturation::set_drive_db(float db) noexcept {
    if (!finite(db)) return;
    drive_db_ = std::clamp(db, 0.0F, 36.0F);
    drive_ = db_to_gain(drive_db_);
    drive_normalizer_ = std::tanh(drive_);
}
void Saturation::set_mix(float mix) noexcept { if (finite(mix)) mix_ = std::clamp(mix, 0.0F, 1.0F); }
float Saturation::shape(float sample) const noexcept { return std::tanh(sample * drive_) / drive_normalizer_; }
Stereo Saturation::process(Stereo input, const Stereo*) noexcept {
    if (!finite(input.l) || !finite(input.r)) flag_fault(EffectFaultCode::non_finite_input);
    input = clean(input);
    float wet_l{}, wet_r{};
    if (oversample_) {
        wet_l = 0.5F * (shape(0.5F * (previous_l_ + input.l)) + shape(input.l));
        wet_r = 0.5F * (shape(0.5F * (previous_r_ + input.r)) + shape(input.r));
    } else {
        wet_l = shape(input.l);
        wet_r = shape(input.r);
    }
    previous_l_ = input.l;
    previous_r_ = input.r;
    const Stereo out{input.l + mix_ * (wet_l - input.l), input.r + mix_ * (wet_r - input.r)};
    if (!finite(out.l) || !finite(out.r)) {
        flag_fault(EffectFaultCode::non_finite_output);
        return {};
    }
    return out;
}
void Saturation::reset() noexcept { previous_l_ = previous_r_ = 0.0F; clear_fault(); }
void Saturation::copy_state_from(const Saturation& other) noexcept { *this = other; }

float Reverb::DelayLine::read_write(float input) noexcept {
    if (data.empty()) return input;
    const float output = data[index];
    data[index] = finite(input) ? input : 0.0F;
    if (++index == data.size()) index = 0;
    return output;
}
void Reverb::DelayLine::clear() noexcept { std::fill(data.begin(), data.end(), 0.0F); index = 0; }
void Reverb::prepare(double sample_rate) {
    sample_rate_ = safe_rate(sample_rate);
    constexpr std::array<float, 4> left_ms{29.7F, 37.1F, 41.1F, 43.7F};
    constexpr std::array<float, 4> right_ms{31.1F, 38.5F, 42.7F, 45.1F};
    constexpr std::array<float, 2> allpass_ms{5.0F, 1.7F};
    for (std::size_t i = 0; i < 4; ++i) {
        const auto nl = std::max<std::size_t>(2, static_cast<std::size_t>(std::lround(sample_rate_ * left_ms[i] / 1000.0F)));
        const auto nr = std::max<std::size_t>(2, static_cast<std::size_t>(std::lround(sample_rate_ * right_ms[i] / 1000.0F)));
        combs_[i].data.assign(nl, 0.0F);
        combs_[i + 4].data.assign(nr, 0.0F);
    }
    for (std::size_t channel = 0; channel < 2; ++channel) {
        for (std::size_t stage = 0; stage < 2; ++stage) {
            const float ms = allpass_ms[stage] + (channel == 0 ? 0.0F : 0.37F);
            const auto n = std::max<std::size_t>(2, static_cast<std::size_t>(std::lround(sample_rate_ * ms / 1000.0F)));
            allpasses_[channel * 2 + stage].data.assign(n, 0.0F);
        }
    }
    tail_decay_ = static_cast<float>(std::exp(-1.0 / (0.85 * sample_rate_)));
    update_feedback();
    reset();
}
void Reverb::update_feedback() noexcept { feedback_ = std::clamp(0.70F + 0.27F * room_size_, 0.0F, 0.97F); }
bool Reverb::set_parameter(ParameterId id, float value) noexcept {
    if (!finite(value)) return false;
    switch (id) {
    case ParameterId::reverb_room_size: set_room_size(value); return true;
    case ParameterId::reverb_damping: set_damping(value); return true;
    case ParameterId::reverb_wet: set_wet(value); return true;
    default: return false;
    }
}
void Reverb::set_room_size(float value) noexcept { if (finite(value)) { room_size_ = std::clamp(value, 0.0F, 1.0F); update_feedback(); } }
void Reverb::set_damping(float value) noexcept { if (finite(value)) damping_ = std::clamp(value, 0.0F, 1.0F); }
void Reverb::set_wet(float value) noexcept { if (finite(value)) wet_ = std::clamp(value, 0.0F, 1.0F); }
Stereo Reverb::process(Stereo input, const Stereo*) noexcept {
    if (!finite(input.l) || !finite(input.r)) flag_fault(EffectFaultCode::non_finite_input);
    input = clean(input);
    const float in_l = 0.70F * input.l + 0.30F * input.r;
    const float in_r = 0.70F * input.r + 0.30F * input.l;
    float late_l{}, late_r{}, internal_peak{};
    for (std::size_t i = 0; i < 4; ++i) {
        DelayLine& left = combs_[i];
        DelayLine& right = combs_[i + 4];
        const float dl = left.data.empty() ? 0.0F : left.data[left.index];
        const float dr = right.data.empty() ? 0.0F : right.data[right.index];
        damping_state_[i] = dl * (1.0F - damping_) + damping_state_[i] * damping_;
        damping_state_[i + 4] = dr * (1.0F - damping_) + damping_state_[i + 4] * damping_;
        const float write_l = in_l + damping_state_[i] * feedback_;
        const float write_r = in_r + damping_state_[i + 4] * feedback_;
        if (!finite(write_l) || !finite(write_r)) flag_fault(EffectFaultCode::non_finite_output);
        (void)left.read_write(write_l);
        (void)right.read_write(write_r);
        late_l += dl * 0.25F;
        late_r += dr * 0.25F;
        internal_peak = std::max(internal_peak, std::max(std::abs(dl), std::abs(dr)));
    }
    for (std::size_t ch = 0; ch < 2; ++ch) {
        float& sample = ch == 0 ? late_l : late_r;
        for (std::size_t stage = 0; stage < 2; ++stage) {
            DelayLine& line = allpasses_[ch * 2 + stage];
            if (line.data.empty()) continue;
            const float delayed = line.data[line.index];
            const float write = sample + delayed * 0.5F;
            if (!finite(write)) flag_fault(EffectFaultCode::non_finite_output);
            line.data[line.index] = finite(write) ? write : 0.0F;
            if (++line.index == line.data.size()) line.index = 0;
            sample = delayed - sample;
        }
    }
    tail_level_ = std::max(internal_peak, tail_level_ * tail_decay_);
    const Stereo out{input.l * (1.0F - wet_) + late_l * wet_, input.r * (1.0F - wet_) + late_r * wet_};
    if (!finite(out.l) || !finite(out.r)) {
        reset();
        flag_fault(EffectFaultCode::non_finite_output);
        return {};
    }
    return out;
}
void Reverb::process(const Stereo* input, Stereo* output, std::uint32_t frames, const Stereo* sidechain) noexcept {
    if (!input || !output) return;
    for (std::uint32_t i = 0; i < frames; ++i) output[i] = process(input[i], sidechain ? &sidechain[i] : nullptr);
}
void Reverb::reset() noexcept {
    for (auto& line : combs_) line.clear();
    for (auto& line : allpasses_) line.clear();
    damping_state_.fill(0.0F);
    tail_level_ = 0.0F;
    clear_fault();
}
void Reverb::copy_state_from(const Reverb& other) noexcept {
    if (this == &other || sample_rate_ != other.sample_rate_) return;
    for (std::size_t i = 0; i < combs_.size(); ++i)
        if (combs_[i].data.size() != other.combs_[i].data.size()) return;
    for (std::size_t i = 0; i < allpasses_.size(); ++i)
        if (allpasses_[i].data.size() != other.allpasses_[i].data.size()) return;
    room_size_ = other.room_size_; damping_ = other.damping_; wet_ = other.wet_;
    feedback_ = other.feedback_; tail_level_ = other.tail_level_; damping_state_ = other.damping_state_;
    EffectFaultStatus::operator=(other);
    for (std::size_t i = 0; i < combs_.size(); ++i) {
        std::copy(other.combs_[i].data.begin(), other.combs_[i].data.end(), combs_[i].data.begin());
        combs_[i].index = other.combs_[i].index;
    }
    for (std::size_t i = 0; i < allpasses_.size(); ++i) {
        std::copy(other.allpasses_[i].data.begin(), other.allpasses_[i].data.end(), allpasses_[i].data.begin());
        allpasses_[i].index = other.allpasses_[i].index;
    }
}
bool Reverb::tail_active(float threshold) const noexcept { return finite(threshold) && tail_level_ > std::max(0.0F, threshold); }

void Equalizer::prepare(double sample_rate) noexcept { sample_rate_ = safe_rate(sample_rate); update_coefficients(); reset(); }
void Equalizer::update_coefficients() noexcept {
    frequency_ = std::clamp(frequency_, min_cutoff_hz, std::min(20000.0F, static_cast<float>(sample_rate_ * 0.49)));
    const float a = db_to_gain(gain_db_ * 0.5F);
    const float omega = 2.0F * pi * frequency_ / static_cast<float>(sample_rate_);
    const float sn = std::sin(omega), cs = std::cos(omega), alpha = sn / (2.0F * q_);
    const float a0 = 1.0F + alpha / a;
    b0_ = (1.0F + alpha * a) / a0; b1_ = (-2.0F * cs) / a0; b2_ = (1.0F - alpha * a) / a0;
    a1_ = (-2.0F * cs) / a0; a2_ = (1.0F - alpha / a) / a0;
}
bool Equalizer::set_parameter(ParameterId id, float value) noexcept {
    if (!finite(value)) return false;
    switch (id) {
    case ParameterId::equalizer_frequency: frequency_ = std::clamp(value, min_cutoff_hz, 20000.0F); break;
    case ParameterId::equalizer_gain_db: gain_db_ = std::clamp(value, -24.0F, 24.0F); break;
    case ParameterId::equalizer_q: q_ = std::clamp(value, 0.1F, 18.0F); break;
    default: return false;
    }
    update_coefficients();
    return true;
}
Stereo Equalizer::process(Stereo input, const Stereo*) noexcept {
    if (!finite(input.l) || !finite(input.r)) flag_fault(EffectFaultCode::non_finite_input);
    input = clean(input);
    const float l = b0_ * input.l + b1_ * x1_l_ + b2_ * x2_l_ - a1_ * y1_l_ - a2_ * y2_l_;
    const float r = b0_ * input.r + b1_ * x1_r_ + b2_ * x2_r_ - a1_ * y1_r_ - a2_ * y2_r_;
    x2_l_ = x1_l_; x1_l_ = input.l; y2_l_ = y1_l_; y1_l_ = l;
    x2_r_ = x1_r_; x1_r_ = input.r; y2_r_ = y1_r_; y1_r_ = r;
    if (!finite(l) || !finite(r)) {
        reset();
        flag_fault(EffectFaultCode::non_finite_output);
        return {};
    }
    return {l, r};
}
void Equalizer::reset() noexcept {
    x1_l_ = x2_l_ = y1_l_ = y2_l_ = x1_r_ = x2_r_ = y1_r_ = y2_r_ = 0.0F;
    clear_fault();
}
void Equalizer::copy_state_from(const Equalizer& other) noexcept { *this = other; }

void Compressor::prepare(double sample_rate) noexcept {
    sample_rate_ = safe_rate(sample_rate);
    attack_coefficient_ = coeff_for_ms(attack_ms_, sample_rate_);
    release_coefficient_ = coeff_for_ms(release_ms_, sample_rate_);
    makeup_ = db_to_gain(makeup_db_);
    update_threshold_shortcut();
    reset();
}
void Compressor::update_threshold_shortcut() noexcept {
    // Leave a wide margin for float/log rounding; values above this cached
    // conservative bound still use the original exact dB comparison.
    threshold_shortcut_amplitude_ =
        db_to_gain(threshold_db_ - compressor_threshold_shortcut_margin_db);
}
bool Compressor::set_parameter(ParameterId id, float value) noexcept {
    if (!finite(value)) return false;
    switch (id) {
    case ParameterId::compressor_threshold_db:
        threshold_db_ = std::clamp(value, -60.0F, 0.0F);
        update_threshold_shortcut();
        break;
    case ParameterId::compressor_ratio: ratio_ = std::clamp(value, 1.0F, 20.0F); break;
    case ParameterId::compressor_attack_ms: attack_ms_ = std::clamp(value, 0.1F, 200.0F); attack_coefficient_ = coeff_for_ms(attack_ms_, sample_rate_); break;
    case ParameterId::compressor_release_ms: release_ms_ = std::clamp(value, 1.0F, 2000.0F); release_coefficient_ = coeff_for_ms(release_ms_, sample_rate_); break;
    case ParameterId::compressor_makeup_db:
        makeup_db_ = std::clamp(value, -24.0F, 24.0F);
        makeup_ = db_to_gain(makeup_db_);
        break;
    default: return false;
    }
    return true;
}
Stereo Compressor::process(Stereo input, const Stereo* sidechain) noexcept {
    if (!finite(input.l) || !finite(input.r) ||
        (sidechain && (!finite(sidechain->l) || !finite(sidechain->r))))
        flag_fault(EffectFaultCode::non_finite_input);
    input = clean(input);
    const float detector = sidechain ? peak(*sidechain) : peak(input);
    const float c = detector > envelope_ ? attack_coefficient_ : release_coefficient_;
    envelope_ = detector + c * (envelope_ - detector);

    gain_reduction_db_ = 0.0F;
    if (envelope_ > threshold_shortcut_amplitude_) {
        const float level_db = 20.0F * std::log10(envelope_);
        if (level_db > threshold_db_)
            gain_reduction_db_ = (level_db - threshold_db_) * (1.0F - 1.0F / ratio_);
    }
    const float gain = gain_reduction_db_ == 0.0F
        ? makeup_ : makeup_ * db_to_gain(-gain_reduction_db_);
    const Stereo out{input.l * gain, input.r * gain};
    if (!finite(out.l) || !finite(out.r)) {
        reset();
        flag_fault(EffectFaultCode::non_finite_output);
        return {};
    }
    return out;
}
void Compressor::reset() noexcept { envelope_ = 0.0F; gain_reduction_db_ = 0.0F; clear_fault(); }
void Compressor::copy_state_from(const Compressor& other) noexcept { *this = other; }

void Delay::prepare(double sample_rate) {
    sample_rate_ = safe_rate(sample_rate);
    constexpr double max_seconds = 8.0;
    const auto max_samples = std::max<std::size_t>(2, static_cast<std::size_t>(sample_rate_ * max_seconds));
    left_.assign(max_samples, 0.0F);
    right_.assign(max_samples, 0.0F);
    update_delay_samples();
    reset();
}
void Delay::update_delay_samples() noexcept {
    if (left_.empty() || right_.empty()) return;
    const double milliseconds = sync_ ? 60000.0 * division_beats_ / tempo_bpm_ : time_ms_;
    const double requested = milliseconds * sample_rate_ / 1000.0;
    const auto samples = static_cast<std::size_t>(std::llround(std::clamp(
        requested, 1.0, static_cast<double>(left_.size() - 1))));
    delay_samples_ = samples;
}
void Delay::set_tempo_bpm(double bpm) noexcept {
    if (!std::isfinite(bpm) || bpm < 10.0 || bpm > 1000.0) {
        flag_fault(EffectFaultCode::invalid_tempo);
        return;
    }
    if (bpm == tempo_bpm_) return;
    tempo_bpm_ = bpm;
    if (sync_) update_delay_samples();
}
bool Delay::set_parameter(ParameterId id, float value) noexcept {
    if (!finite(value)) return false;
    switch (id) {
    case ParameterId::delay_time_ms:
        time_ms_ = std::clamp(value, 1.0F, 2000.0F);
        update_delay_samples();
        break;
    case ParameterId::delay_feedback: feedback_ = std::clamp(value, 0.0F, 0.95F); break;
    case ParameterId::delay_wet: wet_ = std::clamp(value, 0.0F, 1.0F); break;
    case ParameterId::delay_ping_pong: ping_pong_ = value >= 0.5F; break;
    case ParameterId::delay_sync: sync_ = value >= 0.5F; update_delay_samples(); break;
    case ParameterId::delay_division_beats:
        division_beats_ = std::clamp(value, 0.0625F, 16.0F);
        update_delay_samples();
        break;
    default: return false;
    }
    return true;
}
Stereo Delay::process(Stereo input, double bpm, const Stereo* sidechain) noexcept {
    set_tempo_bpm(bpm);
    return process(input, sidechain);
}
Stereo Delay::process(Stereo input, const Stereo*) noexcept {
    if (!finite(input.l) || !finite(input.r)) flag_fault(EffectFaultCode::non_finite_input);
    input = clean(input);
    if (left_.empty() || right_.empty()) return input;
    const std::size_t read_l = (index_ + left_.size() - delay_samples_) % left_.size();
    const std::size_t read_r = (index_ + right_.size() - delay_samples_) % right_.size();
    const float dl = left_[read_l], dr = right_[read_r];
    const float write_l = input.l + feedback_ * (ping_pong_ ? dr : dl);
    const float write_r = input.r + feedback_ * (ping_pong_ ? dl : dr);
    if (!finite(write_l) || !finite(write_r)) flag_fault(EffectFaultCode::non_finite_output);
    left_[index_] = finite(write_l) ? write_l : 0.0F;
    right_[index_] = finite(write_r) ? write_r : 0.0F;
    if (++index_ == left_.size()) index_ = 0;
    const Stereo out{input.l * (1.0F - wet_) + dl * wet_, input.r * (1.0F - wet_) + dr * wet_};
    if (!finite(out.l) || !finite(out.r)) {
        reset();
        flag_fault(EffectFaultCode::non_finite_output);
        return {};
    }
    return out;
}
void Delay::reset() noexcept {
    std::fill(left_.begin(), left_.end(), 0.0F);
    std::fill(right_.begin(), right_.end(), 0.0F);
    index_ = 0;
    clear_fault();
}
void Delay::copy_state_from(const Delay& other) noexcept {
    if (this == &other || left_.size() != other.left_.size() || right_.size() != other.right_.size()) return;
    std::copy(other.left_.begin(), other.left_.end(), left_.begin());
    std::copy(other.right_.begin(), other.right_.end(), right_.begin());
    index_ = other.index_;
    delay_samples_ = other.delay_samples_;
    time_ms_ = other.time_ms_;
    feedback_ = other.feedback_;
    wet_ = other.wet_;
    ping_pong_ = other.ping_pong_;
    sync_ = other.sync_;
    division_beats_ = other.division_beats_;
    tempo_bpm_ = other.tempo_bpm_;
    EffectFaultStatus::operator=(other);
}
void Limiter::prepare(double sample_rate) noexcept {
    (void)prepare(sample_rate, 0);
}
bool Limiter::prepare(double sample_rate, std::uint32_t lookahead_frames) noexcept {
    constexpr std::uint32_t max_lookahead_frames = 2048;
    if (lookahead_frames > max_lookahead_frames) return false;

    std::size_t ring_size{};
    std::size_t tree_leaf_base{};
    if (lookahead_frames != 0) {
        ring_size = static_cast<std::size_t>(lookahead_frames) + 1;
        tree_leaf_base = 1;
        while (tree_leaf_base < ring_size) tree_leaf_base *= 2;
        if (lookahead_ring_.size() != ring_size || peak_tree_.size() != tree_leaf_base * 2) {
            try {
                std::vector<BufferedFrame> new_ring(ring_size);
                std::vector<float> new_tree(tree_leaf_base * 2, 0.0F);
                lookahead_ring_.swap(new_ring);
                peak_tree_.swap(new_tree);
            } catch (...) {
                return false;
            }
        }
    } else {
        std::vector<BufferedFrame>().swap(lookahead_ring_);
        std::vector<float>().swap(peak_tree_);
        tree_leaf_base_ = 0;
    }
    sample_rate_ = safe_rate(sample_rate);
    release_coefficient_ = coeff_for_ms(80.0F, sample_rate_);
    lookahead_frames_ = lookahead_frames;
    if (lookahead_frames != 0) tree_leaf_base_ = tree_leaf_base;
    reset();
    return true;
}
bool Limiter::set_parameter(ParameterId id, float value) noexcept {
    // Lookahead changes alter prepared buffers and graph latency; only prepare()
    // may change it, never the live parameter path.
    if (id == ParameterId::limiter_lookahead_frames ||
        id != ParameterId::limiter_ceiling_db || !finite(value)) return false;
    ceiling_ = db_to_gain(std::clamp(value, -24.0F, 0.0F));
    return true;
}
void Limiter::update_peak_tree(std::size_t slot, float value) noexcept {
    std::size_t node = tree_leaf_base_ + slot;
    peak_tree_[node] = value;
    while (node > 1) {
        node /= 2;
        peak_tree_[node] = std::max(peak_tree_[node * 2], peak_tree_[node * 2 + 1]);
    }
}
Stereo Limiter::process_lookahead(Stereo input) noexcept {
    return process_window(input, lookahead_frames_ + 1U);
}
Stereo Limiter::process_window(Stereo input, std::uint32_t frames) noexcept {
    if (lookahead_frames_ == 0) return process(input);
    if (!finite(input.l) || !finite(input.r)) flag_fault(EffectFaultCode::non_finite_input);
    input = clean(input);

    const std::size_t slot = write_index_;
    lookahead_ring_[slot] = {input, ceiling_};
    update_peak_tree(slot, peak(input));
    if (buffered_frames_ < lookahead_ring_.size()) ++buffered_frames_;
    write_index_ = (slot + 1) % lookahead_ring_.size();

    if (buffered_frames_ <= lookahead_frames_) return {};

    // The write cursor now identifies the delayed output frame. Restrict the
    // detector to a circular prefix so a loop-end fence cannot see next-loop
    // samples already present in the lookahead history.
    const std::size_t window_size = std::min<std::size_t>(
        lookahead_ring_.size(), std::max<std::uint32_t>(frames, 1U));
    const auto range_peak = [this](std::size_t first, std::size_t last) noexcept {
        std::size_t left = tree_leaf_base_ + first;
        std::size_t right = tree_leaf_base_ + last;
        float result = 0.0F;
        while (left < right) {
            if ((left & 1U) != 0U) result = std::max(result, peak_tree_[left++]);
            if ((right & 1U) != 0U) result = std::max(result, peak_tree_[--right]);
            left /= 2;
            right /= 2;
        }
        return result;
    };
    float detector = 0.0F;
    if (window_size == lookahead_ring_.size()) {
        detector = peak_tree_[1];
    } else {
        const std::size_t first_count =
            std::min(window_size, lookahead_ring_.size() - write_index_);
        detector = range_peak(write_index_, write_index_ + first_count);
        if (first_count < window_size)
            detector = std::max(detector, range_peak(0, window_size - first_count));
    }

    const BufferedFrame& delayed = lookahead_ring_[write_index_];
    const float target_gain = detector > delayed.ceiling ? delayed.ceiling / detector : 1.0F;
    if (target_gain < gain_envelope_) {
        gain_envelope_ = target_gain;
    } else if (target_gain - gain_envelope_ <= 1.0e-6F) {
        gain_envelope_ = target_gain;
    } else {
        const float released_gain = target_gain + release_coefficient_ * (gain_envelope_ - target_gain);
        gain_envelope_ = released_gain > gain_envelope_ ? released_gain : target_gain;
    }

    const float delayed_peak = peak(delayed.input);
    const float safety_gain = delayed_peak > delayed.ceiling
                                  ? std::nextafter(delayed.ceiling / delayed_peak, 0.0F)
                                  : 1.0F;
    const float gain = std::min(gain_envelope_, safety_gain);
    const Stereo out{delayed.input.l * gain, delayed.input.r * gain};
    if (!finite(out.l) || !finite(out.r)) {
        gain_envelope_ = 1.0F;
        flag_fault(EffectFaultCode::non_finite_output);
        return {};
    }
    return out;
}
Stereo Limiter::process(Stereo input, const Stereo*) noexcept {
    if (lookahead_frames_ != 0) return process_lookahead(input);

    if (!finite(input.l) || !finite(input.r)) flag_fault(EffectFaultCode::non_finite_input);
    input = clean(input);

    const float detector = peak(input);
    const float target_gain = detector > ceiling_ ? ceiling_ / detector : 1.0F;
    if (target_gain < gain_envelope_) {
        gain_envelope_ = target_gain;
    } else if (target_gain - gain_envelope_ <= 1.0e-6F) {
        gain_envelope_ = target_gain;
    } else {
        const float released_gain = target_gain + release_coefficient_ * (gain_envelope_ - target_gain);
        // Snap a stalled one-pole tail once its increment falls below float precision.
        gain_envelope_ = released_gain > gain_envelope_ ? released_gain : target_gain;
    }

    const float safety_gain = detector > ceiling_ ? std::nextafter(ceiling_ / detector, 0.0F) : 1.0F;
    const float gain = std::min(gain_envelope_, safety_gain);
    const Stereo out{input.l * gain, input.r * gain};
    if (!finite(out.l) || !finite(out.r)) {
        gain_envelope_ = 1.0F;
        flag_fault(EffectFaultCode::non_finite_output);
        return {};
    }
    return out;
}
void Limiter::restore_gain_envelope(float value) noexcept {
    gain_envelope_ = finite(value) ? std::clamp(value, 0.0F, 1.0F) : 1.0F;
}
void Limiter::reset() noexcept {
    gain_envelope_ = 1.0F;
    std::fill(lookahead_ring_.begin(), lookahead_ring_.end(), BufferedFrame{});
    std::fill(peak_tree_.begin(), peak_tree_.end(), 0.0F);
    write_index_ = 0;
    buffered_frames_ = 0;
    clear_fault();
}
void Limiter::copy_state_from(const Limiter& other) noexcept {
    if (this == &other || lookahead_frames_ != other.lookahead_frames_ ||
        lookahead_ring_.size() != other.lookahead_ring_.size() ||
        peak_tree_.size() != other.peak_tree_.size() ||
        tree_leaf_base_ != other.tree_leaf_base_) return;
    sample_rate_ = other.sample_rate_;
    ceiling_ = other.ceiling_;
    release_coefficient_ = other.release_coefficient_;
    gain_envelope_ = other.gain_envelope_;
    std::copy(other.lookahead_ring_.begin(), other.lookahead_ring_.end(), lookahead_ring_.begin());
    std::copy(other.peak_tree_.begin(), other.peak_tree_.end(), peak_tree_.begin());
    write_index_ = other.write_index_;
    buffered_frames_ = other.buffered_frames_;
    EffectFaultStatus::operator=(other);
}

void StereoWidth::prepare(double sample_rate) noexcept { (void)safe_rate(sample_rate); clear_fault(); }
bool StereoWidth::set_parameter(ParameterId id, float value) noexcept {
    if (id != ParameterId::stereo_width || !finite(value)) return false;
    width_ = std::clamp(value, 0.0F, 2.0F);
    return true;
}
Stereo StereoWidth::process(Stereo input, const Stereo*) noexcept {
    if (!finite(input.l) || !finite(input.r)) flag_fault(EffectFaultCode::non_finite_input);
    input = clean(input);
    const float mid = 0.5F * (input.l + input.r), side = 0.5F * (input.l - input.r) * width_;
    const Stereo out{mid + side, mid - side};
    if (!finite(out.l) || !finite(out.r)) {
        flag_fault(EffectFaultCode::non_finite_output);
        return {};
    }
    return out;
}
void StereoWidth::reset() noexcept { clear_fault(); }
void StereoWidth::copy_state_from(const StereoWidth& other) noexcept {
    width_ = other.width_;
    EffectFaultStatus::operator=(other);
}

void Lfo::prepare(double sample_rate) noexcept {
    sample_rate_ = safe_rate(sample_rate);
    (void)lfo_sine_table();
    update_increment();
    reset();
}
void Lfo::update_increment() noexcept {
    const double frequency = sync_ ? tempo_bpm_ / (60.0 * std::max<double>(division_beats_, 0.0625))
                                  : rate_hz_;
    phase_increment_ = frequency / sample_rate_;
}
bool Lfo::set_parameter(ParameterId id, float value) noexcept {
    if (!finite(value)) return false;
    switch (id) {
    case ParameterId::lfo_enabled: enabled_ = value >= 0.5F; return true;
    case ParameterId::lfo_sync: sync_ = value >= 0.5F; update_increment(); return true;
    case ParameterId::lfo_rate_hz:
        rate_hz_ = std::clamp(value, 0.01F, 40.0F);
        update_increment();
        return true;
    case ParameterId::lfo_division_beats:
        division_beats_ = std::clamp(value, 0.0625F, 16.0F);
        update_increment();
        return true;
    case ParameterId::lfo_shape:
        shape_ = static_cast<LfoShape>(std::lround(std::clamp(value, 0.0F, 5.0F)));
        return true;
    case ParameterId::lfo_phase_degrees:
        phase_degrees_ = std::clamp(value, 0.0F, 360.0F);
        return true;
    default:
        break;
    }
    const auto raw_id = static_cast<std::uint16_t>(id);
    constexpr std::uint16_t curve_first = static_cast<std::uint16_t>(ParameterId::lfo_curve_00);
    constexpr std::uint16_t curve_last = static_cast<std::uint16_t>(ParameterId::lfo_curve_31);
    if (raw_id >= curve_first && raw_id <= curve_last) {
        curve_points_[raw_id - curve_first] = std::clamp(value, 0.0F, 1.0F);
        return true;
    }
    return false;
}
bool Lfo::set_curve(std::span<const float> values) noexcept {
    if (values.size() != curve_points_.size()) return false;
    for (float value : values) if (!finite(value)) return false;
    for (std::size_t i = 0; i < values.size(); ++i)
        curve_points_[i] = std::clamp(values[i], 0.0F, 1.0F);
    return true;
}
float Lfo::value_at_phase(double phase) const noexcept {
    double p = phase + static_cast<double>(phase_degrees_) / 360.0;
    if (p >= 1.0) p -= 1.0;
    switch (shape_) {
    case LfoShape::sine:
        return lookup_lfo_sine(p);
    case LfoShape::triangle:
        return static_cast<float>(p < 0.5 ? 2.0 * p : 2.0 - 2.0 * p);
    case LfoShape::square:
        return p < 0.5 ? 1.0F : 0.0F;
    case LfoShape::saw_up:
        return static_cast<float>(p);
    case LfoShape::saw_down:
        return static_cast<float>(1.0 - p);
    case LfoShape::user_curve: {
        const double position = p * static_cast<double>(curve_points_.size());
        const auto index = static_cast<std::size_t>(position);
        const auto next = (index + 1) % curve_points_.size();
        const float fraction = static_cast<float>(position - static_cast<double>(index));
        return curve_points_[index] + (curve_points_[next] - curve_points_[index]) * fraction;
    }
    }
    return 0.0F;
}
float Lfo::process_sample(double quarter_note_bpm) noexcept {
    if (!std::isfinite(quarter_note_bpm) || quarter_note_bpm < 10.0 || quarter_note_bpm > 1000.0) {
        flag_fault(EffectFaultCode::invalid_tempo);
    } else if (quarter_note_bpm != tempo_bpm_) {
        tempo_bpm_ = quarter_note_bpm;
        if (sync_) update_increment();
    }
    output_ = enabled_ ? std::clamp(value_at_phase(phase_), 0.0F, 1.0F) : 0.0F;
    phase_ += phase_increment_;
    if (phase_ >= 1.0) phase_ -= 1.0;
    if (phase_ < 0.0 || !std::isfinite(phase_)) {
        phase_ = 0.0;
        flag_fault(EffectFaultCode::non_finite_output);
    }
    return output_;
}
Stereo Lfo::process_audio(Stereo input, double quarter_note_bpm) noexcept {
    if (!finite(input.l) || !finite(input.r)) flag_fault(EffectFaultCode::non_finite_input);
    (void)process_sample(quarter_note_bpm);
    return clean(input);
}
void Lfo::reset() noexcept {
    phase_ = 0.0;
    output_ = 0.0F;
    clear_fault();
    update_increment();
}
void Lfo::copy_state_from(const Lfo& other) noexcept { *this = other; }

bool Macro::set_parameter(ParameterId id, float value) noexcept {
    if (id != ParameterId::macro_value || !finite(value)) return false;
    set_value(value);
    return true;
}
void Macro::set_value(float value) noexcept {
    if (!finite(value)) {
        flag_fault(EffectFaultCode::non_finite_input);
        return;
    }
    value_ = std::clamp(value, 0.0F, 1.0F);
}
void Macro::reset() noexcept { clear_fault(); }
void Macro::copy_state_from(const Macro& other) noexcept { *this = other; }
Stereo Macro::process_audio(Stereo input) noexcept {
    if (!finite(input.l) || !finite(input.r)) flag_fault(EffectFaultCode::non_finite_input);
    return clean(input);
}
} // namespace divisi
