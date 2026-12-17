#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>
#include <atomic>

#include <divisi/types.hpp>

namespace divisi {

enum class EffectKind : std::uint8_t {
    envelope,
    filter,
    gain,
    saturation,
    reverb,
    equalizer,
    compressor,
    delay,
    limiter,
    stereo_width,
    lfo,
    macro,
    mastering = 12,
};

/// Numeric IDs are stable across UI labels and parameter ordering.
enum class ParameterId : std::uint16_t {
    envelope_attack_ms = 0x0101,
    envelope_release_ms = 0x0102,
    envelope_out = 0x0103,
    filter_cutoff = 0x0201,
    filter_resonance = 0x0202,
    filter_mode = 0x0203,
    filter_depth_octaves = 0x0204,
    filter_attack_ms = 0x0205,
    filter_release_ms = 0x0206,
    gain_gain_db = 0x0301,
    gain_depth_db = 0x0302,
    gain_attack_ms = 0x0303,
    gain_release_ms = 0x0304,
    saturation_drive_db = 0x0401,
    saturation_mix = 0x0402,
    saturation_oversample = 0x0403,
    reverb_room_size = 0x0501,
    reverb_damping = 0x0502,
    reverb_wet = 0x0503,
    equalizer_frequency = 0x0601,
    equalizer_gain_db = 0x0602,
    equalizer_q = 0x0603,
    compressor_threshold_db = 0x0701,
    compressor_ratio = 0x0702,
    compressor_attack_ms = 0x0703,
    compressor_release_ms = 0x0704,
    compressor_makeup_db = 0x0705,
    delay_time_ms = 0x0801,
    delay_feedback = 0x0802,
    delay_wet = 0x0803,
    delay_ping_pong = 0x0804,
    delay_sync = 0x0805,
    delay_division_beats = 0x0806,
    limiter_ceiling_db = 0x0901,
    limiter_lookahead_frames = 0x0902,
    stereo_width = 0x0a01,
    lfo_enabled = 0x0b01,
    lfo_sync = 0x0b02,
    lfo_rate_hz = 0x0b03,
    lfo_division_beats = 0x0b04,
    lfo_shape = 0x0b05,
    lfo_phase_degrees = 0x0b06,
    lfo_out = 0x0b07,
    lfo_curve_00 = 0x0b20,
    lfo_curve_01 = 0x0b21,
    lfo_curve_02 = 0x0b22,
    lfo_curve_03 = 0x0b23,
    lfo_curve_04 = 0x0b24,
    lfo_curve_05 = 0x0b25,
    lfo_curve_06 = 0x0b26,
    lfo_curve_07 = 0x0b27,
    lfo_curve_08 = 0x0b28,
    lfo_curve_09 = 0x0b29,
    lfo_curve_10 = 0x0b2a,
    lfo_curve_11 = 0x0b2b,
    lfo_curve_12 = 0x0b2c,
    lfo_curve_13 = 0x0b2d,
    lfo_curve_14 = 0x0b2e,
    lfo_curve_15 = 0x0b2f,
    lfo_curve_16 = 0x0b30,
    lfo_curve_17 = 0x0b31,
    lfo_curve_18 = 0x0b32,
    lfo_curve_19 = 0x0b33,
    lfo_curve_20 = 0x0b34,
    lfo_curve_21 = 0x0b35,
    lfo_curve_22 = 0x0b36,
    lfo_curve_23 = 0x0b37,
    lfo_curve_24 = 0x0b38,
    lfo_curve_25 = 0x0b39,
    lfo_curve_26 = 0x0b3a,
    lfo_curve_27 = 0x0b3b,
    lfo_curve_28 = 0x0b3c,
    lfo_curve_29 = 0x0b3d,
    lfo_curve_30 = 0x0b3e,
    lfo_curve_31 = 0x0b3f,
    macro_value = 0x0c01,
    macro_out = 0x0c02,
    filter_drive_db = 0x0207,
    filter_oversample = 0x0208,
    mastering_threshold_dbfs = 0x0D01,
    mastering_ratio = 0x0D02,
    mastering_attack_ms = 0x0D03,
    mastering_release_ms = 0x0D04,
    mastering_maximum_reduction_db = 0x0D05,
    mastering_width = 0x0D06,
    mastering_low_mono_hz = 0x0D07,
    mastering_low_mono_amount = 0x0D08,
    mastering_band1_enabled = 0x0D09,
    mastering_band1_center_hz = 0x0D0A,
    mastering_band1_gain_db = 0x0D0B,
    mastering_band1_q = 0x0D0C,
    mastering_band1_threshold_dbfs = 0x0D0D,
    mastering_band1_dynamic_range_db = 0x0D0E,
    mastering_band2_enabled = 0x0D0F,
    mastering_band2_center_hz = 0x0D10,
    mastering_band2_gain_db = 0x0D11,
    mastering_band2_q = 0x0D12,
    mastering_band2_threshold_dbfs = 0x0D13,
    mastering_band2_dynamic_range_db = 0x0D14,
    mastering_band3_enabled = 0x0D15,
    mastering_band3_center_hz = 0x0D16,
    mastering_band3_gain_db = 0x0D17,
    mastering_band3_q = 0x0D18,
    mastering_band3_threshold_dbfs = 0x0D19,
    mastering_band3_dynamic_range_db = 0x0D1A,
    mastering_bypass = 0x0D1B,
};

enum class FilterMode : std::uint8_t { low_pass, high_pass, band_pass, notch, low_pass_24 };

enum class EffectFaultCode : std::uint8_t {
    none = 0,
    non_finite_input = 1,
    non_finite_output = 2,
    invalid_tempo = 3,
};

struct EffectDescriptor {
    EffectKind kind{};
    std::string_view deviceKind;
    std::string_view name;
};

/// Lock-free latched finite-output diagnostic; Engine drains it by node ID.
class EffectFaultStatus {
public:
    static_assert(std::atomic<std::uint8_t>::is_always_lock_free);
    EffectFaultStatus() noexcept = default;
    EffectFaultStatus(const EffectFaultStatus& other) noexcept
        : fault_code_(other.fault_code_.load(std::memory_order_relaxed)) {}
    EffectFaultStatus& operator=(const EffectFaultStatus& other) noexcept {
        if (this != &other)
            fault_code_.store(other.fault_code_.load(std::memory_order_relaxed), std::memory_order_relaxed);
        return *this;
    }
    [[nodiscard]] bool faulted() const noexcept {
        return fault_code_.load(std::memory_order_relaxed) != static_cast<std::uint8_t>(EffectFaultCode::none);
    }
    [[nodiscard]] EffectFaultCode fault_code() const noexcept {
        return static_cast<EffectFaultCode>(fault_code_.load(std::memory_order_relaxed));
    }
    [[nodiscard]] EffectFaultCode consume_fault_code() noexcept {
        return static_cast<EffectFaultCode>(fault_code_.exchange(
            static_cast<std::uint8_t>(EffectFaultCode::none), std::memory_order_relaxed));
    }
    [[nodiscard]] bool consume_fault() noexcept { return consume_fault_code() != EffectFaultCode::none; }
    void clear_fault() noexcept {
        fault_code_.store(static_cast<std::uint8_t>(EffectFaultCode::none), std::memory_order_relaxed);
    }
protected:
    void flag_fault(EffectFaultCode code = EffectFaultCode::non_finite_output) noexcept {
        auto expected = static_cast<std::uint8_t>(EffectFaultCode::none);
        (void)fault_code_.compare_exchange_strong(expected, static_cast<std::uint8_t>(code),
                                                  std::memory_order_relaxed);
    }
private:
    std::atomic<std::uint8_t> fault_code_{static_cast<std::uint8_t>(EffectFaultCode::none)};
};

struct ModulationSourceSpec {
    EffectKind kind{};
    ParameterId id{ParameterId::envelope_out};
    std::string_view key;
    std::string_view name;
    std::string_view unit;
    double min{};
    double max{1.0};
};

/// The returned catalogs are static and do not allocate on lookup.
[[nodiscard]] std::span<const EffectDescriptor> effect_catalog() noexcept;
[[nodiscard]] std::span<const ParamSpec> effect_parameters(EffectKind kind) noexcept;
[[nodiscard]] bool parameter_id(EffectKind kind, std::string_view key, ParameterId& result) noexcept;
/// Resolves only globally unambiguous keys; prefer the kind-qualified overload.
[[nodiscard]] bool parameter_id(std::string_view key, ParameterId& result) noexcept;
[[nodiscard]] std::string_view parameter_key(ParameterId id) noexcept;
[[nodiscard]] std::span<const ModulationSourceSpec> modulation_source_catalog() noexcept;

class EnvelopeFollower : public EffectFaultStatus {
public:
    void prepare(double sample_rate) noexcept;
    bool set_parameter(ParameterId id, float value) noexcept;
    void set_attack_ms(float value) noexcept;
    void set_release_ms(float value) noexcept;
    void reset() noexcept;
    void copy_state_from(const EnvelopeFollower& other) noexcept;

