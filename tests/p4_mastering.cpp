#include <divisi/mastering.hpp>

#include <doctest/doctest.h>

#include <bit>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <numbers>
#include <vector>

namespace {

[[nodiscard]] double rms(const std::vector<float>& samples, std::size_t begin = 0) {
    double energy{};
    for (std::size_t i = begin; i < samples.size(); ++i)
        energy += static_cast<double>(samples[i]) * samples[i];
    const auto count = samples.size() - begin;
    return count == 0 ? 0.0 : std::sqrt(energy / static_cast<double>(count));
}

[[nodiscard]] std::vector<divisi::Stereo> sine(double frequency, double sample_rate,
                                                std::size_t frames, float amplitude,
                                                bool anti_phase = false) {
    std::vector<divisi::Stereo> samples(frames);
    const double increment = 2.0 * std::numbers::pi * frequency / sample_rate;
    for (std::size_t i = 0; i < frames; ++i) {
        const float value = amplitude * static_cast<float>(std::sin(increment * static_cast<double>(i)));
        samples[i] = {value, anti_phase ? -value : value};
    }
    return samples;
}

[[nodiscard]] std::vector<divisi::Stereo> run(divisi::MasteringProcessor& processor,
                                               const std::vector<divisi::Stereo>& input,
                                               std::uint32_t block_size) {
    std::vector<divisi::Stereo> output(input.size());
    for (std::size_t offset = 0; offset < input.size();) {
        const auto count = static_cast<std::uint32_t>(
            std::min<std::size_t>(block_size, input.size() - offset));
        processor.process(input.data() + offset, output.data() + offset, count);
        offset += count;
    }
    return output;
}

[[nodiscard]] std::vector<float> left_channel(const std::vector<divisi::Stereo>& samples) {
    std::vector<float> result;
    result.reserve(samples.size());
    for (const auto sample : samples) result.push_back(sample.l);
    return result;
}

} // namespace

TEST_CASE("Mastering defaults are transparent, zero-latency and buffer-size independent") {
    using namespace divisi;
    MasteringProcessor processor;
    CHECK(processor.prepare(48000.0));
    CHECK(processor.latency_frames() == 0);
    CHECK(processor.processing_latency_seconds() == 0.0);
    CHECK(processor.gain_reduction_db() == 0.0F);

    std::vector<Stereo> input(2048);
    input[0] = {1.0F, -0.75F};
    for (std::size_t i = 1; i < input.size(); ++i) {
        const float x = 0.6F * static_cast<float>(std::sin(2.0 * std::numbers::pi * 997.0 * i / 48000.0));
        input[i] = {x, -0.5F * x};
    }
    std::vector<Stereo> output(input.size());
    processor.process(input.data(), output.data(), static_cast<std::uint32_t>(input.size()));
    double residual_energy{};
    for (std::size_t i = 0; i < input.size(); ++i) {
        residual_energy += std::pow(static_cast<double>(output[i].l - input[i].l), 2.0);
        residual_energy += std::pow(static_cast<double>(output[i].r - input[i].r), 2.0);
    }
    CHECK(residual_energy == 0.0);

    processor.set_bypass(true);
    const Stereo exceptional{std::numeric_limits<float>::infinity(), -0.25F};
    const Stereo bypassed = processor.process(exceptional);
    CHECK(bypassed.l == 0.0F);
    CHECK(bypassed.r == exceptional.r);
    CHECK(processor.gain_reduction_db() == 0.0F);
    CHECK(processor.faulted());
    CHECK(processor.fault_code() == EffectFaultCode::non_finite_input);
    processor.set_bypass(false);

    const auto fixture = sine(731.0, 48000.0, 2048, 0.8F);
    MasteringProcessor samplewise;
    MasteringProcessor blockwise;
    REQUIRE(samplewise.prepare(48000.0));
    REQUIRE(blockwise.prepare(48000.0));
    const auto expected = run(samplewise, fixture, 1);
    for (const std::uint32_t size : {64U, 128U, 256U}) {
        MasteringProcessor candidate;
        REQUIRE(candidate.prepare(48000.0));
        const auto actual = run(candidate, fixture, size);
        for (std::size_t i = 0; i < actual.size(); ++i) {
            CHECK(actual[i].l == expected[i].l);
            CHECK(actual[i].r == expected[i].r);
        }
    }
}

