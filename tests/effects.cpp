#include <divisi/effects.hpp>

#include <doctest/doctest.h>

#include <array>
#include <cmath>
#include <limits>
#include <numbers>
#include <vector>

namespace {

[[nodiscard]] bool finite(divisi::Stereo x) { return std::isfinite(x.l) && std::isfinite(x.r); }

[[nodiscard]] double sinusoid_bin(const std::vector<float>& samples, double frequency, double sample_rate) {
    double re{}, im{};
    const double phase_step = 2.0 * std::numbers::pi * frequency / sample_rate;
    for (std::size_t i = 0; i < samples.size(); ++i) {
        const double phase = phase_step * static_cast<double>(i);
        re += samples[i] * std::cos(phase);
        im -= samples[i] * std::sin(phase);
    }
    return 2.0 * std::hypot(re, im) / static_cast<double>(samples.size());
}

} // namespace

TEST_CASE("Effects catalogs provide stable device-local physical parameters") {
    using namespace divisi;
    CHECK(effect_catalog().size() == 10);
    CHECK(effect_parameters(EffectKind::filter).size() >= 6);
    CHECK(effect_parameters(EffectKind::filter)[0].mapping == ParamMapping::logarithmic);
    CHECK(effect_parameters(EffectKind::filter)[2].valueType == ParamValueType::discrete);
    CHECK(effect_parameters(EffectKind::saturation)[2].valueType == ParamValueType::toggle);
    ParameterId id{};
    CHECK(parameter_id(EffectKind::filter, "cutoff", id));
    CHECK(id == ParameterId::filter_cutoff);
    CHECK(parameter_key(id) == "cutoff");
    CHECK(parameter_id(EffectKind::envelope, "attack_ms", id));
    CHECK(id == ParameterId::envelope_attack_ms);
    CHECK_FALSE(parameter_id("attack_ms", id)); // ambiguous without device kind
    CHECK_FALSE(parameter_id(EffectKind::filter, "missing", id));
}

TEST_CASE("Envelope follower matches one-pole analytic attack and release") {
    using namespace divisi;
    constexpr double rate = 48000.0;
    EnvelopeFollower env;
    env.prepare(rate);
    CHECK(env.set_parameter(ParameterId::envelope_attack_ms, 2.0F));
    CHECK(env.set_parameter(ParameterId::envelope_release_ms, 150.0F));
    const float attack_expected = 1.0F - std::exp(-1.0F / (0.002F * static_cast<float>(rate)));
    CHECK(env.process_detector(1.0F) == doctest::Approx(attack_expected).epsilon(1e-6));
    const float after_release = env.process_detector(0.0F);
    const float release_expected = attack_expected * std::exp(-1.0F / (0.150F * static_cast<float>(rate)));
    CHECK(after_release == doctest::Approx(release_expected).epsilon(1e-6));
    CHECK(env.value() == after_release);
    env.reset();
    CHECK(env.value() == 0.0F);
}
TEST_CASE("Envelope follower preserves its audio input and routes sidechain only to the detector") {
    using namespace divisi;
    EnvelopeFollower follower;
    follower.prepare(48000.0);
    const Stereo source{0.25F, -0.5F};
    const Stereo kick{0.8F, 0.3F};
    const Stereo output = follower.process_audio(source, &kick);
    CHECK(output.l == source.l);
    CHECK(output.r == source.r);
    CHECK(follower.value() > 0.0F);
    const float before_silence = follower.value();
    const Stereo silent_output = follower.process_audio({}, &kick);
    CHECK(silent_output.l == 0.0F);
    CHECK(silent_output.r == 0.0F);
    CHECK(follower.value() > before_silence);
    const Stereo no_sidechain = follower.process_audio({-0.3F, 0.7F});
    CHECK(no_sidechain.l == doctest::Approx(-0.3F));
    CHECK(no_sidechain.r == doctest::Approx(0.7F));
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const Stereo sanitized = follower.process_audio({nan, std::numeric_limits<float>::infinity()}, &kick);
    CHECK(sanitized.l == 0.0F);
    CHECK(sanitized.r == 0.0F);
}


