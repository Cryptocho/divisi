#include <divisi/elastic.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <numbers>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <chrono>
#include <span>
#include <stop_token>
#include <string>
#include <optional>
#include <utility>
#include <vector>
#include <thread>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {
using divisi::Stereo;
using namespace divisi::elastic;

std::vector<Stereo> tone(std::uint32_t sampleRate, std::uint64_t frames,
                         double leftHz = 220.0, double rightHz = 440.0) {
    std::vector<Stereo> samples(static_cast<std::size_t>(frames));
    for (std::uint64_t i = 0; i < frames; ++i) {
        const double time = static_cast<double>(i) / sampleRate;
        samples[static_cast<std::size_t>(i)] = {
            static_cast<float>(0.24 * std::sin(2.0 * std::numbers::pi * leftHz * time)),
            static_cast<float>(0.13 * std::sin(2.0 * std::numbers::pi * rightHz * time))};
    }
    return samples;
}

double crossing_frequency(std::span<const Stereo> samples, std::uint32_t sampleRate,
                          bool rightChannel) {
    std::vector<double> crossings;
    const std::size_t first = samples.size() / 4;
    const std::size_t last = samples.size() * 3 / 4;
    for (std::size_t i = first + 1; i < last; ++i) {
        const double before = rightChannel ? samples[i - 1].r : samples[i - 1].l;
        const double after = rightChannel ? samples[i].r : samples[i].l;
        if (before <= 0.0 && after > 0.0) {
            const double fraction = -before / (after - before);
            crossings.push_back(static_cast<double>(i - 1) + fraction);
        }
    }
    if (crossings.size() < 3) return 0.0;
    return static_cast<double>(crossings.size() - 1) * sampleRate /
           (crossings.back() - crossings.front());
}

std::uint64_t maximum_frame_near(std::span<const Stereo> samples, std::uint64_t expected,
                                 std::uint64_t radius) {
    const std::uint64_t first = expected > radius ? expected - radius : 0;
    const std::uint64_t last = std::min<std::uint64_t>(samples.size(), expected + radius + 1);
    std::uint64_t peakFrame = first;
    double peak = -1.0;
    for (std::uint64_t i = first; i < last; ++i) {
        const Stereo value = samples[static_cast<std::size_t>(i)];
        const double magnitude = std::max(std::abs(static_cast<double>(value.l)),
                                          std::abs(static_cast<double>(value.r)));
        if (magnitude > peak) {
            peak = magnitude;
            peakFrame = i;
        }
    }
    return peakFrame;
}

bool write_audition_wave(const std::filesystem::path& path,
                         std::span<const Stereo> samples, std::uint32_t sampleRate) {
    if (samples.size() > (std::numeric_limits<std::uint32_t>::max() - 36U) / 8U) return false;
    std::error_code error;
    std::filesystem::create_directories(path.parent_path(), error);
    if (error) return false;
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output) return false;
    const auto put32 = [&](std::uint32_t value) {
        const std::array<char, 4> bytes{
            static_cast<char>(value & 0xffU), static_cast<char>((value >> 8) & 0xffU),
            static_cast<char>((value >> 16) & 0xffU), static_cast<char>((value >> 24) & 0xffU)};
        output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    };
    output.write("RIFF", 4);
    put32(static_cast<std::uint32_t>(36U + samples.size() * 8U));
    output.write("WAVEfmt ", 8);
    put32(16);
    const std::array<char, 4> format{3, 0, 2, 0};
    output.write(format.data(), static_cast<std::streamsize>(format.size()));
    put32(sampleRate);
    put32(sampleRate * 8U);
    const std::array<char, 4> blockAlign{8, 0, 32, 0};
    output.write(blockAlign.data(), static_cast<std::streamsize>(blockAlign.size()));
    output.write("data", 4);
    put32(static_cast<std::uint32_t>(samples.size() * 8U));
    for (const Stereo sample : samples) {
        put32(std::bit_cast<std::uint32_t>(sample.l));
        put32(std::bit_cast<std::uint32_t>(sample.r));
    }
    output.flush();
    return output.good();
}

Result<StretchResult> process(std::span<const Stereo> samples, std::uint32_t rate,
                              std::uint64_t targetFrames,
                              std::span<const FrameKnot> knots = {},
                              const Options& options = {}, std::stop_token stop = {}) {
    return stretch_stereo(samples, rate,
        StretchRequest{0, samples.size(), 0, targetFrames, knots}, options, stop);
}

