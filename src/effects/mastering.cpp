#include <divisi/mastering.hpp>

#include <algorithm>
#include <cmath>
#include <numbers>

namespace divisi {
namespace {

constexpr float max_internal_sample = 1.0e6F;
constexpr float min_sample_rate = 8000.0F;
constexpr float max_sample_rate = 384000.0F;
constexpr float denormal_threshold = 1.0e-20F;

[[nodiscard]] bool finite(float value) noexcept { return std::isfinite(value); }
[[nodiscard]] float db_to_gain(float db) noexcept { return std::pow(10.0F, db * 0.05F); }
[[nodiscard]] float flush_denormal(float value) noexcept {
    return std::abs(value) < denormal_threshold ? 0.0F : value;
}
[[nodiscard]] float coefficient_for_ms(float milliseconds, double sample_rate) noexcept {
    const double samples = std::max(1.0, static_cast<double>(milliseconds) * 0.001 * sample_rate);
    return static_cast<float>(std::exp(-1.0 / samples));
}
[[nodiscard]] float bounded_input(float sample) noexcept {
    return std::clamp(sample, -max_internal_sample, max_internal_sample);
}
[[nodiscard]] bool band_processing_active(const MasteringBandSettings& band) noexcept {
    return band.enabled && (band.gain_db != 0.0F || band.dynamic_range_db != 0.0F);
}
[[nodiscard]] bool crest_processing_active(const MasteringSettings& settings) noexcept {
    return settings.maximum_reduction_db > 0.0F && settings.ratio > 1.0F;
}
[[nodiscard]] float envelope_step(float envelope, float detector, float attack,
                                  float release) noexcept {
    const float coefficient = detector > envelope ? attack : release;
    return detector + coefficient * (envelope - detector);
}
[[nodiscard]] float level_db(float amplitude) noexcept {
    return amplitude > 0.0F ? 20.0F * std::log10(amplitude) : -160.0F;
}

} // namespace

MasteringProcessor::MasteringProcessor() noexcept {
    update_coefficients();
    clear_processing_state();
}

bool MasteringProcessor::prepare(double sample_rate) noexcept {
    if (!std::isfinite(sample_rate) || sample_rate < min_sample_rate || sample_rate > max_sample_rate)
        return false;
    sample_rate_ = sample_rate;
    update_coefficients();
    reset();
    return true;
}

bool MasteringProcessor::settings_valid(const MasteringSettings& candidate) const noexcept {
    if (!finite(candidate.threshold_dbfs) || candidate.threshold_dbfs < -24.0F ||
        candidate.threshold_dbfs > 0.0F || !finite(candidate.ratio) ||
        candidate.ratio < 1.0F || candidate.ratio > 4.0F ||
        !finite(candidate.attack_ms) || candidate.attack_ms < 0.1F || candidate.attack_ms > 100.0F ||
        !finite(candidate.release_ms) || candidate.release_ms < 5.0F || candidate.release_ms > 1000.0F ||
        !finite(candidate.maximum_reduction_db) || candidate.maximum_reduction_db < 0.0F ||
        candidate.maximum_reduction_db > 12.0F || !finite(candidate.width) ||
        candidate.width < 0.0F || candidate.width > 2.0F || !finite(candidate.low_mono_hz) ||
        candidate.low_mono_hz < 20.0F || candidate.low_mono_hz > 500.0F ||
        !finite(candidate.low_mono_amount) || candidate.low_mono_amount < 0.0F ||
        candidate.low_mono_amount > 1.0F) return false;

    for (const auto& band : candidate.bands) {
        if (!finite(band.center_hz) || band.center_hz < 20.0F || band.center_hz > 20000.0F ||
            !finite(band.gain_db) || band.gain_db < -6.0F || band.gain_db > 6.0F ||
            !finite(band.q) || band.q < 0.25F || band.q > 4.0F ||
            !finite(band.threshold_dbfs) || band.threshold_dbfs < -60.0F ||
            band.threshold_dbfs > 0.0F || !finite(band.dynamic_range_db) ||
            band.dynamic_range_db < -6.0F || band.dynamic_range_db > 6.0F) return false;
    }
    return true;
}

bool MasteringProcessor::set_settings(const MasteringSettings& settings) noexcept {
    if (!settings_valid(settings)) return false;
    if (settings_equal(settings_, settings)) return true;
    settings_ = settings;
    update_coefficients();
    clear_processing_state();
    return true;
}

bool MasteringProcessor::set_settings_preserving_state(
    const MasteringSettings& settings) noexcept {
    if (!settings_valid(settings)) return false;
    if (settings_equal(settings_, settings)) return true;
    const bool was_active = active();
    if (crest_processing_active(settings_) && !crest_processing_active(settings)) {
        mid_envelope_ = 0.0F;
        side_envelope_ = 0.0F;
        gain_reduction_db_ = 0.0F;
    }
    if (settings_.low_mono_amount > 0.0F && settings.low_mono_amount == 0.0F)
        side_lowpass_ = 0.0F;
    for (std::size_t i = 0; i < mastering_band_count; ++i) {
        if (band_processing_active(settings_.bands[i]) &&
            !band_processing_active(settings.bands[i]))
            clear_band_processing_state(bands_[i]);
    }
    settings_ = settings;
    update_coefficients();
    if (was_active && !active()) clear_processing_state();
    return true;
}

bool MasteringProcessor::settings_equal(const MasteringSettings& a,
                                        const MasteringSettings& b) noexcept {
    if (a.threshold_dbfs != b.threshold_dbfs || a.ratio != b.ratio ||
        a.attack_ms != b.attack_ms || a.release_ms != b.release_ms ||
        a.maximum_reduction_db != b.maximum_reduction_db || a.width != b.width ||
        a.low_mono_hz != b.low_mono_hz || a.low_mono_amount != b.low_mono_amount) return false;
    for (std::size_t i = 0; i < mastering_band_count; ++i) {
        const auto& left = a.bands[i];
        const auto& right = b.bands[i];
        if (left.enabled != right.enabled || left.center_hz != right.center_hz ||
            left.gain_db != right.gain_db || left.q != right.q ||
            left.threshold_dbfs != right.threshold_dbfs ||
            left.dynamic_range_db != right.dynamic_range_db) return false;
    }
    return true;
}

void MasteringProcessor::set_bypass(bool bypass) noexcept {
    if (bypass_ == bypass) return;
    bypass_ = bypass;
    if (bypass_) clear_processing_state();
}

void MasteringProcessor::update_coefficients() noexcept {
    const bool sample_rate_changed = coefficient_sample_rate_ != sample_rate_;
    if (sample_rate_changed || coefficient_attack_ms_ != settings_.attack_ms) {
        attack_coefficient_ = coefficient_for_ms(settings_.attack_ms, sample_rate_);
        coefficient_attack_ms_ = settings_.attack_ms;
    }
    if (sample_rate_changed || coefficient_release_ms_ != settings_.release_ms) {
        release_coefficient_ = coefficient_for_ms(settings_.release_ms, sample_rate_);
        coefficient_release_ms_ = settings_.release_ms;
    }
    if (sample_rate_changed || coefficient_low_mono_hz_ != settings_.low_mono_hz) {
        const float low_mono_hz = static_cast<float>(std::min(
            static_cast<double>(settings_.low_mono_hz), sample_rate_ * 0.45));
        const float exponent = static_cast<float>(
            -2.0 * std::numbers::pi * static_cast<double>(low_mono_hz) / sample_rate_);
        side_lowpass_coefficient_ = std::exp(exponent);
        coefficient_low_mono_hz_ = settings_.low_mono_hz;
    }

    for (std::size_t i = 0; i < mastering_band_count; ++i) {
        auto& state = bands_[i];
        const auto& band = settings_.bands[i];
        const bool frequency_changed = sample_rate_changed ||
            state.coefficient_center_hz != band.center_hz;
        const bool q_changed = sample_rate_changed || state.coefficient_q != band.q;
        if (frequency_changed) {
            const float frequency = static_cast<float>(std::min(
                static_cast<double>(band.center_hz), sample_rate_ * 0.45));
            const float omega = 2.0F * std::numbers::pi_v<float> * frequency /
                                static_cast<float>(sample_rate_);
            state.omega_sine = std::sin(omega);
            state.omega_cosine = std::cos(omega);
            state.coefficient_center_hz = band.center_hz;
        }
        if (frequency_changed || q_changed) {
            const float alpha = state.omega_sine / (2.0F * band.q);
            const float inverse_a0 = 1.0F / (1.0F + alpha);
            state.b0 = alpha * inverse_a0;
            state.b2 = -alpha * inverse_a0;
            state.a1 = -2.0F * state.omega_cosine * inverse_a0;
            state.a2 = (1.0F - alpha) * inverse_a0;
            state.coefficient_q = band.q;
        }
        if (state.cached_gain_db != band.gain_db) {
            state.base_gain = db_to_gain(band.gain_db);
            state.cached_gain_db = band.gain_db;
        }
    }
    coefficient_sample_rate_ = sample_rate_;
}

bool MasteringProcessor::active() const noexcept {
    if (crest_processing_active(settings_)) return true;
    if (settings_.width != 1.0F || settings_.low_mono_amount > 0.0F) return true;
    for (const auto& band : settings_.bands)
        if (band_processing_active(band)) return true;
    return false;
}

Stereo MasteringProcessor::process(Stereo input) noexcept {
    if (!finite(input.l) || !finite(input.r)) {
        flag_fault(EffectFaultCode::non_finite_input);
        if (!finite(input.l)) input.l = 0.0F;
        if (!finite(input.r)) input.r = 0.0F;
    }
    if (bypass_) {
        gain_reduction_db_ = 0.0F;
        for (auto& band : bands_) band.effective_gain_db = 0.0F;
        return input;
    }
    if (!active()) {
        clear_processing_state();
        return input;
    }

    const float left = flush_denormal(bounded_input(input.l));
    const float right = flush_denormal(bounded_input(input.r));
    float mid = 0.5F * (left + right);
    float side = 0.5F * (left - right);

    const bool crest_active = crest_processing_active(settings_);
    float mid_reduction{};
    float side_reduction{};
    if (crest_active) {
        mid_envelope_ = flush_denormal(
            envelope_step(mid_envelope_, std::abs(mid), attack_coefficient_, release_coefficient_));
        side_envelope_ = flush_denormal(
            envelope_step(side_envelope_, std::abs(side), attack_coefficient_, release_coefficient_));
        const float slope = 1.0F - 1.0F / settings_.ratio;
        mid_reduction = std::clamp(
            std::max(0.0F, level_db(mid_envelope_) - settings_.threshold_dbfs) * slope,
            0.0F, settings_.maximum_reduction_db);
        side_reduction = std::clamp(
            std::max(0.0F, level_db(side_envelope_) - settings_.threshold_dbfs) * slope,
            0.0F, settings_.maximum_reduction_db);
    } else {
        mid_envelope_ = 0.0F;
        side_envelope_ = 0.0F;
    }
    gain_reduction_db_ = std::max(mid_reduction, side_reduction);
    if (mid_reduction > 0.0F) mid *= db_to_gain(-mid_reduction);
    if (side_reduction > 0.0F) side *= db_to_gain(-side_reduction);

    side_lowpass_ = flush_denormal((1.0F - side_lowpass_coefficient_) * side +
                                   side_lowpass_coefficient_ * side_lowpass_);
    side = settings_.width * (side - settings_.low_mono_amount * side_lowpass_);
    float out_l = mid + side;
    float out_r = mid - side;

    for (std::size_t i = 0; i < mastering_band_count; ++i) {
        auto& state = bands_[i];
        const auto& band = settings_.bands[i];
        if (!band_processing_active(band)) {
            clear_band_processing_state(state);
            continue;
        }

        const float band_l = state.b0 * out_l + state.b2 * state.x2_l -
                             state.a1 * state.y1_l - state.a2 * state.y2_l;
        const float band_r = state.b0 * out_r + state.b2 * state.x2_r -
                             state.a1 * state.y1_r - state.a2 * state.y2_r;
        state.x2_l = flush_denormal(state.x1_l); state.x1_l = flush_denormal(out_l);
        state.y2_l = flush_denormal(state.y1_l); state.y1_l = flush_denormal(band_l);
        state.x2_r = flush_denormal(state.x1_r); state.x1_r = flush_denormal(out_r);
        state.y2_r = flush_denormal(state.y1_r); state.y1_r = flush_denormal(band_r);
        const float detector = std::max(std::abs(band_l), std::abs(band_r));
        state.envelope = flush_denormal(
            envelope_step(state.envelope, detector, attack_coefficient_, release_coefficient_));
        float effective_gain = state.base_gain;
        state.effective_gain_db = band.gain_db;
        if (band.dynamic_range_db != 0.0F) {
            const float above_threshold = level_db(state.envelope) - band.threshold_dbfs;
            const float dynamic_amount = std::clamp(above_threshold / 12.0F, 0.0F, 1.0F);
            state.effective_gain_db += band.dynamic_range_db * dynamic_amount;
            effective_gain = db_to_gain(state.effective_gain_db);
        }
        const float band_gain = effective_gain - 1.0F;
        out_l += band_gain * band_l;
        out_r += band_gain * band_r;
    }

    if (!finite(out_l) || !finite(out_r)) {
        clear_processing_state();
        flag_fault(EffectFaultCode::non_finite_output);
        return {};
    }
    return {flush_denormal(out_l), flush_denormal(out_r)};
}

void MasteringProcessor::process(const Stereo* input, Stereo* output, std::uint32_t frames) noexcept {
    if (!input || !output) return;
    for (std::uint32_t frame = 0; frame < frames; ++frame)
        output[frame] = process(input[frame]);
}

float MasteringProcessor::band_gain_db(std::size_t band) const noexcept {
    return band < mastering_band_count ? bands_[band].effective_gain_db : 0.0F;
}

void MasteringProcessor::clear_processing_state() noexcept {
    mid_envelope_ = 0.0F;
    side_envelope_ = 0.0F;
    side_lowpass_ = 0.0F;
    gain_reduction_db_ = 0.0F;
    for (auto& band : bands_) clear_band_processing_state(band);
}

void MasteringProcessor::clear_band_processing_state(BandState& band) noexcept {
    band.x1_l = band.x2_l = band.y1_l = band.y2_l = 0.0F;
    band.x1_r = band.x2_r = band.y1_r = band.y2_r = 0.0F;
    band.envelope = 0.0F;
    band.effective_gain_db = 0.0F;
}

void MasteringProcessor::reset() noexcept {
    clear_processing_state();
    clear_fault();
}

void MasteringProcessor::copy_state_from(const MasteringProcessor& other) noexcept {
    if (this == &other || sample_rate_ != other.sample_rate_ || bypass_ != other.bypass_ ||
        !settings_equal(settings_, other.settings_)) return;
    mid_envelope_ = other.mid_envelope_;
    side_envelope_ = other.side_envelope_;
    side_lowpass_ = other.side_lowpass_;
    gain_reduction_db_ = other.gain_reduction_db_;
    bands_ = other.bands_;
    EffectFaultStatus::operator=(other);
}

} // namespace divisi