TEST_CASE("A05 filter modulation uses 12 kHz times two to negative three octaves") {
    using namespace divisi;
    Filter filter;
    filter.prepare(48000.0);
    filter.set_cutoff(12000.0F);
    filter.set_modulation_depth(-3.0F);
    const Stereo out = filter.process_modulated({0.0F, 0.0F}, 0.8F);
    const float expected = 12000.0F * std::exp2(-3.0F * 0.8F);
    CHECK(filter.effective_cutoff() == doctest::Approx(expected).epsilon(0.0004));
    CHECK(std::abs(filter.effective_cutoff() - expected) < 1.0F);
    CHECK(finite(out));
}
TEST_CASE("Filter refreshes coefficients for resonance and sample-rate changes") {
    using namespace divisi;
    Filter default_q;
    Filter high_q;
    default_q.prepare(48000.0);
    high_q.prepare(48000.0);
    CHECK(high_q.set_parameter(ParameterId::filter_resonance, 20.0F));
    const Stereo input{1.0F, 1.0F};
    const Stereo default_impulse = default_q.process(input);
    const Stereo high_impulse = high_q.process(input);
    CHECK(std::abs(default_impulse.l - high_impulse.l) > 0.1F);

    Filter reused_rate;
    Filter fresh_rate;
    reused_rate.prepare(48000.0);
    reused_rate.prepare(96000.0);
    fresh_rate.prepare(96000.0);
    const Stereo reused_impulse = reused_rate.process(input);
    const Stereo fresh_impulse = fresh_rate.process(input);
    CHECK(reused_impulse.l == doctest::Approx(fresh_impulse.l).epsilon(1e-6));
    CHECK(reused_impulse.r == doctest::Approx(fresh_impulse.r).epsilon(1e-6));
}

TEST_CASE("Filter provides a stable cascaded 24 dB/octave low-pass") {
    using namespace divisi;
    Filter low12, low24;
    low12.prepare(48000.0);
    low24.prepare(48000.0);
    low12.set_cutoff(1000.0F);
    low24.set_cutoff(1000.0F);
    low24.set_mode(FilterMode::low_pass_24);
    Stereo out{};
    for (int i = 0; i < 48000; ++i) out = low24.process({1.0F, 1.0F});
    CHECK(out.l == doctest::Approx(1.0F).epsilon(0.01));
    CHECK(out.r == doctest::Approx(1.0F).epsilon(0.01));
    low12.reset();
    low24.reset();
    double energy12{}, energy24{};
    for (int i = 0; i < 48000; ++i) {
        const float x = std::sin(static_cast<float>(2.0 * std::numbers::pi * 10000.0 * i / 48000.0));
        energy12 += std::pow(low12.process({x, x}).l, 2);
        energy24 += std::pow(low24.process({x, x}).l, 2);
    }
    CHECK(energy24 < energy12 * 0.25);
}


TEST_CASE("Filter modes, DC response, extreme resonance and long stability") {
    using namespace divisi;
    Filter low;
    low.prepare(48000.0);
    low.set_cutoff(1000.0F);
    Stereo out{};
    for (int i = 0; i < 48000; ++i) out = low.process({1.0F, 1.0F});
    CHECK(out.l == doctest::Approx(1.0F).epsilon(0.01));
    CHECK(out.r == doctest::Approx(1.0F).epsilon(0.01));

    Filter high;
    high.prepare(48000.0);
    high.set_mode(FilterMode::high_pass);
    for (int i = 0; i < 48000; ++i) out = high.process({1.0F, 1.0F});
    CHECK(std::abs(out.l) < 0.01F);
    CHECK(std::abs(out.r) < 0.01F);

    Filter extreme;
    extreme.prepare(48000.0);
    extreme.set_resonance(20.0F);
    extreme.set_cutoff(23500.0F);
    for (int i = 0; i < 240000; ++i) {
        const float input = (i % 7 == 0) ? 1.0F : 0.0F;
        out = extreme.process({input, -input});
        REQUIRE(finite(out));
        CHECK(std::abs(out.l) < 8.0F);
        CHECK(std::abs(out.r) < 8.0F);
    }
}
TEST_CASE("Filter remains finite through fast envelope-driven cutoff sweeps") {
    using namespace divisi;
    Filter filter;
    filter.prepare(48000.0);
    filter.set_cutoff(12000.0F);
    filter.set_modulation_depth(-3.0F);
    for (int i = 0; i < 96000; ++i) {
        const float env = static_cast<float>(i % 480) / 479.0F;
        const float signal = 0.5F * std::sin(static_cast<float>(2.0 * std::numbers::pi * 19000.0 * i / 48000.0));
        const Stereo out = filter.process_modulated({signal, -signal}, env);
        REQUIRE(finite(out));
        CHECK(filter.effective_cutoff() >= 10.0F);
        CHECK(filter.effective_cutoff() <= 12000.0F);
    }
}