TEST_CASE("Mastering bypass is bit-exact for finite samples and isolates invalid samples") {
    using namespace divisi;
    MasteringSettings settings;
    settings.bands[0].enabled = true;
    settings.bands[0].center_hz = 1000.0F;
    settings.bands[0].gain_db = 3.0F;
    MasteringProcessor processor;
    REQUIRE(processor.prepare(48000.0));
    REQUIRE(processor.set_settings(settings));
    (void)run(processor, sine(1000.0, 48000.0, 24000, 0.2F), 64);
    CHECK(processor.band_gain_db(0) == doctest::Approx(3.0F).epsilon(0.01));

    processor.set_bypass(true);
    CHECK(processor.band_gain_db(0) == 0.0F);
    CHECK(processor.gain_reduction_db() == 0.0F);
    const Stereo finite_sample{-0.0F, std::nextafter(0.5F, 1.0F)};
    const Stereo passthrough = processor.process(finite_sample);
    CHECK(std::bit_cast<std::uint32_t>(passthrough.l) ==
          std::bit_cast<std::uint32_t>(finite_sample.l));
    CHECK(std::bit_cast<std::uint32_t>(passthrough.r) ==
          std::bit_cast<std::uint32_t>(finite_sample.r));

    const Stereo invalid{std::numeric_limits<float>::quiet_NaN(),
                         -std::numeric_limits<float>::infinity()};
    const Stereo isolated = processor.process(invalid);
    CHECK(isolated.l == 0.0F);
    CHECK(isolated.r == 0.0F);
    const Stereo partial{std::numeric_limits<float>::infinity(), -0.125F};
    const Stereo partial_isolated = processor.process(partial);
    CHECK(partial_isolated.l == 0.0F);
    CHECK(partial_isolated.r == partial.r);
    CHECK(processor.faulted());
    CHECK(processor.fault_code() == EffectFaultCode::non_finite_input);
    CHECK(processor.band_gain_db(0) == 0.0F);
}

TEST_CASE("Mastering preserving settings retains crest and band-filter history") {
    using namespace divisi;
    MasteringSettings crest_settings;
    crest_settings.threshold_dbfs = -24.0F;
    crest_settings.ratio = 2.0F;
    crest_settings.attack_ms = 5.0F;
    crest_settings.maximum_reduction_db = 12.0F;
    MasteringProcessor retained_envelope;
    MasteringProcessor reset_envelope;
    REQUIRE(retained_envelope.prepare(48000.0));
    REQUIRE(reset_envelope.prepare(48000.0));
    REQUIRE(retained_envelope.set_settings(crest_settings));
    REQUIRE(reset_envelope.set_settings(crest_settings));
    for (int i = 0; i < 512; ++i) {
        (void)retained_envelope.process({0.8F, 0.8F});
        (void)reset_envelope.process({0.8F, 0.8F});
    }
    auto changed_crest = crest_settings;
    changed_crest.ratio = 3.0F;
    auto invalid = changed_crest;
    invalid.width = 3.0F;
    CHECK_FALSE(retained_envelope.set_settings_preserving_state(invalid));
    CHECK(retained_envelope.settings().ratio == crest_settings.ratio);
    REQUIRE(retained_envelope.set_settings_preserving_state(changed_crest));
    REQUIRE(reset_envelope.set_settings(changed_crest));
    (void)retained_envelope.process({0.8F, 0.8F});
    (void)reset_envelope.process({0.8F, 0.8F});
    CHECK(retained_envelope.gain_reduction_db() > 8.0F);
    CHECK(reset_envelope.gain_reduction_db() == 0.0F);

    MasteringSettings eq_settings;
    eq_settings.bands[0].enabled = true;
    eq_settings.bands[0].center_hz = 1000.0F;
    eq_settings.bands[0].gain_db = 6.0F;
    MasteringProcessor retained_filter;
    MasteringProcessor reset_filter;
    REQUIRE(retained_filter.prepare(48000.0));
    REQUIRE(reset_filter.prepare(48000.0));
    REQUIRE(retained_filter.set_settings(eq_settings));
    REQUIRE(reset_filter.set_settings(eq_settings));
    (void)retained_filter.process({1.0F, 1.0F});
    (void)reset_filter.process({1.0F, 1.0F});
    eq_settings.bands[0].gain_db = -3.0F;
    REQUIRE(retained_filter.set_settings_preserving_state(eq_settings));
    REQUIRE(reset_filter.set_settings(eq_settings));
    const Stereo retained_tail = retained_filter.process({});
    const Stereo reset_tail = reset_filter.process({});
    CHECK(std::abs(retained_tail.l) > 1.0e-5F);
    CHECK(reset_tail.l == 0.0F);
    CHECK(reset_tail.r == 0.0F);
}