    /// Peak detector; a null sidechain uses the input signal.
    [[nodiscard]] float process_detector(float detector) noexcept;
    [[nodiscard]] float process(Stereo input, const Stereo* sidechain = nullptr) noexcept;
    [[nodiscard]] Stereo process_audio(Stereo input, const Stereo* sidechain = nullptr) noexcept;
    /// Legacy raw detector envelope (preserves P1 headroom up to 16).
    [[nodiscard]] float value() const noexcept { return envelope_; }
    /// Normalized [0,1] port for new global modulation routes.
    [[nodiscard]] float normalized_output() const noexcept;
    [[nodiscard]] float attack_ms() const noexcept { return attack_ms_; }
    [[nodiscard]] float release_ms() const noexcept { return release_ms_; }

private:
    void update_coefficients() noexcept;
    double sample_rate_{48000.0};
    float attack_ms_{2.0F};
    float release_ms_{150.0F};
    float attack_coefficient_{};
    float release_coefficient_{};
    float envelope_{};
};

class Filter : public EffectFaultStatus {
public:
    void prepare(double sample_rate) noexcept;
    bool set_parameter(ParameterId id, float value) noexcept;
    void set_cutoff(float hz) noexcept;
    void set_resonance(float q) noexcept;
    void set_mode(FilterMode mode) noexcept;
    void set_drive_db(float db) noexcept;
    void set_oversample(bool enabled) noexcept { oversample_ = enabled; }
    void set_modulation_depth(float octaves) noexcept;
    void reset() noexcept;
    void copy_state_from(const Filter& other) noexcept;

