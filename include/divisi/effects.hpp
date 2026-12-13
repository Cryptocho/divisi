#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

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
    limiter_ceiling_db = 0x0901,
    stereo_width = 0x0a01,
};

enum class FilterMode : std::uint8_t { low_pass, high_pass, band_pass, notch, low_pass_24 };

struct EffectDescriptor {
    EffectKind kind{};
    std::string_view deviceKind;
    std::string_view name;
};

/// The returned catalogs are static and do not allocate on lookup.
[[nodiscard]] std::span<const EffectDescriptor> effect_catalog() noexcept;
[[nodiscard]] std::span<const ParamSpec> effect_parameters(EffectKind kind) noexcept;
[[nodiscard]] bool parameter_id(EffectKind kind, std::string_view key, ParameterId& result) noexcept;
/// Resolves only globally unambiguous keys; prefer the kind-qualified overload.
[[nodiscard]] bool parameter_id(std::string_view key, ParameterId& result) noexcept;
[[nodiscard]] std::string_view parameter_key(ParameterId id) noexcept;

class EnvelopeFollower {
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
    [[nodiscard]] float value() const noexcept { return envelope_; }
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

class Filter {
public:
    void prepare(double sample_rate) noexcept;
    bool set_parameter(ParameterId id, float value) noexcept;
    void set_cutoff(float hz) noexcept;
    void set_resonance(float q) noexcept;
    void set_mode(FilterMode mode) noexcept;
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

private:
    void update_coefficients(float cutoff_hz) noexcept;
    [[nodiscard]] float process_one(float input, float& integrator1, float& integrator2,
                                    float& integrator3, float& integrator4,
                                    float a1, float a2, float a3, float k) noexcept;
    double sample_rate_{48000.0};
    float cutoff_hz_{12000.0F};
    float effective_cutoff_hz_{12000.0F};
    float resonance_{0.70710678F};
    float depth_octaves_{};
    float g_{}, a1_{1.0F}, a2_{}, a3_{}, k_{1.41421356F};
    float coefficient_resonance_{};
    double coefficient_sample_rate_{};
    float integrator1_l_{}, integrator2_l_{}, integrator1_r_{}, integrator2_r_{};
    float integrator3_l_{}, integrator4_l_{}, integrator3_r_{}, integrator4_r_{};
    FilterMode mode_{FilterMode::low_pass};
    EnvelopeFollower follower_{};
};

class Gain {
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

class Saturation {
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

class Reverb {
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

class Equalizer {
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

class Compressor {
public:
    void prepare(double sample_rate) noexcept;
    bool set_parameter(ParameterId id, float value) noexcept;
    void reset() noexcept;
    void copy_state_from(const Compressor& other) noexcept;
    [[nodiscard]] Stereo process(Stereo input, const Stereo* sidechain = nullptr) noexcept;
    [[nodiscard]] float gain_reduction_db() const noexcept { return gain_reduction_db_; }
private:
    void update_curve() noexcept;
    static constexpr std::size_t table_size = 257;
    double sample_rate_{48000.0};
    float threshold_db_{-18.0F}, ratio_{4.0F}, makeup_db_{}, makeup_{1.0F};
    float attack_ms_{10.0F}, release_ms_{100.0F};
    float attack_coefficient_{}, release_coefficient_{}, envelope_{};
    float gain_reduction_db_{};
    std::array<float, table_size> gain_table_{};
    std::array<float, table_size> reduction_table_{};
};

class Delay {
public:
    void prepare(double sample_rate);
    bool set_parameter(ParameterId id, float value) noexcept;
    void reset() noexcept;
    void copy_state_from(const Delay& other) noexcept;
    [[nodiscard]] Stereo process(Stereo input, const Stereo* sidechain = nullptr) noexcept;
private:
    double sample_rate_{48000.0};
    std::vector<float> left_, right_;
    std::size_t index_{}, delay_samples_{24000};
    float time_ms_{500.0F}, feedback_{0.35F}, wet_{0.25F};
    bool ping_pong_{};
};

class Limiter {
public:
    void prepare(double sample_rate) noexcept;
    bool set_parameter(ParameterId id, float value) noexcept;
    void reset() noexcept;
    void copy_state_from(const Limiter& other) noexcept;
    [[nodiscard]] Stereo process(Stereo input, const Stereo* sidechain = nullptr) noexcept;
private:
    float ceiling_{0.89125094F};
};

class StereoWidth {
public:
    void prepare(double sample_rate) noexcept;
    bool set_parameter(ParameterId id, float value) noexcept;
    void reset() noexcept;
    void copy_state_from(const StereoWidth& other) noexcept;
    [[nodiscard]] Stereo process(Stereo input, const Stereo* sidechain = nullptr) noexcept;
private:
    float width_{1.0F};
};

} // namespace divisi
