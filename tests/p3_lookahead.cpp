#include <divisi/effects.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

namespace {

[[nodiscard]] bool silent(divisi::Stereo value) {
    return value.l == 0.0F && value.r == 0.0F;
}

[[nodiscard]] float peak(divisi::Stereo value) {
    return std::max(std::abs(value.l), std::abs(value.r));
}

} // namespace

TEST_CASE("Limiter lookahead prepare validates durations and reports latency") {
    using namespace divisi;
    Limiter limiter;
    limiter.prepare(48000.0);
    CHECK(limiter.latency_frames() == 0);
    CHECK_FALSE(limiter.prepare(48000.0, 2049));
    CHECK_FALSE(limiter.prepare(48000.0, static_cast<std::uint32_t>(-1)));
    CHECK(limiter.latency_frames() == 0);
    CHECK(limiter.prepare(48000.0, 2048));
    CHECK(limiter.latency_frames() == 2048);
    CHECK_FALSE(limiter.prepare(48000.0, 2049));
    CHECK(limiter.latency_frames() == 2048);
}

TEST_CASE("Limiter lookahead zero latency preserves the legacy processing path") {
    using namespace divisi;
    Limiter legacy;
    Limiter explicit_zero;
    legacy.prepare(48000.0);
    REQUIRE(explicit_zero.prepare(48000.0, 0));
    REQUIRE(legacy.set_parameter(ParameterId::limiter_ceiling_db, -6.0F));
    REQUIRE(explicit_zero.set_parameter(ParameterId::limiter_ceiling_db, -6.0F));
    for (int i = 0; i < 256; ++i) {
        const float x = static_cast<float>((i * 37) % 101) * 0.027F - 1.1F;
        const Stereo input{x, -0.37F * x};
        const Stereo a = legacy.process(input);
        const Stereo b = explicit_zero.process(input);
        CHECK(a.l == b.l);
        CHECK(a.r == b.r);
    }
}

TEST_CASE("Limiter lookahead delays input by exactly D frames with a silent prefix") {
    using namespace divisi;
    constexpr std::array<std::uint32_t, 5> durations{0, 1, 37, 257, 2048};
    for (const std::uint32_t duration : durations) {
        Limiter limiter;
        REQUIRE(limiter.prepare(48000.0, duration));
        REQUIRE(limiter.latency_frames() == duration);
        std::vector<Stereo> input(static_cast<std::size_t>(duration) + 5);
        for (std::size_t i = 0; i < input.size(); ++i) {
            input[i] = {0.1F + static_cast<float>(i % 7) * 0.01F,
                        -0.2F - static_cast<float>(i % 5) * 0.01F};
            const Stereo output = limiter.process(input[i]);
            if (i < duration) {
                CHECK(silent(output));
            } else {
                const Stereo expected = input[i - duration];
                CHECK(output.l == expected.l);
                CHECK(output.r == expected.r);
            }
        }
    }
}

TEST_CASE("Limiter lookahead anticipates future stereo peaks and remains peak-safe") {
    using namespace divisi;
    constexpr std::uint32_t duration = 37;
    Limiter limiter;
    REQUIRE(limiter.prepare(48000.0, duration));
    REQUIRE(limiter.set_parameter(ParameterId::limiter_ceiling_db, -6.0F));
    const float ceiling = std::pow(10.0F, -6.0F / 20.0F);

    Stereo first_output{};
    Stereo peak_output{};
    for (std::uint32_t frame = 0; frame <= duration * 2; ++frame) {
        Stereo input{0.2F, 0.2F};
        if (frame == duration) input = {0.2F, 1.5F};
        if (frame > duration) input = {};
        const Stereo output = limiter.process(input);
        if (frame < duration) {
            CHECK(silent(output));
        } else {
            CHECK(peak(output) <= ceiling);
            if (frame == duration) first_output = output; // x[0], before the upcoming peak
            if (frame == duration * 2) peak_output = output; // the delayed high right-channel peak
        }
    }
    CHECK(first_output.l > 0.0F);
    CHECK(first_output.l < 0.2F);
    CHECK(first_output.r < 0.2F); // linked reduction also acts on the other channel
    CHECK(peak(peak_output) <= ceiling);
    CHECK(peak_output.r > peak_output.l);
}

TEST_CASE("Limiter lookahead applies the queued ceiling to its matching input frame") {
    using namespace divisi;
    Limiter limiter;
    REQUIRE(limiter.prepare(48000.0, 3));
    REQUIRE(limiter.set_parameter(ParameterId::limiter_ceiling_db, -24.0F));
    const float low_ceiling = std::pow(10.0F, -24.0F / 20.0F);
    CHECK(silent(limiter.process({0.8F, -0.4F})));

    REQUIRE(limiter.set_parameter(ParameterId::limiter_ceiling_db, 0.0F));
    CHECK(silent(limiter.process({0.2F, 0.1F})));
    CHECK(silent(limiter.process({0.2F, 0.1F})));
    const Stereo first = limiter.process({0.2F, 0.1F});
    CHECK(peak(first) <= low_ceiling);
    CHECK(first.l > low_ceiling * 0.99F);

    Limiter ramp;
    REQUIRE(ramp.prepare(48000.0, 1));
    constexpr std::size_t frames = 32;
    std::array<float, frames> ceilings{};
    for (std::size_t i = 0; i < frames; ++i) {
        const float db = -24.0F + 24.0F * static_cast<float>(i) / static_cast<float>(frames - 1);
        REQUIRE(ramp.set_parameter(ParameterId::limiter_ceiling_db, db));
        ceilings[i] = std::pow(10.0F, db / 20.0F);
        const Stereo output = ramp.process({0.75F, -0.5F});
        if (i == 0) CHECK(silent(output));
        if (i >= 1) CHECK(peak(output) <= ceilings[i - 1]);
    }
}