    [[nodiscard]] Stereo process(Stereo input, const Stereo* sidechain = nullptr) noexcept;
    [[nodiscard]] Stereo process_modulated(Stereo input, float envelope) noexcept;
    [[nodiscard]] float cutoff() const noexcept { return cutoff_hz_; }
    [[nodiscard]] float effective_cutoff() const noexcept { return effective_cutoff_hz_; }
    [[nodiscard]] float envelope() const noexcept { return follower_.value(); }
    [[nodiscard]] float resonance() const noexcept { return resonance_; }
    [[nodiscard]] FilterMode mode() const noexcept { return mode_; }
    [[nodiscard]] float depth_octaves() const noexcept { return depth_octaves_; }
    [[nodiscard]] float drive_db() const noexcept { return drive_db_; }
    [[nodiscard]] bool oversample() const noexcept { return oversample_; }

private:
    void update_coefficients(float cutoff_hz) noexcept;
    [[nodiscard]] Stereo drive_input(Stereo input) noexcept;
    [[nodiscard]] float process_one(float input, float& integrator1, float& integrator2,
                                    float& integrator3, float& integrator4,
                                    float a1, float a2, float a3, float k) noexcept;
    double sample_rate_{48000.0};
    float cutoff_hz_{12000.0F};
    float effective_cutoff_hz_{12000.0F};
    float resonance_{0.70710678F};
    float depth_octaves_{};
    float drive_db_{};
    float drive_{1.0F};
    float drive_normalizer_{0.76159416F};
    float drive_prev_l_{}, drive_prev_r_{};
    bool oversample_{};
    float g_{}, a1_{1.0F}, a2_{}, a3_{}, k_{1.41421356F};
    float coefficient_resonance_{};
    double coefficient_sample_rate_{};
    float integrator1_l_{}, integrator2_l_{}, integrator1_r_{}, integrator2_r_{};
    float integrator3_l_{}, integrator4_l_{}, integrator3_r_{}, integrator4_r_{};
    FilterMode mode_{FilterMode::low_pass};
    EnvelopeFollower follower_{};
};

class Gain : public EffectFaultStatus {
public:
    void prepare(double sample_rate) noexcept;
    bool set_parameter(ParameterId id, float value) noexcept;
    void set_gain_db(float db) noexcept;
    void set_depth_db(float db) noexcept;
    void reset() noexcept;
    void copy_state_from(const Gain& other) noexcept;