TEST_CASE("Gain depth supplies analytic sidechain volume comparison") {
    using namespace divisi;
    Gain gain;
    gain.prepare(48000.0);
    gain.set_gain_db(0.0F);
    gain.set_depth_db(-6.0F);
    const Stereo source{1.0F, 0.5F};
    const Stereo full_envelope = gain.process_modulated(source, 1.0F);
    CHECK(full_envelope.l == doctest::Approx(std::pow(10.0F, -6.0F / 20.0F)).epsilon(0.001));
    CHECK(full_envelope.r == doctest::Approx(0.5F * full_envelope.l).epsilon(0.001));
    CHECK(gain.gain_reduction_db() == doctest::Approx(6.0F).epsilon(0.001));
    const Stereo dry = gain.process_modulated(source, 0.0F);
    CHECK(dry.l == doctest::Approx(1.0F).epsilon(0.001));
}

TEST_CASE("Saturation is analytic, bounded and oversampling reduces a folded harmonic") {
    using namespace divisi;
    Saturation sat;
    sat.prepare(48000.0);
    sat.set_drive_db(0.0F);
    sat.set_mix(1.0F);
    const Stereo one_sample = sat.process({0.5F, -0.5F});
    const float analytic = std::tanh(0.5F) / std::tanh(1.0F);
    CHECK(one_sample.l == doctest::Approx(analytic).epsilon(1e-6));
    CHECK(one_sample.r == doctest::Approx(-analytic).epsilon(1e-6));

    constexpr int sample_count = 12000;
    constexpr double rate = 48000.0;
    constexpr double signal_hz = 10000.0;
    std::vector<float> plain;
    std::vector<float> oversampled;
    plain.reserve(sample_count - 1000);
    oversampled.reserve(sample_count - 1000);
    Saturation base, os;
    base.prepare(rate); os.prepare(rate);
    base.set_drive_db(30.0F); os.set_drive_db(30.0F);
    base.set_parameter(ParameterId::saturation_oversample, 0.0F);
    os.set_parameter(ParameterId::saturation_oversample, 1.0F);
    for (int i = 0; i < sample_count; ++i) {
        const float x = 0.8F * std::sin(static_cast<float>(2.0 * std::numbers::pi * signal_hz * i / rate));
        const float y0 = base.process({x, x}).l;
        const float y1 = os.process({x, x}).l;
        if (i >= 1000) { plain.push_back(y0); oversampled.push_back(y1); }
        CHECK(std::isfinite(y0));
        CHECK(std::isfinite(y1));
        CHECK(std::abs(y1) < 2.0F);
    }
    const double alias_plain = sinusoid_bin(plain, rate - 3.0 * signal_hz, rate);
    const double alias_os = sinusoid_bin(oversampled, rate - 3.0 * signal_hz, rate);
    CHECK(alias_plain > 1.0e-4);
    CHECK(alias_os < alias_plain);
}

