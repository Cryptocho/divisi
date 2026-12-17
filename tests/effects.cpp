#include <divisi/effects.hpp>

#include <doctest/doctest.h>

#include <algorithm>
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

[[nodiscard]] double folded_alias_energy(const std::vector<float>& samples, double frequency, double sample_rate) {
    double energy{};
    for (int harmonic = 3; harmonic <= 21; harmonic += 2) {
        double folded = std::fmod(static_cast<double>(harmonic) * frequency, sample_rate);
        if (folded > sample_rate * 0.5) folded = sample_rate - folded;
        const double amplitude = sinusoid_bin(samples, folded, sample_rate);
        energy += amplitude * amplitude;
    }
    return std::sqrt(energy);
}

} // namespace

TEST_CASE("Effects catalogs provide stable device-local physical parameters") {
    using namespace divisi;
    CHECK(effect_catalog().size() == 13);
    constexpr std::array<std::string_view, 12> previousKinds{
        "envelope", "filter", "gain", "saturation", "reverb", "equalizer",
        "compressor", "delay", "limiter", "stereo_width", "lfo", "macro",
    };
    for (const auto kind : previousKinds) {
        CHECK(std::any_of(effect_catalog().begin(), effect_catalog().end(),
            [kind](const EffectDescriptor& descriptor) { return descriptor.deviceKind == kind; }));
    }
    const auto mastering = std::find_if(effect_catalog().begin(), effect_catalog().end(),
        [](const EffectDescriptor& descriptor) { return descriptor.kind == EffectKind::mastering; });
    REQUIRE(mastering != effect_catalog().end());
    CHECK(mastering->deviceKind == "mastering");
    CHECK(mastering->name == "Mastering");
    const auto masteringParameters = effect_parameters(EffectKind::mastering);
    REQUIRE(masteringParameters.size() == 27);
    std::size_t masteringIndex = 0;
    for (const auto& spec : masteringParameters) {
        ParameterId masteringId{};
        REQUIRE(parameter_id(EffectKind::mastering, spec.key, masteringId));
        CHECK(static_cast<std::uint16_t>(masteringId) == 0x0D01U + masteringIndex);
        CHECK(parameter_key(masteringId) == std::string_view(spec.key));
        ++masteringIndex;
    }
    CHECK(masteringParameters[8].valueType == ParamValueType::toggle);
    CHECK(masteringParameters[26].valueType == ParamValueType::toggle);
    CHECK(std::all_of(masteringParameters.begin(), masteringParameters.end(),
        [](const ParamSpec& spec) {
            return spec.valueType == ParamValueType::continuous
                ? spec.smoothingMs > 0.0 : spec.smoothingMs == 0.0;
        }));
    CHECK(effect_parameters(EffectKind::filter).size() >= 6);
    CHECK(effect_parameters(EffectKind::lfo).size() == 39);
    CHECK(effect_parameters(EffectKind::macro).size() == 2);
    CHECK(effect_parameters(EffectKind::delay)[4].valueType == ParamValueType::toggle);
    ParameterId id{};
    CHECK(parameter_id(EffectKind::lfo, "curve_31", id));
    CHECK(id == ParameterId::lfo_curve_31);
    CHECK(parameter_key(id) == "curve_31");
    CHECK(effect_parameters(EffectKind::lfo)[38].requiresRebuild);
    CHECK(effect_parameters(EffectKind::filter)[6].key == "drive_db");
    CHECK(effect_parameters(EffectKind::filter)[6].defaultValue == 0.0);
    CHECK(modulation_source_catalog().size() == 3);
    CHECK(modulation_source_catalog()[1].kind == EffectKind::lfo);
    CHECK(modulation_source_catalog()[1].key == "out");
    CHECK(modulation_source_catalog()[1].id == ParameterId::lfo_out);
    CHECK(effect_parameters(EffectKind::filter)[0].mapping == ParamMapping::logarithmic);
    CHECK(effect_parameters(EffectKind::filter)[2].valueType == ParamValueType::discrete);
    CHECK(effect_parameters(EffectKind::saturation)[2].valueType == ParamValueType::toggle);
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
TEST_CASE("Envelope keeps legacy detector headroom and exposes a normalized port") {
    using namespace divisi;
    EnvelopeFollower follower;
    follower.prepare(48000.0);
    follower.set_attack_ms(0.1F);
    follower.set_release_ms(150.0F);
    for (int i = 0; i < 1000; ++i) (void)follower.process_detector(2.5F);
    CHECK(follower.value() == doctest::Approx(2.5F).epsilon(0.001));
    CHECK(follower.normalized_output() == 1.0F);
    for (int i = 0; i < 48000; ++i) (void)follower.process_detector(0.0F);
    CHECK(follower.value() < 0.01F);
    CHECK(follower.normalized_output() == doctest::Approx(follower.value()).epsilon(1e-7));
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
    CHECK(env.fault_code() == EffectFaultCode::non_finite_input);
    CHECK(filter.fault_code() == EffectFaultCode::non_finite_input);
    CHECK(gain.fault_code() == EffectFaultCode::non_finite_input);
    CHECK(saturation.fault_code() == EffectFaultCode::non_finite_input);
    CHECK(reverb.fault_code() == EffectFaultCode::non_finite_input);
    CHECK(eq.fault_code() == EffectFaultCode::non_finite_input);
    CHECK(comp.fault_code() == EffectFaultCode::non_finite_input);
    CHECK(delay.consume_fault_code() == EffectFaultCode::non_finite_input);
    CHECK_FALSE(delay.faulted());
    CHECK(limiter.fault_code() == EffectFaultCode::non_finite_input);
    CHECK(width.fault_code() == EffectFaultCode::non_finite_input);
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
    const float ceiling = std::pow(10.0F, -6.0F / 20.0F);
    CHECK(out.l == doctest::Approx(ceiling).epsilon(1e-5));
    CHECK(out.r == doctest::Approx(-out.l).epsilon(1e-6));
    CHECK(out.l > 0.0F);
}

TEST_CASE("Compressor has an exact low-level threshold, meters gain and honors sidechain makeup and release") {
    using namespace divisi;
    Compressor compressor;
    compressor.prepare(48000.0);
    CHECK(compressor.set_parameter(ParameterId::compressor_threshold_db, -48.0F));
    CHECK(compressor.set_parameter(ParameterId::compressor_ratio, 4.0F));
    CHECK(compressor.set_parameter(ParameterId::compressor_attack_ms, 0.1F));
    const float minus_60_dbfs = std::pow(10.0F, -60.0F / 20.0F);
    Stereo out{};
    for (int i = 0; i < 1000; ++i) out = compressor.process({minus_60_dbfs, minus_60_dbfs});
    CHECK(out.l == doctest::Approx(minus_60_dbfs).epsilon(1e-5));
    CHECK(std::abs(compressor.gain_reduction_db()) < 1e-6F);

    compressor.reset();
    const Stereo below_threshold{std::pow(10.0F, -48.1F / 20.0F), 0.0F};
    for (int i = 0; i < 500; ++i) out = compressor.process({0.25F, 0.25F}, &below_threshold);
    CHECK(std::abs(compressor.gain_reduction_db()) < 1e-6F);
    CHECK(out.l == 0.25F);
    CHECK(out.r == 0.25F);

    const Stereo just_above_threshold{std::pow(10.0F, -47.9F / 20.0F), 0.0F};
    for (int i = 0; i < 1000; ++i) out = compressor.process({0.25F, 0.25F}, &just_above_threshold);
    CHECK(compressor.gain_reduction_db() == doctest::Approx(0.075F).epsilon(0.02));

    CHECK(compressor.set_parameter(ParameterId::compressor_makeup_db, 6.0F));
    compressor.reset();
    for (int i = 0; i < 500; ++i) out = compressor.process({0.25F, 0.25F}, &below_threshold);
    CHECK(std::abs(compressor.gain_reduction_db()) < 1e-6F);
    const float makeupGain = std::pow(10.0F, 6.0F * 0.05F);
    CHECK(out.l == 0.25F * makeupGain);
    CHECK(out.r == 0.25F * makeupGain);
    const Stereo strong_sidechain{std::pow(10.0F, -36.0F / 20.0F), 0.0F};
    for (int i = 0; i < 1000; ++i) out = compressor.process({0.25F, 0.25F}, &strong_sidechain);
    CHECK(compressor.gain_reduction_db() == doctest::Approx(9.0F).epsilon(0.01));
    CHECK(20.0F * std::log10(out.l / 0.25F) ==
          doctest::Approx(6.0F - compressor.gain_reduction_db()).epsilon(0.01));

    const float held_reduction = compressor.gain_reduction_db();
    const Stereo no_sidechain{};
    for (int i = 0; i < 4800; ++i) out = compressor.process({0.25F, 0.25F}, &no_sidechain);
    CHECK(compressor.gain_reduction_db() > 0.0F);
    CHECK(compressor.gain_reduction_db() < held_reduction);
    CHECK(20.0F * std::log10(out.l / 0.25F) ==
          doctest::Approx(6.0F - compressor.gain_reduction_db()).epsilon(0.01));
}

TEST_CASE("Compressor keeps its cached threshold shortcut conservative at and near threshold") {
    using namespace divisi;
    Compressor compressor;
    compressor.prepare(48000.0);
    CHECK(compressor.set_parameter(ParameterId::compressor_threshold_db, -48.0F));
    CHECK(compressor.set_parameter(ParameterId::compressor_ratio, 4.0F));
    CHECK(compressor.set_parameter(ParameterId::compressor_attack_ms, 0.1F));

    const float exact_threshold = std::pow(10.0F, -48.0F / 20.0F);
    const Stereo exact_sidechain{exact_threshold, 0.0F};
    Stereo out{};
    for (int i = 0; i < 20'000; ++i)
        out = compressor.process({0.25F, 0.25F}, &exact_sidechain);
    const float exact_level_db = 20.0F * std::log10(exact_threshold);
    const float exact_reduction = exact_level_db > -48.0F
        ? (exact_level_db + 48.0F) * 0.75F : 0.0F;
    CHECK(std::abs(compressor.gain_reduction_db() - exact_reduction) < 0.0001F);

    const float below_threshold = std::pow(10.0F, -48.02F / 20.0F);
    const Stereo below_sidechain{below_threshold, 0.0F};
    compressor.reset();
    for (int i = 0; i < 20'000; ++i)
        out = compressor.process({0.25F, 0.25F}, &below_sidechain);
    CHECK(compressor.gain_reduction_db() == 0.0F);
    CHECK(out.l == 0.25F);

    // Updating the threshold must refresh the cache: this level is now just above it.
    CHECK(compressor.set_parameter(ParameterId::compressor_threshold_db, -48.025F));
    for (int i = 0; i < 20'000; ++i)
        out = compressor.process({0.25F, 0.25F}, &below_sidechain);
    const float adjusted_level_db = 20.0F * std::log10(below_threshold);
    const float expected_reduction = (adjusted_level_db + 48.025F) * 0.75F;
    CHECK(compressor.gain_reduction_db() > 0.0F);
    CHECK(std::abs(compressor.gain_reduction_db() - expected_reduction) < 0.0001F);
    CHECK(std::abs(out.l - 0.25F * std::pow(10.0F, -expected_reduction * 0.05F)) < 0.00001F);
}

TEST_CASE("Limiter is stereo-linked, peak-safe, latency-free and recovers its gain envelope") {
    using namespace divisi;
    constexpr double rate = 48000.0;
    const float ceiling = std::pow(10.0F, -6.0F / 20.0F);
    Limiter limiter;
    limiter.prepare(rate);
    CHECK(limiter.set_parameter(ParameterId::limiter_ceiling_db, -6.0F));
    const Stereo transparent = limiter.process({0.8F * ceiling, -ceiling});
    CHECK(transparent.l == doctest::Approx(0.8F * ceiling).epsilon(1e-6));
    CHECK(transparent.r == doctest::Approx(-ceiling).epsilon(1e-6));

    const Stereo first = limiter.process({2.0F, 0.5F});
    CHECK(first.l > 0.0F); // first impulse is processed without added latency
    CHECK(std::abs(first.l) <= ceiling);
    CHECK(std::abs(first.r) <= ceiling);
    CHECK(first.r / first.l == doctest::Approx(0.25F).epsilon(1e-6));

    Limiter checkpoint;
    checkpoint.prepare(rate);
    checkpoint.copy_state_from(limiter);
    const Stereo recovered_once = limiter.process({0.1F, -0.1F});
    const Stereo copied_once = checkpoint.process({0.1F, -0.1F});
    CHECK(recovered_once.l == doctest::Approx(copied_once.l).epsilon(1e-6));
    CHECK(std::abs(recovered_once.l) < 0.1F);

    for (int i = 0; i < 2400; ++i) {
        const Stereo silent = limiter.process({});
        CHECK(silent.l == 0.0F);
        CHECK(silent.r == 0.0F);
    }
    const Stereo mid_release = limiter.process({0.1F, -0.1F});
    CHECK(mid_release.l > 0.05F);
    CHECK(mid_release.l < 0.1F);
    CHECK(std::abs(mid_release.l) <= ceiling);

    for (int i = 0; i < 48000; ++i) (void)limiter.process({});
    const Stereo fully_released = limiter.process({0.1F, -0.1F});
    CHECK(fully_released.l == doctest::Approx(0.1F).epsilon(1e-4));
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const Stereo bad = limiter.process({nan, std::numeric_limits<float>::infinity()});
    CHECK(finite(bad));
    CHECK(limiter.fault_code() == EffectFaultCode::non_finite_input);
    limiter.reset();
    for (int i = 0; i < 1000; ++i) CHECK(finite(limiter.process({})));
    CHECK_FALSE(limiter.faulted());

    Limiter at_24_khz;
    Limiter at_48_khz;
    at_24_khz.prepare(24000.0);
    at_48_khz.prepare(48000.0);
    CHECK(at_24_khz.set_parameter(ParameterId::limiter_ceiling_db, -6.0F));
    CHECK(at_48_khz.set_parameter(ParameterId::limiter_ceiling_db, -6.0F));
    (void)at_24_khz.process({2.0F, 0.0F});
    (void)at_48_khz.process({2.0F, 0.0F});
    for (int i = 0; i < 1200; ++i) (void)at_24_khz.process({});
    for (int i = 0; i < 2400; ++i) (void)at_48_khz.process({});
    CHECK(at_24_khz.process({0.1F, 0.0F}).l ==
          doctest::Approx(at_48_khz.process({0.1F, 0.0F}).l).epsilon(1e-4));
}

TEST_CASE("Limiter release reaches exact unity after two seconds at 48 and 192 kHz") {
    using namespace divisi;
    const auto recovered_after_two_seconds = [](double sample_rate) {
        Limiter limiter;
        limiter.prepare(sample_rate);
        CHECK(limiter.set_parameter(ParameterId::limiter_ceiling_db, -6.0F));
        (void)limiter.process({2.0F, 0.0F});
        const int silence_samples = static_cast<int>(sample_rate * 2.0);
        for (int i = 0; i < silence_samples; ++i) (void)limiter.process({});
        return limiter.process({0.1F, 0.0F}).l;
    };
    CHECK(recovered_after_two_seconds(48000.0) == 0.1F);
    CHECK(recovered_after_two_seconds(192000.0) == 0.1F);
}

TEST_CASE("Limiter substantially reduces 10 kHz folded harmonics versus hard clipping") {
    using namespace divisi;
    constexpr double rate = 48000.0;
    constexpr double frequency = 10000.0;
    constexpr int sample_count = 4800;
    const float ceiling = std::pow(10.0F, -6.0F / 20.0F);
    Limiter limiter;
    limiter.prepare(rate);
    CHECK(limiter.set_parameter(ParameterId::limiter_ceiling_db, -6.0F));
    for (int i = 0; i < sample_count; ++i) {
        const float sample = std::sin(2.0 * std::numbers::pi * frequency * i / rate);
        (void)limiter.process({sample, sample});
    }

    std::vector<float> limited;
    std::vector<float> clipped;
    limited.reserve(sample_count);
    clipped.reserve(sample_count);
    for (int i = 0; i < sample_count; ++i) {
        const float sample = std::sin(2.0 * std::numbers::pi * frequency * (i + sample_count) / rate);
        const Stereo out = limiter.process({sample, sample});
        CHECK(std::abs(out.l) <= ceiling);
        limited.push_back(out.l);
        clipped.push_back(std::clamp(sample, -ceiling, ceiling));
    }
    const double limited_alias = folded_alias_energy(limited, frequency, rate);
    const double clipped_alias = folded_alias_energy(clipped, frequency, rate);
    const double limited_fundamental = sinusoid_bin(limited, frequency, rate);
    const double clipped_fundamental = sinusoid_bin(clipped, frequency, rate);
    const double alias_ratio = limited_alias / clipped_alias;
    const double fundamental_ratio = limited_fundamental / clipped_fundamental;
    CHECK(clipped_alias > 0.01);
    CHECK(limited_fundamental > 0.4);
    CHECK(fundamental_ratio > 0.75);
    CHECK(alias_ratio < 0.25);
}

TEST_CASE("Tempo delay keeps legacy milliseconds and produces exact beat-synced echoes") {
    using namespace divisi;
    Delay delay;
    delay.prepare(48000.0);
    CHECK(effect_parameters(EffectKind::delay)[0].defaultValue == 500.0);
    CHECK(effect_parameters(EffectKind::delay)[4].defaultValue == 0.0);
    CHECK(delay.effective_time_ms() == doctest::Approx(500.0).epsilon(0.001));
    CHECK(delay.set_parameter(ParameterId::delay_wet, 1.0F));
    CHECK(delay.set_parameter(ParameterId::delay_feedback, 0.0F));
    CHECK(delay.set_parameter(ParameterId::delay_sync, 1.0F));
    CHECK(delay.set_parameter(ParameterId::delay_division_beats, 0.5F));
    delay.set_tempo_bpm(120.0);
    CHECK(delay.effective_time_ms() == doctest::Approx(250.0).epsilon(0.001));

    Delay checkpoint;
    bool cloned = false;
    Stereo echoed{};
    for (int frame = 0; frame <= 12000; ++frame) {
        const Stereo input = frame == 0 ? Stereo{1.0F, 0.0F} : Stereo{};
        const Stereo output = delay.process(input, 120.0);
        if (frame == 6000) {
            checkpoint.prepare(48000.0);
            checkpoint.copy_state_from(delay);
            cloned = true;
        } else if (frame > 6000) {
            const Stereo restored = checkpoint.process(input, 120.0);
            CHECK(restored.l == doctest::Approx(output.l).epsilon(1e-7));
            CHECK(restored.r == doctest::Approx(output.r).epsilon(1e-7));
        }
        if (frame == 12000) echoed = output;
    }
    CHECK(cloned);
    CHECK(echoed.l == doctest::Approx(1.0F).epsilon(1e-6));
    CHECK(echoed.r == doctest::Approx(0.0F).epsilon(1e-6));
    delay.set_parameter(ParameterId::delay_division_beats, 1.0F);
    delay.set_tempo_bpm(60.0);
    CHECK(delay.effective_time_ms() == doctest::Approx(1000.0).epsilon(0.001));
}

TEST_CASE("Beat/free LFO curves and macros are normalized, transparent, and cloneable") {
    using namespace divisi;
    Lfo lfo;
    lfo.prepare(48000.0);
    const Stereo dry{0.3F, -0.2F};
    const Stereo passthrough = lfo.process_audio(dry, 120.0);
    CHECK(passthrough.l == dry.l);
    CHECK(passthrough.r == dry.r);
    CHECK(lfo.output() == 0.0F);
    CHECK(lfo.set_parameter(ParameterId::lfo_enabled, 1.0F));
    CHECK(lfo.set_parameter(ParameterId::lfo_sync, 1.0F));
    CHECK(lfo.set_parameter(ParameterId::lfo_shape, static_cast<float>(LfoShape::saw_up)));
    CHECK(lfo.set_parameter(ParameterId::lfo_division_beats, 1.0F));
    lfo.reset();
    float output{};
    for (int i = 0; i < 12000; ++i) output = lfo.process_sample(120.0);
    CHECK(output == doctest::Approx(0.5F).epsilon(0.001));
    CHECK(lfo.phase() == doctest::Approx(0.5).epsilon(1e-8));

    Lfo checkpoint;
    checkpoint.prepare(48000.0);
    checkpoint.copy_state_from(lfo);
    CHECK(lfo.process_sample(120.0) == doctest::Approx(checkpoint.process_sample(120.0)).epsilon(1e-7));

    std::array<float, 32> curve{};
    curve.fill(0.0F);
    curve[8] = 1.0F;
    CHECK(lfo.set_curve(curve));
    CHECK(lfo.set_parameter(ParameterId::lfo_shape, static_cast<float>(LfoShape::user_curve)));
    CHECK(lfo.set_parameter(ParameterId::lfo_phase_degrees, 90.0F));
    lfo.reset();
    CHECK(lfo.process_sample(120.0) == doctest::Approx(1.0F).epsilon(1e-6));
    ParameterId point{};
    CHECK(parameter_id(EffectKind::lfo, "curve_31", point));
    CHECK(lfo.set_parameter(point, 0.75F));

    Lfo free_lfo;
    free_lfo.prepare(48000.0);
    free_lfo.set_parameter(ParameterId::lfo_enabled, 1.0F);
    free_lfo.set_parameter(ParameterId::lfo_shape, static_cast<float>(LfoShape::saw_up));
    free_lfo.set_parameter(ParameterId::lfo_rate_hz, 2.0F);
    for (int i = 0; i < 12000; ++i) output = free_lfo.process_sample(90.0);
    CHECK(output == doctest::Approx(0.5F).epsilon(0.001));
    CHECK(output >= 0.0F);
    CHECK(output <= 1.0F);

    Macro macro;
    CHECK(macro.output() == 0.0F);
    const Stereo macro_dry = macro.process_audio(dry);
    CHECK(macro_dry.l == dry.l);
    CHECK(macro_dry.r == dry.r);
    macro.set_value(1.5F);
    CHECK(macro.output() == 1.0F);
}

TEST_CASE("Filter drive bypass preserves defaults and optional 2x oversampling reduces aliasing") {
    using namespace divisi;
    Filter reference, bypass;
    reference.prepare(48000.0);
    bypass.prepare(48000.0);
    bypass.set_drive_db(0.0F);
    bypass.set_oversample(true);
    for (int i = 0; i < 128; ++i) {
        const float input = (i == 0) ? 1.0F : 0.0F;
        const Stereo a = reference.process({input, -input});
        const Stereo b = bypass.process({input, -input});
        CHECK(a.l == doctest::Approx(b.l).epsilon(1e-7));
        CHECK(a.r == doctest::Approx(b.r).epsilon(1e-7));
    }

    constexpr int sample_count = 12000;
    constexpr double rate = 48000.0;
    constexpr double signal_hz = 10000.0;
    std::vector<float> plain, oversampled;
    plain.reserve(sample_count - 1000);
    oversampled.reserve(sample_count - 1000);
    Filter base, os;
    base.prepare(rate);
    os.prepare(rate);
    base.set_cutoff(23500.0F);
    os.set_cutoff(23500.0F);
    base.set_drive_db(30.0F);
    os.set_drive_db(30.0F);
    os.set_oversample(true);
    for (int i = 0; i < sample_count; ++i) {
        const float x = 0.8F * std::sin(static_cast<float>(2.0 * std::numbers::pi * signal_hz * i / rate));
        const float y0 = base.process({x, x}).l;
        const float y1 = os.process({x, x}).l;
        if (i >= 1000) {
            plain.push_back(y0);
            oversampled.push_back(y1);
        }
        CHECK(std::isfinite(y0));
        CHECK(std::isfinite(y1));
    }
    const double alias_plain = sinusoid_bin(plain, rate - 3.0 * signal_hz, rate);
    const double alias_os = sinusoid_bin(oversampled, rate - 3.0 * signal_hz, rate);
    CHECK(alias_plain > 1.0e-4);
    CHECK(alias_os < alias_plain);
}

TEST_CASE("Effects fault codes distinguish invalid tempo and overflow, then drain once") {
    using namespace divisi;
    const float huge = std::numeric_limits<float>::max();
    Gain gain;
    gain.prepare(48000.0);
    gain.set_gain_db(24.0F);
    const Stereo clipped = gain.process({huge, -huge});
    CHECK(finite(clipped));
    CHECK(gain.fault_code() == EffectFaultCode::non_finite_output);
    CHECK(gain.consume_fault_code() == EffectFaultCode::non_finite_output);
    CHECK_FALSE(gain.faulted());

    Delay delay;
    delay.prepare(48000.0);
    delay.set_parameter(ParameterId::delay_sync, 1.0F);
    const Stereo delayed = delay.process({}, std::numeric_limits<double>::quiet_NaN());
    CHECK(finite(delayed));
    CHECK(delay.fault_code() == EffectFaultCode::invalid_tempo);

    Lfo lfo;
    lfo.prepare(48000.0);
    CHECK(std::isfinite(lfo.process_sample(std::numeric_limits<double>::quiet_NaN())));
    CHECK(lfo.fault_code() == EffectFaultCode::invalid_tempo);
}

TEST_CASE("Parametric EQ and stereo width are separate, usable M1 processors") {
    using namespace divisi;
    Equalizer eq;
    eq.prepare(48000.0);
    CHECK(eq.set_parameter(ParameterId::equalizer_frequency, 1000.0F));
    CHECK(eq.set_parameter(ParameterId::equalizer_gain_db, 12.0F));
    CHECK(eq.set_parameter(ParameterId::equalizer_q, 0.707F));
    const Stereo impulse = eq.process({1.0F, 1.0F});
    CHECK(impulse.l > 1.0F);
    CHECK(impulse.r == doctest::Approx(impulse.l).epsilon(1e-7));

    StereoWidth width;
    width.prepare(48000.0);
    CHECK(width.set_parameter(ParameterId::stereo_width, 0.0F));
    Stereo output = width.process({1.0F, -1.0F});
    CHECK(output.l == doctest::Approx(0.0F).epsilon(1e-7));
    CHECK(output.r == doctest::Approx(0.0F).epsilon(1e-7));
    CHECK(width.set_parameter(ParameterId::stereo_width, 2.0F));
    output = width.process({1.0F, 0.0F});
    CHECK(output.l == doctest::Approx(1.5F).epsilon(1e-7));
    CHECK(output.r == doctest::Approx(-0.5F).epsilon(1e-7));
}