bool trusted_stretch_tools_installed() {
    struct stat directory {};
    if (::lstat("/usr/bin", &directory) != 0 || !S_ISDIR(directory.st_mode) ||
        directory.st_uid != 0 || (directory.st_mode & 0022) != 0) return false;
    const auto trustedExecutable = [](const char* path) {
        struct stat executable {};
        if (::lstat(path, &executable) != 0 || !S_ISREG(executable.st_mode) ||
            (executable.st_uid != 0 && executable.st_uid != ::geteuid()) ||
            (executable.st_mode & 0022) != 0 || ::access(path, X_OK) != 0) return false;
        const int fd = ::open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) return false;
        std::array<unsigned char, 4> magic{};
        const ssize_t count = ::read(fd, magic.data(), magic.size());
        ::close(fd);
        return count == 4 && magic[0] == 0x7fU && magic[1] == 'E' &&
               magic[2] == 'L' && magic[3] == 'F';
    };
    return trustedExecutable("/usr/bin/rubberband") &&
           trustedExecutable("/usr/bin/prlimit");
}

} // namespace

TEST_CASE("P3 elastic: identity is deterministic and bypasses the optional CLI") {
    const auto input = tone(48'000, 2'048);
    constexpr std::uint64_t sourceStart = 1'000;
    constexpr std::uint64_t targetStart = 9'000;
    const std::array<FrameKnot, 1> knots{{{sourceStart + 512, targetStart + 512}}};
    const StretchRequest request{sourceStart, sourceStart + input.size(),
                                 targetStart, targetStart + input.size(), knots};
    const auto result = stretch_stereo(input, 48'000, request);
    REQUIRE(result);
    CHECK(result->recipe.identity);
    CHECK(result->recipe.schemaVersion == 1);
    CHECK(result->recipe.algorithm == "R3-piecewise-constant");
    CHECK(result->recipe.processorVersion == "not-invoked (identity bypass)");
    CHECK(result->recipe.crossfadeFrames == 0);
    CHECK(result->targetStartFrame == targetStart);
    CHECK(result->targetEndFrame == targetStart + input.size());
    CHECK(result->recipe.sourceStartFrame == sourceStart);
    CHECK(result->recipe.contextFrames == 0);
    REQUIRE(result->samples.size() == input.size());
    for (std::size_t i = 0; i < input.size(); ++i) {
        CHECK(std::bit_cast<std::uint32_t>(result->samples[i].l) ==
              std::bit_cast<std::uint32_t>(input[i].l));
        CHECK(std::bit_cast<std::uint32_t>(result->samples[i].r) ==
              std::bit_cast<std::uint32_t>(input[i].r));
    }
}

TEST_CASE("P3 elastic: constant R3 ratios preserve pitch, stereo, amplitude, and exact frames") {
    constexpr std::uint32_t rate = 48'000;
    constexpr std::uint64_t sourceFrames = 4ULL * rate;
    const auto input = tone(rate, sourceFrames);
    const bool toolsExpected = trusted_stretch_tools_installed();
    for (const auto [numerator, denominator] :
         std::array<std::pair<std::uint32_t, std::uint32_t>, 3>{{{1, 2}, {5, 4}, {2, 1}}}) {
        const std::uint64_t targetFrames = sourceFrames * numerator / denominator;
        const auto result = process(input, rate, targetFrames);
        if (!result) {
            CHECK_FALSE(toolsExpected);
            CHECK(result.error().code == ErrorCode::unavailable);
            return; // Identity/default project operation still works without optional stretch tools.
        }
        CHECK(toolsExpected);
        CHECK(result->samples.size() == targetFrames);
        CHECK(result->targetStartFrame == 0);
        CHECK(result->targetEndFrame == targetFrames);
        CHECK_FALSE(result->recipe.processorVersion.empty());
        const double leftPitch = crossing_frequency(result->samples, rate, false);
        const double rightPitch = crossing_frequency(result->samples, rate, true);
        CHECK(std::abs(leftPitch - 220.0) < 0.8);
        CHECK(std::abs(rightPitch - 440.0) < 0.8);
        double leftRms = 0.0;
        double rightRms = 0.0;
        const std::size_t begin = result->samples.size() / 4;
        const std::size_t end = result->samples.size() * 3 / 4;
        for (std::size_t i = begin; i < end; ++i) {
            leftRms += static_cast<double>(result->samples[i].l) * result->samples[i].l;
            rightRms += static_cast<double>(result->samples[i].r) * result->samples[i].r;
        }
        leftRms = std::sqrt(leftRms / static_cast<double>(end - begin));
        rightRms = std::sqrt(rightRms / static_cast<double>(end - begin));
        CHECK(std::abs(leftRms - 0.24 / std::sqrt(2.0)) < 0.01);
        CHECK(std::abs(rightRms - 0.13 / std::sqrt(2.0)) < 0.01);
        const char* auditionPath = std::getenv("DIVISI_ELASTIC_AUDITION");
        if (numerator == 5 && auditionPath != nullptr && *auditionPath != 0) {
            CHECK(write_audition_wave(auditionPath, result->samples, rate));
        }
    }
}

TEST_CASE("P3 elastic: piecewise knots retain exact duration and transient timing through crossfades") {
    constexpr std::uint32_t rate = 48'000;
    constexpr std::uint64_t knotSource = 2ULL * rate;
    constexpr std::uint64_t sourceEnd = 4ULL * rate;
    constexpr std::uint64_t knotTarget = 3ULL * rate / 2;
    constexpr std::uint64_t targetEnd = 4ULL * rate;
    auto input = tone(rate, sourceEnd, 110.0, 330.0);
    for (int delta = -240; delta <= 240; ++delta) {
        const std::int64_t signedIndex = static_cast<std::int64_t>(knotSource) + delta;
        if (signedIndex >= 0 && signedIndex < static_cast<std::int64_t>(input.size())) {
            const std::size_t index = static_cast<std::size_t>(signedIndex);
            const int distanceFromPeak = delta + 240;
            const float click = distanceFromPeak == 0 ? 0.85F : static_cast<float>(
                0.85 * std::exp(-static_cast<double>(distanceFromPeak) / 42.0));
            input[index].l += click;
            input[index].r -= click * 0.65F;
        }
    }
    const std::array<FrameKnot, 1> knots{{{knotSource, knotTarget}}};
    const auto result = process(input, rate, targetEnd, knots);
    if (!result) {
        CHECK(result.error().code == ErrorCode::unavailable);
        return;
    }
    REQUIRE(result->samples.size() == targetEnd);
    CHECK(result->recipe.knots.size() == 3);
    CHECK(result->recipe.crossfadeFrames == 480);
    const std::uint64_t expectedClick = knotTarget - 180;
    const std::uint64_t foundClick = maximum_frame_near(result->samples, expectedClick, rate / 25);
    CHECK(std::abs(static_cast<std::int64_t>(foundClick) -
                   static_cast<std::int64_t>(expectedClick)) <= static_cast<std::int64_t>(rate / 200));
    const auto repeated = process(input, rate, targetEnd, knots);
    REQUIRE(repeated);
    REQUIRE(repeated->samples.size() == result->samples.size());
    for (std::size_t i = 0; i < result->samples.size(); ++i) {
        CHECK(std::bit_cast<std::uint32_t>(repeated->samples[i].l) ==
              std::bit_cast<std::uint32_t>(result->samples[i].l));
        CHECK(std::bit_cast<std::uint32_t>(repeated->samples[i].r) ==
              std::bit_cast<std::uint32_t>(result->samples[i].r));
    }
}

TEST_CASE("P3 elastic: knot near a clip edge uses clipped context without shifting absolute frames") {
    constexpr std::uint32_t rate = 48'000;
    constexpr std::uint64_t sourceStart = 123'000;
    constexpr std::uint64_t targetStart = 90'000;
    const auto input = tone(rate, 2ULL * rate);
    const std::uint64_t sourceEnd = sourceStart + input.size();
    const std::uint64_t targetEnd = targetStart + input.size();
    const std::array<FrameKnot, 1> knots{{
        {sourceStart + rate / 50U, targetStart + rate / 40U},
    }};
    const auto result = stretch_stereo(input, rate,
        StretchRequest{sourceStart, sourceEnd, targetStart, targetEnd, knots});
    if (!result) {
        CHECK(result.error().code == ErrorCode::unavailable);
        return;
    }
    CHECK(result->targetStartFrame == targetStart);
    CHECK(result->targetEndFrame == targetEnd);
    CHECK(result->samples.size() == input.size());
    REQUIRE(result->recipe.knots.size() == 3);
    CHECK(result->recipe.knots[1] == knots[0]);
    CHECK(result->recipe.contextFrames == rate / 2U);
}

TEST_CASE("P3 elastic: crossfade width clips to available neighboring support") {
    constexpr std::uint32_t rate = 48'000;
    constexpr std::uint64_t sourceStart = 20'000;
    constexpr std::uint64_t targetStart = 50'000;
    constexpr std::uint64_t firstSourceFrames = rate / 100U; // 480 at 48 kHz
    constexpr std::uint64_t firstTargetFrames = rate / 50U;  // 960 at 2x
    constexpr std::uint64_t secondSourceFrames = 2ULL * rate;
    constexpr std::uint64_t secondTargetFrames = rate;
    const auto input = tone(rate, firstSourceFrames + secondSourceFrames);
    const std::uint64_t sourceEnd = sourceStart + input.size();
    const std::uint64_t targetEnd = targetStart + firstTargetFrames + secondTargetFrames;
    const std::array<FrameKnot, 1> knots{{
        {sourceStart + firstSourceFrames, targetStart + firstTargetFrames},
    }};

    const auto result = stretch_stereo(input, rate,
        StretchRequest{sourceStart, sourceEnd, targetStart, targetEnd, knots});
    if (!result) {
        CHECK(result.error().code == ErrorCode::unavailable);
        return;
    }
    CHECK(result->targetStartFrame == targetStart);
    CHECK(result->targetEndFrame == targetEnd);
    CHECK(result->samples.size() == firstTargetFrames + secondTargetFrames);
    CHECK(result->recipe.crossfadeFrames == rate / 200U); // 240-frame half-width
}

TEST_CASE("P3 elastic: invalid endpoints, ratios, knots, and non-finite PCM fail explicitly") {
    const auto input = tone(48'000, 4'096);
    auto result = stretch_stereo(input, 48'000,
        StretchRequest{4, 4 + input.size() - 1, 0, input.size(), {} });
    REQUIRE_FALSE(result);
    CHECK(result.error().code == ErrorCode::invalid_argument);

    result = process(input, 48'000, input.size() / 4);
    REQUIRE_FALSE(result);
    CHECK(result.error().code == ErrorCode::invalid_argument);

    const std::array<FrameKnot, 2> unsorted{{{3'000, 2'500}, {2'000, 3'000}}};
    result = process(input, 48'000, input.size(), unsorted);
    REQUIRE_FALSE(result);
    CHECK(result.error().code == ErrorCode::invalid_argument);

    std::vector<Stereo> broken = input;
    broken[17].r = std::numeric_limits<float>::quiet_NaN();
    result = process(broken, 48'000, broken.size());
    REQUIRE_FALSE(result);
    CHECK(result.error().code == ErrorCode::invalid_argument);
}

TEST_CASE("P3 elastic: cancellation is explicit and short processor output is never padded") {
    const auto input = tone(48'000, 256);
    std::stop_source stop;
    stop.request_stop();
    const auto cancelled = process(input, 48'000, input.size(), {}, {}, stop.get_token());
    REQUIRE_FALSE(cancelled);
    CHECK(cancelled.error().code == ErrorCode::cancelled);

    // A non-identity short request either yields precisely its requested shape or
    // reports a processor/output error; the kernel never pads a short render.
    const auto shortResult = process(input, 48'000, input.size() / 2);
    if (shortResult) {
        CHECK(shortResult->samples.size() == input.size() / 2);
    } else {
        CHECK((shortResult.error().code == ErrorCode::unavailable ||
               shortResult.error().code == ErrorCode::process_failed ||
               shortResult.error().code == ErrorCode::invalid_output ||
               shortResult.error().code == ErrorCode::resource_limit));
    }
}
TEST_CASE("P3 elastic: cancellation terminates and reaps an active worker") {
    constexpr std::uint32_t rate = 48'000;
    const auto input = tone(rate, 20ULL * rate);
    std::stop_source stop;
    std::optional<ErrorCode> failure;
    std::jthread worker([&] {
        const auto result = process(input, rate, input.size() * 5 / 4, {}, {}, stop.get_token());
        if (!result) failure = result.error().code;
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    stop.request_stop();
    worker.join();
    REQUIRE(failure.has_value());
    CHECK(((*failure == ErrorCode::cancelled) || (*failure == ErrorCode::unavailable)));
    Options shortDeadline;
    shortDeadline.timeout = std::chrono::milliseconds(1);
    const auto expired = process(input, rate, input.size() * 5 / 4, {}, shortDeadline);
    REQUIRE_FALSE(expired);
    CHECK((expired.error().code == ErrorCode::deadline_exceeded ||
           expired.error().code == ErrorCode::unavailable));
}

TEST_CASE("P3 elastic: headroom restoration preserves above-full-scale float PCM") {
    constexpr std::uint32_t rate = 48'000;
    auto input = tone(rate, rate, 220.0, 440.0);
    for (Stereo& sample : input) {
        sample.l *= 8.0F;
        sample.r *= 8.0F;
    }
    const auto result = process(input, rate, input.size() * 5 / 4);
    if (!result) {
        CHECK(result.error().code == ErrorCode::unavailable);
        return;
    }
    REQUIRE(result->samples.size() == input.size() * 5 / 4);
    const auto peak = [](std::span<const Stereo> samples, bool right) {
        double value = 0.0;
        for (const Stereo sample : samples) {
            value = std::max(value, std::abs(static_cast<double>(right ? sample.r : sample.l)));
        }
        return value;
    };
    CHECK(peak(result->samples, false) > 1.5);
    CHECK(peak(result->samples, true) > 0.8);
}