TEST_CASE("Reverb preserves and decays its tail with reusable clone state") {
    using namespace divisi;
    Reverb reverb;
    reverb.prepare(48000.0);
    reverb.set_wet(1.0F);
    reverb.set_room_size(0.7F);
    float peak{};
    for (int i = 0; i < 48000; ++i) {
        const Stereo input = i == 0 ? Stereo{1.0F, 0.0F} : Stereo{};
        const Stereo out = reverb.process(input);
        REQUIRE(finite(out));
        peak = std::max(peak, std::max(std::abs(out.l), std::abs(out.r)));
    }
    CHECK(peak > 1.0e-4F);
    CHECK(reverb.tail_active());
    const float after_one_second = reverb.tail_level();

    Reverb clone;
    clone.prepare(48000.0);
    clone.copy_state_from(reverb);
    CHECK(clone.tail_level() == doctest::Approx(after_one_second));
    const Stereo left = reverb.process({});
    const Stereo right = clone.process({});
    CHECK(left.l == doctest::Approx(right.l).epsilon(1e-7));
    CHECK(left.r == doctest::Approx(right.r).epsilon(1e-7));
    for (int i = 0; i < 240000; ++i) (void)reverb.process({});
    CHECK(reverb.tail_level() < after_one_second);
    reverb.reset();
    CHECK(reverb.tail_level() == 0.0F);
}

TEST_CASE("All M1 nodes isolate nonfinite samples and keep state finite") {
    using namespace divisi;
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const float inf = std::numeric_limits<float>::infinity();
    const Stereo bad{nan, inf};
    const Stereo side{inf, nan};
    EnvelopeFollower env; env.prepare(48000.0);
    CHECK(std::isfinite(env.process(bad, &side)));
    Filter filter; filter.prepare(48000.0); CHECK(finite(filter.process(bad, &side)));
    Gain gain; gain.prepare(48000.0); CHECK(finite(gain.process(bad, &side)));
    Saturation saturation; saturation.prepare(48000.0); CHECK(finite(saturation.process(bad, &side)));
    Reverb reverb; reverb.prepare(48000.0); CHECK(finite(reverb.process(bad, &side)));
    Equalizer eq; eq.prepare(48000.0); CHECK(finite(eq.process(bad, &side)));
    Compressor comp; comp.prepare(48000.0); CHECK(finite(comp.process(bad, &side)));
    Delay delay; delay.prepare(48000.0); CHECK(finite(delay.process(bad, &side)));
    Limiter limiter; limiter.prepare(48000.0); CHECK(finite(limiter.process(bad, &side)));
    StereoWidth width; width.prepare(48000.0); CHECK(finite(width.process(bad, &side)));
}

TEST_CASE("Delay, EQ, compressor and limiter have deterministic fixed-input behavior") {
    using namespace divisi;
    Delay delay; delay.prepare(10000.0);
    delay.set_parameter(ParameterId::delay_time_ms, 1.0F);
    delay.set_parameter(ParameterId::delay_wet, 1.0F);
    CHECK(delay.process({1.0F, -1.0F}).l == 0.0F);
    for (int i = 0; i < 9; ++i) CHECK(delay.process({}).l == 0.0F);
    const Stereo echo = delay.process({});
    CHECK(echo.l == doctest::Approx(1.0F).epsilon(1e-6));
    CHECK(echo.r == doctest::Approx(-1.0F).epsilon(1e-6));

    Equalizer eq; eq.prepare(48000.0);
    CHECK(eq.set_parameter(ParameterId::equalizer_gain_db, 0.0F));
    Stereo out = eq.process({0.25F, -0.25F});
    CHECK(out.l == doctest::Approx(0.25F).epsilon(1e-5));
    CHECK(out.r == doctest::Approx(-0.25F).epsilon(1e-5));

    Compressor compressor; compressor.prepare(48000.0);
    compressor.set_parameter(ParameterId::compressor_threshold_db, -12.0F);
    compressor.set_parameter(ParameterId::compressor_ratio, 4.0F);
    compressor.set_parameter(ParameterId::compressor_attack_ms, 0.1F);
    Stereo compressed{1.0F, 1.0F};
    for (int i = 0; i < 200; ++i) compressed = compressor.process({1.0F, 1.0F});
    CHECK(compressor.gain_reduction_db() > 5.0F);
    CHECK(compressed.l < 0.5F);

    Limiter limiter; limiter.prepare(48000.0);
    CHECK(limiter.set_parameter(ParameterId::limiter_ceiling_db, -6.0F));
    out = limiter.process({2.0F, -2.0F});
    CHECK(out.l == doctest::Approx(std::pow(10.0F, -6.0F / 20.0F)).epsilon(1e-5));
    CHECK(out.r == doctest::Approx(-out.l).epsilon(1e-5));
}