TEST_CASE("Mastering M/S width and low-frequency mono protection are frequency selective") {
    using namespace divisi;
    MasteringSettings settings;
    settings.width = 0.5F;
    MasteringProcessor width;
    REQUIRE(width.prepare(48000.0));
    REQUIRE(width.set_settings(settings));
    const auto high_side = sine(1000.0, 48000.0, 48000, 1.0F, true);
    const auto width_out = run(width, high_side, 128);
    const auto width_rms = rms(left_channel(width_out), 12000);
    CHECK(width_rms == doctest::Approx(rms(left_channel(high_side), 12000) * 0.5).epsilon(0.015));

    settings.width = 1.0F;
    settings.low_mono_hz = 120.0F;
    settings.low_mono_amount = 1.0F;
    MasteringProcessor mono_guard;
    REQUIRE(mono_guard.prepare(48000.0));
    REQUIRE(mono_guard.set_settings(settings));
    const auto low_side = sine(20.0, 48000.0, 48000, 1.0F, true);
    const auto low_out = run(mono_guard, low_side, 64);
    CHECK(rms(left_channel(low_out), 12000) < rms(left_channel(low_side), 12000) * 0.25);

    MasteringProcessor upper_side;
    REQUIRE(upper_side.prepare(48000.0));
    REQUIRE(upper_side.set_settings(settings));
    const auto upper_input = sine(1000.0, 48000.0, 48000, 1.0F, true);
    const auto upper_out = run(upper_side, upper_input, 256);
    CHECK(rms(left_channel(upper_out), 12000) > rms(left_channel(upper_input), 12000) * 0.98);

    MasteringProcessor mid_only;
    settings.low_mono_amount = 0.0F;
    settings.width = 0.0F;
    REQUIRE(mid_only.prepare(48000.0));
    REQUIRE(mid_only.set_settings(settings));
    const auto input = sine(440.0, 48000.0, 4096, 0.6F, false);
    const auto output = run(mid_only, input, 64);
    for (const auto frame : output) CHECK(frame.l == frame.r);
}

TEST_CASE("Mastering crest control and reference correction produce measurable effects") {
    using namespace divisi;
    MasteringSettings crest_settings;
    crest_settings.threshold_dbfs = -6.0F;
    crest_settings.ratio = 2.0F;
    crest_settings.attack_ms = 5.0F;
    crest_settings.release_ms = 100.0F;
    crest_settings.maximum_reduction_db = 9.0F;
    MasteringProcessor crest;
    REQUIRE(crest.prepare(48000.0));
    REQUIRE(crest.set_settings(crest_settings));
    const auto loud = sine(997.0, 48000.0, 24000, 2.0F);
    const auto compressed = run(crest, loud, 128);
    CHECK(crest.gain_reduction_db() == doctest::Approx(6.0F).epsilon(0.45));
    CHECK(rms(left_channel(compressed), 12000) < rms(left_channel(loud), 12000) * 0.53);
    CHECK(crest.latency_frames() == 0);

    MasteringSettings shape_settings;
    shape_settings.bands[0].enabled = true;
    shape_settings.bands[0].center_hz = 1000.0F;
    shape_settings.bands[0].gain_db = 6.0F;
    shape_settings.bands[0].q = 0.70710678F;
    MasteringProcessor shape;
    REQUIRE(shape.prepare(48000.0));
    REQUIRE(shape.set_settings(shape_settings));
    const auto tone = sine(1000.0, 48000.0, 48000, 0.2F);
    const auto shaped = run(shape, tone, 256);
    CHECK(rms(left_channel(shaped), 12000) == doctest::Approx(
        rms(left_channel(tone), 12000) * std::pow(10.0, 6.0 / 20.0)).epsilon(0.08));
    CHECK(shape.band_gain_db(0) == doctest::Approx(6.0F).epsilon(0.01));

    shape_settings.bands[0].gain_db = 0.0F;
    shape_settings.bands[0].threshold_dbfs = -30.0F;
    shape_settings.bands[0].dynamic_range_db = -6.0F;
    MasteringProcessor dynamic_shape;
    REQUIRE(dynamic_shape.prepare(48000.0));
    REQUIRE(dynamic_shape.set_settings(shape_settings));
    const auto quiet = sine(1000.0, 48000.0, 24000, 0.005F);
    const auto quiet_out = run(dynamic_shape, quiet, 64);
    CHECK(dynamic_shape.band_gain_db(0) == doctest::Approx(0.0F).epsilon(0.02));
    dynamic_shape.reset();
    const auto loud_tone = sine(1000.0, 48000.0, 24000, 2.0F);
    const auto loud_out = run(dynamic_shape, loud_tone, 64);
    CHECK(dynamic_shape.band_gain_db(0) == doctest::Approx(-6.0F).epsilon(0.02));
    CHECK(rms(left_channel(loud_out), 12000) < rms(left_channel(loud_tone), 12000) * 0.56);
    CHECK(rms(left_channel(quiet_out), 12000) == doctest::Approx(rms(left_channel(quiet), 12000)).epsilon(0.03));
}