    [[nodiscard]] Stereo process(Stereo input, const Stereo* sidechain = nullptr) noexcept;
    [[nodiscard]] Stereo process_modulated(Stereo input, float envelope) noexcept;
    [[nodiscard]] float envelope() const noexcept { return follower_.value(); }
    [[nodiscard]] float gain_reduction_db() const noexcept { return gain_reduction_db_; }
    [[nodiscard]] float gain_db() const noexcept { return gain_db_; }
    [[nodiscard]] float depth_db() const noexcept { return depth_db_; }

private:
    void update_gain_table() noexcept;
    [[nodiscard]] Stereo apply(Stereo input, float envelope) noexcept;
    static constexpr std::size_t table_size = 257;
    float gain_db_{};
    float depth_db_{};
    float gain_linear_{1.0F};
    std::array<float, table_size> depth_table_{};
    std::array<float, table_size> reduction_table_{};
    float gain_reduction_db_{};
    EnvelopeFollower follower_{};
};

class Saturation : public EffectFaultStatus {
public:
    void prepare(double sample_rate) noexcept;
    bool set_parameter(ParameterId id, float value) noexcept;
    void set_drive_db(float db) noexcept;
    void set_mix(float mix) noexcept;
    void set_oversample(bool enabled) noexcept { oversample_ = enabled; }
    void reset() noexcept;
    void copy_state_from(const Saturation& other) noexcept;
    [[nodiscard]] Stereo process(Stereo input, const Stereo* sidechain = nullptr) noexcept;
    [[nodiscard]] float drive_db() const noexcept { return drive_db_; }
    [[nodiscard]] float mix() const noexcept { return mix_; }

private:
    [[nodiscard]] float shape(float sample) const noexcept;
    float drive_db_{};
    float drive_{1.0F};
    float drive_normalizer_{0.76159416F};
    float mix_{1.0F};
    float previous_l_{}, previous_r_{};
    bool oversample_{};
};

class Reverb : public EffectFaultStatus {
public:
    void prepare(double sample_rate);
    bool set_parameter(ParameterId id, float value) noexcept;
    void set_room_size(float value) noexcept;
    void set_damping(float value) noexcept;
    void set_wet(float value) noexcept;
    void reset() noexcept;
    void copy_state_from(const Reverb& other) noexcept;
    [[nodiscard]] Stereo process(Stereo input, const Stereo* sidechain = nullptr) noexcept;
    void process(const Stereo* input, Stereo* output, std::uint32_t frames,
                 const Stereo* sidechain = nullptr) noexcept;
    [[nodiscard]] float tail_level() const noexcept { return tail_level_; }
    [[nodiscard]] bool tail_active(float threshold = 1.0e-5F) const noexcept;
    [[nodiscard]] float room_size() const noexcept { return room_size_; }
    [[nodiscard]] float damping() const noexcept { return damping_; }
    [[nodiscard]] float wet() const noexcept { return wet_; }

private:
    struct DelayLine {
        std::vector<float> data;
        std::size_t index{};
        float read_write(float input) noexcept;
        void clear() noexcept;
    };
    void update_feedback() noexcept;
    double sample_rate_{48000.0};
    std::array<DelayLine, 8> combs_{};
    std::array<DelayLine, 4> allpasses_{};
    std::array<float, 8> damping_state_{};
    float room_size_{0.72F};
    float damping_{0.25F};
    float wet_{0.25F};
    float feedback_{0.84F};
    float tail_decay_{0.9999F};
    float tail_level_{};
};

class Equalizer : public EffectFaultStatus {
public:
    void prepare(double sample_rate) noexcept;
    bool set_parameter(ParameterId id, float value) noexcept;
    void reset() noexcept;
    void copy_state_from(const Equalizer& other) noexcept;
    [[nodiscard]] Stereo process(Stereo input, const Stereo* sidechain = nullptr) noexcept;
private:
    void update_coefficients() noexcept;
    double sample_rate_{48000.0};
    float frequency_{1000.0F}, gain_db_{}, q_{0.70710678F};
    float b0_{1.0F}, b1_{}, b2_{}, a1_{}, a2_{};
    float x1_l_{}, x2_l_{}, y1_l_{}, y2_l_{};
    float x1_r_{}, x2_r_{}, y1_r_{}, y2_r_{};
};

class Compressor : public EffectFaultStatus {
public:
    void prepare(double sample_rate) noexcept;
    bool set_parameter(ParameterId id, float value) noexcept;
    void reset() noexcept;
    void copy_state_from(const Compressor& other) noexcept;
    [[nodiscard]] Stereo process(Stereo input, const Stereo* sidechain = nullptr) noexcept;
    [[nodiscard]] float gain_reduction_db() const noexcept { return gain_reduction_db_; }
private:
    void update_threshold_shortcut() noexcept;
    double sample_rate_{48000.0};
    float threshold_db_{-18.0F}, ratio_{4.0F}, makeup_db_{}, makeup_{1.0F};
    float attack_ms_{10.0F}, release_ms_{100.0F};
    float attack_coefficient_{}, release_coefficient_{}, envelope_{};
    float threshold_shortcut_amplitude_{};
    float gain_reduction_db_{};
};

class Delay : public EffectFaultStatus {
public:
    void prepare(double sample_rate);
    bool set_parameter(ParameterId id, float value) noexcept;
    void reset() noexcept;
    void copy_state_from(const Delay& other) noexcept;
    [[nodiscard]] Stereo process(Stereo input, const Stereo* sidechain = nullptr) noexcept;
    [[nodiscard]] Stereo process(Stereo input, double bpm, const Stereo* sidechain = nullptr) noexcept;
    void set_tempo_bpm(double bpm) noexcept;
    [[nodiscard]] double tempo_bpm() const noexcept { return tempo_bpm_; }
    [[nodiscard]] double division_beats() const noexcept { return division_beats_; }
    [[nodiscard]] double effective_time_ms() const noexcept {
        return sample_rate_ > 0.0 ? 1000.0 * static_cast<double>(delay_samples_) / sample_rate_ : time_ms_;
    }
private:
    void update_delay_samples() noexcept;
    double sample_rate_{48000.0};
    std::vector<float> left_, right_;
    std::size_t index_{}, delay_samples_{24000};
    float time_ms_{500.0F}, feedback_{0.35F}, wet_{0.25F};
    bool ping_pong_{};
    bool sync_{};
    double division_beats_{1.0};
    double tempo_bpm_{120.0};
};

class Limiter : public EffectFaultStatus {
public:
    /// The original one-argument preparation keeps the zero-latency API and path.
    void prepare(double sample_rate) noexcept;
    /// Control-thread opt-in. Lookahead is an integral 0..2048 sample delay.
    /// Nonzero latency emits D silent frames, then processes with D frames of lookahead.
    /// Invalid durations or allocation failure leave the current preparation intact.
    bool prepare(double sample_rate, std::uint32_t lookahead_frames) noexcept;
    bool set_parameter(ParameterId id, float value) noexcept;
    void reset() noexcept;
    /// Copies state when latency and buffer layout match; incompatible instances are unchanged.
    void copy_state_from(const Limiter& other) noexcept;
    [[nodiscard]] Stereo process(Stereo input, const Stereo* sidechain = nullptr) noexcept;
    /// Processes a lookahead frame while limiting its detector window to at
    /// most `frames` frames beginning with the delayed output frame.
    [[nodiscard]] Stereo process_window(Stereo input, std::uint32_t frames) noexcept;
    [[nodiscard]] std::uint32_t latency_frames() const noexcept { return lookahead_frames_; }
    [[nodiscard]] float gain_envelope() const noexcept { return gain_envelope_; }
    /// Restores gain state without clearing the prepared lookahead history.
    void restore_gain_envelope(float value) noexcept;
private:
    struct BufferedFrame {
        Stereo input{};
        float ceiling{};
    };
    void update_peak_tree(std::size_t slot, float value) noexcept;
    [[nodiscard]] Stereo process_lookahead(Stereo input) noexcept;
    double sample_rate_{48000.0};
    float ceiling_{0.89125094F};
    float release_coefficient_{0.99973965F};
    float gain_envelope_{1.0F};
    std::vector<BufferedFrame> lookahead_ring_;
    std::vector<float> peak_tree_;
    std::size_t tree_leaf_base_{};
    std::size_t write_index_{};
    std::size_t buffered_frames_{};
    std::uint32_t lookahead_frames_{};
};

class StereoWidth : public EffectFaultStatus {
public:
    void prepare(double sample_rate) noexcept;
    bool set_parameter(ParameterId id, float value) noexcept;
    void reset() noexcept;
    void copy_state_from(const StereoWidth& other) noexcept;
    [[nodiscard]] Stereo process(Stereo input, const Stereo* sidechain = nullptr) noexcept;
private:
    float width_{1.0F};
};

enum class LfoShape : std::uint8_t { sine, triangle, square, saw_up, saw_down, user_curve };

class Lfo : public EffectFaultStatus {
public:
    void prepare(double sample_rate) noexcept;
    bool set_parameter(ParameterId id, float value) noexcept;
    bool set_curve(std::span<const float> values) noexcept;
    void reset() noexcept;
    void copy_state_from(const Lfo& other) noexcept;
    [[nodiscard]] float process_sample(double quarter_note_bpm) noexcept;
    [[nodiscard]] Stereo process_audio(Stereo input, double quarter_note_bpm) noexcept;
    [[nodiscard]] float output() const noexcept { return output_; }
    [[nodiscard]] double phase() const noexcept { return phase_; }
    [[nodiscard]] bool enabled() const noexcept { return enabled_; }
    [[nodiscard]] bool synced() const noexcept { return sync_; }
    [[nodiscard]] LfoShape shape() const noexcept { return shape_; }
    [[nodiscard]] float rate_hz() const noexcept { return rate_hz_; }
    [[nodiscard]] float division_beats() const noexcept { return division_beats_; }

private:
    void update_increment() noexcept;
    [[nodiscard]] float value_at_phase(double phase) const noexcept;
    double sample_rate_{48000.0};
    double phase_{};
    double phase_increment_{};
    double tempo_bpm_{120.0};
    float rate_hz_{1.0F};
    float division_beats_{1.0F};
    float phase_degrees_{};
    float output_{};
    std::array<float, 32> curve_points_ = [] {
        std::array<float, 32> points{};
        points.fill(0.5F);
        return points;
    }();
    LfoShape shape_{LfoShape::sine};
    bool enabled_{};
    bool sync_{};
};

class Macro : public EffectFaultStatus {
public:
    bool set_parameter(ParameterId id, float value) noexcept;
    void set_value(float value) noexcept;
    void reset() noexcept;
    void copy_state_from(const Macro& other) noexcept;
    [[nodiscard]] float output() const noexcept { return value_; }
    [[nodiscard]] Stereo process_audio(Stereo input) noexcept;
private:
    float value_{};
};

} // namespace divisi
