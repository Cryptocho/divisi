#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>

#include <divisi/effects.hpp>

namespace divisi {

inline constexpr std::size_t mastering_band_count = 3;

/// One optional reference-matching bell correction. The reference analyzer's
/// compatible proposal bounds are center_hz 20–20,000 Hz, gain_db ±6 dB, and
/// q 0.25–4. Dynamic correction adds dynamic_range_db (±6 dB) when its filtered
/// envelope rises above threshold_dbfs (−60–0 dBFS); frequency/Q are physical
/// units and `enabled` remains opt-in.
struct MasteringBandSettings {
    bool enabled{};
    float center_hz{1000.0F};       ///< Hz; 20–20,000.
    float gain_db{};                ///< dB; −6…+6 reference correction.
    float q{0.70710678F};           ///< Ratio; 0.25–4.
    float threshold_dbfs{-18.0F};   ///< dBFS; −60…0.
    float dynamic_range_db{};       ///< dB; −6…+6, smoothly reached over 12 dB above threshold.
};

/// Neutral-by-default stereo-bus settings. Values use dBFS, dB, ms, Hz, and
/// dimensionless ratios. Valid ranges: threshold −24…0 dBFS, ratio 1…4,
/// attack 0.1…100 ms, release 5…1000 ms, maximum reduction 0…12 dB,
/// width 0…2, low-mono corner 20…500 Hz, low-mono amount 0…1.
/// `maximum_reduction_db == 0`, `ratio == 1`, `width == 1`, and
/// `low_mono_amount == 0` are transparent. Low-end mono protection is opt-in:
/// amount 0 leaves Side unchanged; amount 1 removes DC Side with a one-pole
/// transition set by `low_mono_hz`.
struct MasteringSettings {
    float threshold_dbfs{-6.0F};
    float ratio{1.0F};
    float attack_ms{5.0F};
    float release_ms{100.0F};
    float maximum_reduction_db{};
    float width{1.0F};
    float low_mono_hz{120.0F};
    float low_mono_amount{};
    std::array<MasteringBandSettings, mastering_band_count> bands{{
        {.center_hz = 100.0F}, {.center_hz = 1000.0F}, {.center_hz = 8000.0F},
    }};
};


/// Zero-lookahead upper-bus crest control plus optional M/S width and
/// three-band proposal-derived reference correction. Graph contract: one
/// serial interleaved stereo edge after upstream bus summing (and any upstream
/// bus EQ/dynamics) and before the separate final limiter, if present. No
/// sidechain, split-channel or parallel dry path; it adds zero frames and
/// declares no PDC. Configure/prepare off the audio thread before publishing;
/// processing is allocation/lock-free. This is not a peak limiter.
class MasteringProcessor : public EffectFaultStatus {
public:
    MasteringProcessor() noexcept;

    /// Accepts 8–384 kHz. Invalid rates leave the prepared instance unchanged.
    /// A successful prepare resets signal history; buffer size is not prepared
    /// or stored, so callers may process arbitrary block lengths.
    [[nodiscard]] bool prepare(double sample_rate) noexcept;
    /// Validates settings and resets runtime history when they change.
    [[nodiscard]] bool set_settings(const MasteringSettings& settings) noexcept;
    /// Validates and updates settings/coefficients without clearing detector,
    /// low-mono, or band-filter history. Bounded and allocation-free for live
    /// parameter batches; call before processing the corresponding frame.
    [[nodiscard]] bool set_settings_preserving_state(const MasteringSettings& settings) noexcept;
    [[nodiscard]] MasteringSettings settings() const noexcept { return settings_; }
    [[nodiscard]] double sample_rate() const noexcept { return sample_rate_; }

    /// Finite samples bypass bit-identically; NaN/Inf components are faulted and
    /// replaced with zero. Bypass does not advance history and clears telemetry.
    void set_bypass(bool bypass) noexcept;
    [[nodiscard]] bool bypass() const noexcept { return bypass_; }

    /// Processes one interleaved logical stereo frame.
    [[nodiscard]] Stereo process(Stereo input) noexcept;
    /// In-place or out-of-place block processing; null pointers are a no-op.
    void process(const Stereo* input, Stereo* output, std::uint32_t frames) noexcept;

    /// The last frame's greatest M/S crest attenuation, in positive dB. This
    /// excludes EQ shape (which may boost or cut selectively).
    [[nodiscard]] float gain_reduction_db() const noexcept { return gain_reduction_db_; }
    /// The last frame's actual effective correction for a band, in dB.
    [[nodiscard]] float band_gain_db(std::size_t band) const noexcept;
    /// This processor has no lookahead, oversampling, or buffering delay.
    [[nodiscard]] constexpr std::uint32_t latency_frames() const noexcept { return 0; }
    [[nodiscard]] constexpr double processing_latency_seconds() const noexcept { return 0.0; }

    void reset() noexcept;
    /// Copies runtime history only when sample rate, settings, and bypass agree.
    /// Incompatible checkpoints leave the destination unchanged.
    void copy_state_from(const MasteringProcessor& other) noexcept;

private:
    struct BandState {
        float b0{}, b2{}, a1{}, a2{};
        float x1_l{}, x2_l{}, y1_l{}, y2_l{};
        float x1_r{}, x2_r{}, y1_r{}, y2_r{};
        float envelope{};
        float effective_gain_db{};
        float coefficient_center_hz{std::numeric_limits<float>::quiet_NaN()};
        float coefficient_q{std::numeric_limits<float>::quiet_NaN()};
        float cached_gain_db{std::numeric_limits<float>::quiet_NaN()};
        float omega_sine{};
        float omega_cosine{1.0F};
        float base_gain{1.0F};
    };

    void update_coefficients() noexcept;
    void clear_processing_state() noexcept;
    void clear_band_processing_state(BandState& band) noexcept;
    [[nodiscard]] bool settings_valid(const MasteringSettings& settings) const noexcept;
    [[nodiscard]] bool active() const noexcept;
    [[nodiscard]] static bool settings_equal(const MasteringSettings& a,
                                             const MasteringSettings& b) noexcept;

    double sample_rate_{48000.0};
    MasteringSettings settings_{};
    std::array<BandState, mastering_band_count> bands_{};
    float attack_coefficient_{};
    float release_coefficient_{};
    float mid_envelope_{};
    float side_envelope_{};
    float side_lowpass_{};
    float side_lowpass_coefficient_{};
    float gain_reduction_db_{};
    double coefficient_sample_rate_{};
    float coefficient_attack_ms_{std::numeric_limits<float>::quiet_NaN()};
    float coefficient_release_ms_{std::numeric_limits<float>::quiet_NaN()};
    float coefficient_low_mono_hz_{std::numeric_limits<float>::quiet_NaN()};
    bool bypass_{};
};

} // namespace divisi