TEST_CASE("Mastering validation, extreme samples and compatible checkpoints are safe") {
    using namespace divisi;
    MasteringProcessor processor;
    REQUIRE(processor.prepare(48000.0));
    CHECK_FALSE(processor.prepare(0.0));
    CHECK(processor.sample_rate() == 48000.0);
    auto invalid = processor.settings();
    invalid.width = 3.0F;
    CHECK_FALSE(processor.set_settings(invalid));
    CHECK(processor.settings().width == 1.0F);
    invalid = processor.settings();
    invalid.bands[0].gain_db = 6.1F;
    CHECK_FALSE(processor.set_settings(invalid));

    auto settings = processor.settings();
    settings.threshold_dbfs = -12.0F;
    settings.ratio = 2.0F;
    settings.maximum_reduction_db = 8.0F;
    settings.bands[0].enabled = true;
    settings.bands[0].center_hz = 800.0F;
    settings.bands[0].gain_db = 2.0F;
    REQUIRE(processor.set_settings(settings));
    const std::array<Stereo, 4> extremes{{
        {std::numeric_limits<float>::max(), -std::numeric_limits<float>::max()},
        {std::numeric_limits<float>::infinity(), 1.0F},
        {std::numeric_limits<float>::quiet_NaN(), -1.0F},
        {1.0e30F, -1.0e30F},
    }};
    for (const auto frame : extremes) {
        const auto out = processor.process(frame);
        CHECK(std::isfinite(out.l));
        CHECK(std::isfinite(out.r));
    }
    CHECK(processor.faulted());
    CHECK(processor.fault_code() == EffectFaultCode::non_finite_input);

    MasteringProcessor source;
    MasteringProcessor checkpoint;
    REQUIRE(source.prepare(48000.0));
    REQUIRE(checkpoint.prepare(48000.0));
    REQUIRE(source.set_settings(settings));
    REQUIRE(checkpoint.set_settings(settings));
    for (int i = 0; i < 512; ++i) (void)source.process({0.7F, 0.2F});
    checkpoint.copy_state_from(source);
    for (int i = 0; i < 256; ++i) {
        const Stereo input{0.3F * std::sin(0.1F * i), -0.2F * std::cos(0.03F * i)};
        const auto expected = source.process(input);
        const auto actual = checkpoint.process(input);
        CHECK(actual.l == expected.l);
        CHECK(actual.r == expected.r);
    }

    MasteringProcessor incompatible;
    REQUIRE(incompatible.prepare(96000.0));
    auto other_settings = settings;
    other_settings.width = 0.5F;
    REQUIRE(incompatible.set_settings(other_settings));
    MasteringProcessor fresh;
    REQUIRE(fresh.prepare(96000.0));
    REQUIRE(fresh.set_settings(other_settings));
    incompatible.copy_state_from(source);
    const Stereo probe{0.1F, -0.2F};
    CHECK(incompatible.process(probe).l == fresh.process(probe).l);
}