TEST_CASE("Limiter lookahead checkpoint copies the full compatible ring and rejects other latency") {
    using namespace divisi;
    Limiter source;
    Limiter checkpoint;
    REQUIRE(source.prepare(48000.0, 37));
    REQUIRE(checkpoint.prepare(48000.0, 37));
    for (int i = 0; i < 11; ++i) {
        const float value = 0.1F + static_cast<float>(i) * 0.015F;
        CHECK(silent(source.process({value, -value})));
    }
    checkpoint.copy_state_from(source);
    for (int i = 0; i < 100; ++i) {
        const float db = -24.0F + static_cast<float>(i % 25);
        REQUIRE(source.set_parameter(ParameterId::limiter_ceiling_db, db));
        REQUIRE(checkpoint.set_parameter(ParameterId::limiter_ceiling_db, db));
        const float value = static_cast<float>((i * 13) % 17) * 0.04F;
        const Stereo input{value, -0.7F * value};
        const Stereo a = source.process(input);
        const Stereo b = checkpoint.process(input);
        CHECK(a.l == b.l);
        CHECK(a.r == b.r);
    }

    Limiter incompatible;
    REQUIRE(incompatible.prepare(48000.0, 36));
    incompatible.copy_state_from(source);
    CHECK(incompatible.latency_frames() == 36);
}

TEST_CASE("Limiter lookahead reset clears pending input without changing its latency") {
    using namespace divisi;
    Limiter limiter;
    REQUIRE(limiter.prepare(48000.0, 4));
    REQUIRE(limiter.set_parameter(ParameterId::limiter_ceiling_db, -6.0F));
    for (int i = 0; i < 4; ++i) CHECK(silent(limiter.process({2.0F, -2.0F})));
    const Stereo limited = limiter.process({2.0F, -2.0F});
    CHECK(peak(limited) <= std::pow(10.0F, -6.0F / 20.0F));

    limiter.reset();
    CHECK(limiter.latency_frames() == 4);
    for (int i = 0; i < 4; ++i) CHECK(silent(limiter.process({0.1F, -0.1F})));
    const Stereo first = limiter.process({0.1F, -0.1F});
    CHECK(first.l == doctest::Approx(0.1F).epsilon(1e-7));
    CHECK(first.r == doctest::Approx(-0.1F).epsilon(1e-7));
}

TEST_CASE("Limiter lookahead sanitizes non-finite samples and retains fault diagnostics") {
    using namespace divisi;
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const float inf = std::numeric_limits<float>::infinity();
    Limiter limiter;
    REQUIRE(limiter.prepare(48000.0, 1));
    CHECK(silent(limiter.process({nan, inf})));
    const Stereo sanitized = limiter.process({0.25F, 0.1F});
    CHECK(silent(sanitized));
    CHECK(limiter.fault_code() == EffectFaultCode::non_finite_input);
    const Stereo recovered = limiter.process({0.1F, 0.2F});
    CHECK(std::isfinite(recovered.l));
    CHECK(std::isfinite(recovered.r));
    CHECK(recovered.l == doctest::Approx(0.25F).epsilon(1e-6));
    CHECK(recovered.r == doctest::Approx(0.1F).epsilon(1e-6));
}

TEST_CASE("Limiter lookahead uses the fixed 80 ms linked release") {
    using namespace divisi;
    constexpr double sample_rate = 48000.0;
    Limiter limiter;
    REQUIRE(limiter.prepare(sample_rate, 1));
    REQUIRE(limiter.set_parameter(ParameterId::limiter_ceiling_db, -6.0F));
    const float ceiling = std::pow(10.0F, -6.0F / 20.0F);
    const float coefficient = std::exp(-1.0F / (0.080F * static_cast<float>(sample_rate)));

    CHECK(silent(limiter.process({2.0F, -2.0F})));
    const Stereo limited_peak = limiter.process({0.25F, -0.25F});
    CHECK(peak(limited_peak) <= ceiling);

    float envelope = ceiling / 2.0F;
    for (int frame = 2; frame < 100; ++frame) {
        envelope = 1.0F + coefficient * (envelope - 1.0F);
        const Stereo released = limiter.process({0.25F, -0.25F});
        CHECK(released.l == doctest::Approx(0.25F * envelope).epsilon(1e-6));
        CHECK(released.r == doctest::Approx(-0.25F * envelope).epsilon(1e-6));
    }
}