TEST_CASE("Mastering timing settings remain sample-rate invariant and impulse stays immediate") {
    using namespace divisi;
    auto settings = MasteringSettings{};
    settings.threshold_dbfs = -12.0F;
    settings.ratio = 2.5F;
    settings.attack_ms = 3.0F;
    settings.release_ms = 120.0F;
    settings.maximum_reduction_db = 8.0F;
    MasteringProcessor at_48k;
    MasteringProcessor at_96k;
    REQUIRE(at_48k.prepare(48000.0));
    REQUIRE(at_96k.prepare(96000.0));
    REQUIRE(at_48k.set_settings(settings));
    REQUIRE(at_96k.set_settings(settings));
    const auto input_48 = sine(440.0, 48000.0, 24000, 1.5F);
    const auto input_96 = sine(440.0, 96000.0, 48000, 1.5F);
    (void)run(at_48k, input_48, 64);
    (void)run(at_96k, input_96, 256);
    CHECK(at_48k.gain_reduction_db() == doctest::Approx(at_96k.gain_reduction_db()).epsilon(0.05));
    REQUIRE(at_48k.prepare(96000.0));
    CHECK(at_48k.sample_rate() == 96000.0);
    CHECK(at_48k.gain_reduction_db() == 0.0F);
    CHECK(at_48k.settings().attack_ms == settings.attack_ms);
    MasteringProcessor rate_reference;
    REQUIRE(rate_reference.prepare(96000.0));
    REQUIRE(rate_reference.set_settings(settings));
    const auto migrated = run(at_48k, input_96, 64);
    const auto reference = run(rate_reference, input_96, 256);
    for (std::size_t i = 0; i < migrated.size(); ++i) {
        CHECK(migrated[i].l == reference[i].l);
        CHECK(migrated[i].r == reference[i].r);
    }

    MasteringSettings eq_settings;
    eq_settings.bands[0].enabled = true;
    eq_settings.bands[0].center_hz = 1200.0F;
    eq_settings.bands[0].gain_db = -3.0F;
    MasteringProcessor impulse_processor;
    REQUIRE(impulse_processor.prepare(48000.0));
    REQUIRE(impulse_processor.set_settings(eq_settings));
    const std::array<Stereo, 4> impulse{{{1.0F, 1.0F}, {}, {}, {}}};
    std::array<Stereo, 4> response{};
    impulse_processor.process(impulse.data(), response.data(), static_cast<std::uint32_t>(impulse.size()));
    CHECK(response[0].l != 0.0F);
    CHECK(response[0].l == response[0].r);
    CHECK(impulse_processor.latency_frames() == 0);
}

TEST_CASE("Mastering clears dormant band history, flushes denormals and resets reproducibly") {
    using namespace divisi;
    MasteringSettings settings;
    settings.width = 0.5F;
    settings.bands[0].enabled = true;
    settings.bands[0].center_hz = 1000.0F;
    settings.bands[0].gain_db = 6.0F;

    MasteringProcessor processor;
    REQUIRE(processor.prepare(48000.0));
    REQUIRE(processor.set_settings(settings));
    const auto impulse = processor.process({1.0F, 1.0F});
    CHECK(std::abs(impulse.l) > 0.01F);

    settings.bands[0].enabled = false;
    REQUIRE(processor.set_settings_preserving_state(settings));
    settings.bands[0].enabled = true;
    REQUIRE(processor.set_settings_preserving_state(settings));
    const Stereo reopened = processor.process({});
    CHECK(reopened.l == 0.0F);
    CHECK(reopened.r == 0.0F);

    const float denormal = std::numeric_limits<float>::denorm_min();
    for (int i = 0; i < 1024; ++i) {
        const Stereo out = processor.process({denormal, -denormal});
        CHECK(out.l == 0.0F);
        CHECK(out.r == 0.0F);
        CHECK(std::isfinite(out.l));
        CHECK(std::isfinite(out.r));
    }

    const auto fixture = sine(731.0, 48000.0, 4096, 0.8F);
    processor.reset();
    const auto first = run(processor, fixture, 64);
    processor.reset();
    const auto second = run(processor, fixture, 256);
    for (std::size_t i = 0; i < first.size(); ++i) {
        CHECK(first[i].l == second[i].l);
        CHECK(first[i].r == second[i].r);
    }

    MasteringSettings active_settings = settings;
    MasteringProcessor inactive;
    REQUIRE(inactive.prepare(48000.0));
    REQUIRE(inactive.set_settings(active_settings));
    (void)inactive.process({1.0F, 1.0F});
    MasteringSettings neutral;
    REQUIRE(inactive.set_settings_preserving_state(neutral));
    REQUIRE(inactive.set_settings_preserving_state(active_settings));
    const Stereo after_reopen = inactive.process({});
    CHECK(after_reopen.l == 0.0F);
    CHECK(after_reopen.r == 0.0F);

    MasteringSettings crest;
    crest.threshold_dbfs = -24.0F;
    crest.ratio = 2.0F;
    crest.maximum_reduction_db = 12.0F;
    crest.width = 0.5F;
    MasteringProcessor compressor;
    REQUIRE(compressor.prepare(48000.0));
    REQUIRE(compressor.set_settings(crest));
    for (int i = 0; i < 512; ++i) (void)compressor.process({0.8F, 0.8F});
    CHECK(compressor.gain_reduction_db() > 1.0F);
    crest.maximum_reduction_db = 0.0F;
    REQUIRE(compressor.set_settings_preserving_state(crest));
    crest.maximum_reduction_db = 12.0F;
    REQUIRE(compressor.set_settings_preserving_state(crest));
    (void)compressor.process({});
    CHECK(compressor.gain_reduction_db() == 0.0F);

    MasteringSettings mono;
    mono.low_mono_amount = 1.0F;
    MasteringProcessor mono_guard;
    REQUIRE(mono_guard.prepare(48000.0));
    REQUIRE(mono_guard.set_settings(mono));
    (void)mono_guard.process({1.0F, -1.0F});
    mono.low_mono_amount = 0.0F;
    REQUIRE(mono_guard.set_settings_preserving_state(mono));
    mono.low_mono_amount = 1.0F;
    REQUIRE(mono_guard.set_settings_preserving_state(mono));
    const Stereo after_mono_reopen = mono_guard.process({});
    CHECK(after_mono_reopen.l == 0.0F);
    CHECK(after_mono_reopen.r == 0.0F);
}

TEST_CASE("Mastering repeated low-frequency sweeps return to exact stable coefficients") {
    using namespace divisi;
    MasteringSettings original;
    original.threshold_dbfs = -24.0F;
    original.ratio = 4.0F;
    original.attack_ms = 0.5F;
    original.release_ms = 5.5F;
    original.maximum_reduction_db = 12.0F;
    original.low_mono_hz = 20.0F;
    original.low_mono_amount = 0.5F;
    original.bands[0].enabled = true;
    original.bands[0].center_hz = 20.0F;
    original.bands[0].gain_db = 5.5F;
    original.bands[0].q = 4.0F;

    MasteringProcessor swept;
    MasteringProcessor fresh;
    REQUIRE(swept.prepare(48000.0));
    REQUIRE(fresh.prepare(48000.0));
    REQUIRE(swept.set_settings(original));
    REQUIRE(fresh.set_settings(original));

    constexpr int sweep_cycles = 4096;
    for (int cycle = 0; cycle < sweep_cycles; ++cycle) {
        auto excursion = original;
        excursion.attack_ms = 0.501F;
        excursion.release_ms = 5.51F;
        excursion.low_mono_hz = 20.25F;
        excursion.bands[0].center_hz = 20.25F;
        excursion.bands[0].gain_db = 5.6F;
        excursion.bands[0].q = 3.9F;
        REQUIRE(swept.set_settings_preserving_state(excursion));
        const float tone = 0.7F * static_cast<float>(
            std::sin(2.0 * std::numbers::pi * 20.0 * (2 * cycle) / 48000.0));
        const Stereo first = swept.process({tone, -tone});
        CHECK(std::isfinite(first.l));
        CHECK(std::isfinite(first.r));
        CHECK(std::abs(first.l) < 100.0F);
        CHECK(std::abs(first.r) < 100.0F);

        REQUIRE(swept.set_settings_preserving_state(original));
        const float next_tone = 0.7F * static_cast<float>(
            std::sin(2.0 * std::numbers::pi * 20.0 * (2 * cycle + 1) / 48000.0));
        const Stereo second = swept.process({next_tone, -next_tone});
        CHECK(std::isfinite(second.l));
        CHECK(std::isfinite(second.r));
        CHECK(std::abs(second.l) < 100.0F);
        CHECK(std::abs(second.r) < 100.0F);
    }

    swept.reset();
    fresh.reset();
    const auto fixture = sine(20.0, 48000.0, 4096, 0.7F, true);
    const auto returned = run(swept, fixture, 64);
    const auto reference = run(fresh, fixture, 256);
    for (std::size_t i = 0; i < returned.size(); ++i) {
        CHECK(returned[i].l == reference[i].l);
        CHECK(returned[i].r == reference[i].r);
    }
}
