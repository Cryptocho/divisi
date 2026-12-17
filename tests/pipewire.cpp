#include <divisi/pipewire.hpp>

#include "../src/pipewire/block_processor.hpp"
#include "../src/pipewire/timing_histogram.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <limits>
#include <utility>

TEST_CASE("PipeWire duration histogram has bounded, conservative bucket boundaries") {
    using Histogram = divisi::pipewire_detail::DurationHistogram;

    CHECK(Histogram::kBins == 14'592);
    CHECK(Histogram::bucket_index(0) == 0);
    CHECK(Histogram::bucket_upper_bound(0) == 0);
    for (const unsigned exponent : {8U, 20U, 21U, 22U, 63U}) {
        const std::uint64_t base = std::uint64_t{1} << exponent;
        const std::uint64_t step = std::uint64_t{1} << (exponent - 8U);
        const auto first = Histogram::bucket_index(base);
        CHECK(first == Histogram::kExactValueBins +
                           (exponent - 8U) * Histogram::kFractionBinsPerPowerOfTwo);
        CHECK(Histogram::bucket_index(base + step - 1U) == first);
        CHECK(Histogram::bucket_upper_bound(first) == base + step - 1U);
        if (exponent < 63U)
            CHECK(Histogram::bucket_index(base + step) == first + 1U);
    }
    const auto maximum = std::numeric_limits<std::uint64_t>::max();
    CHECK(Histogram::bucket_index(maximum) == Histogram::kBins - 1U);
    CHECK(Histogram::bucket_upper_bound(Histogram::kBins - 1U) == maximum);

    Histogram histogram;
    CHECK(histogram.snapshot().samples == 0);
    CHECK(histogram.snapshot().p99_ns == 0);
    CHECK(histogram.snapshot().p999_ns == 0);
    histogram.record(0);
    histogram.record(255);
    histogram.record(256);
    histogram.record(maximum);
    const auto snapshot = histogram.snapshot();
    CHECK(snapshot.samples == 4);
    CHECK(snapshot.max_ns == maximum);
    CHECK(snapshot.p99_ns == maximum);
    CHECK(snapshot.p999_ns == maximum);
    std::uint64_t reportSamples = 0;
    for (const auto count : snapshot.report_buckets)
        reportSamples += count;
    CHECK(reportSamples == snapshot.samples);
    CHECK(snapshot.report_buckets[Histogram::kReportBuckets - 1U] == 1);

    histogram.reset();
    const auto reset = histogram.snapshot();
    CHECK(reset.samples == 0);
    CHECK(reset.max_ns == 0);
    CHECK(reset.p99_ns == 0);
    CHECK(reset.p999_ns == 0);
    CHECK(std::all_of(reset.report_buckets.begin(), reset.report_buckets.end(),
                      [](std::uint64_t count) { return count == 0; }));
    histogram.record(300);
    const auto afterReset = histogram.snapshot();
    CHECK(afterReset.samples == 1);
    CHECK(afterReset.max_ns == 300);
    CHECK(afterReset.p99_ns == 300);
    CHECK(afterReset.p999_ns == 300);
    std::uint64_t afterResetSamples = 0;
    for (const auto count : afterReset.report_buckets)
        afterResetSamples += count;
    CHECK(afterResetSamples == 1);
}

TEST_CASE("PipeWire duration histogram uses nearest-rank percentiles for small and large samples") {
    using Histogram = divisi::pipewire_detail::DurationHistogram;
    Histogram small;
    for (std::uint64_t value = 1; value <= 99; ++value)
        small.record(value * 1'000U);
    const auto smallSnapshot = small.snapshot();
    CHECK(smallSnapshot.p99_ns >= 99'000U);
    CHECK(smallSnapshot.p999_ns >= 99'000U);
    CHECK(smallSnapshot.p99_ns == smallSnapshot.max_ns);
    CHECK(smallSnapshot.p999_ns == smallSnapshot.max_ns);

    Histogram large;
    for (std::uint64_t value = 1; value <= 1'000; ++value)
        large.record(value * 1'000U);
    const auto largeSnapshot = large.snapshot();
    CHECK(largeSnapshot.samples == 1'000U);
    CHECK(largeSnapshot.p99_ns >= 990'000U);
    CHECK(largeSnapshot.p99_ns <= 990'000U + 990'000U / 256U);
    CHECK(largeSnapshot.p999_ns >= 999'000U);
    CHECK(largeSnapshot.p999_ns <= 999'000U + 999'000U / 256U);
    CHECK(largeSnapshot.max_ns == 1'000'000U);

    Histogram equalHundred;
    for (std::uint64_t index = 0; index < 100U; ++index)
        equalHundred.record(1'000'000U);
    const auto equalHundredSnapshot = equalHundred.snapshot();
    CHECK(equalHundredSnapshot.p99_ns == 1'000'000U);
    CHECK(equalHundredSnapshot.p999_ns == 1'000'000U);
    CHECK(equalHundredSnapshot.p99_ns <= equalHundredSnapshot.p999_ns);
    CHECK(equalHundredSnapshot.p999_ns <= equalHundredSnapshot.max_ns);

    Histogram equalThousand;
    for (std::uint64_t index = 0; index < 1'000U; ++index)
        equalThousand.record(1'000'000U);
    const auto equalThousandSnapshot = equalThousand.snapshot();
    CHECK(equalThousandSnapshot.p99_ns == 1'000'000U);
    CHECK(equalThousandSnapshot.p999_ns == 1'000'000U);
    CHECK(equalThousandSnapshot.p99_ns <= equalThousandSnapshot.p999_ns);
    CHECK(equalThousandSnapshot.p999_ns <= equalThousandSnapshot.max_ns);
}

TEST_CASE("PipeWire timing quantiles resolve pressure thresholds at common block budgets") {
    using Histogram = divisi::pipewire_detail::DurationHistogram;
    using divisi::pipewire_detail::block_budget_fraction_ceil_ns;
    using divisi::pipewire_detail::block_budget_fraction_floor_ns;
    CHECK(block_budget_fraction_floor_ns(128U, 48'000U, 7U, 10U) == 1'866'666U);
    CHECK(block_budget_fraction_ceil_ns(128U, 48'000U, 7U, 10U) == 1'866'667U);
    CHECK(block_budget_fraction_floor_ns(128U, 48'000U, 4U, 5U) == 2'133'333U);
    CHECK(block_budget_fraction_ceil_ns(128U, 48'000U, 3U, 5U) == 1'600'000U);

    for (const std::uint32_t frames : {64U, 128U, 256U}) {
        for (const auto& [numerator, denominator] :
             {std::pair{3U, 5U}, std::pair{4U, 5U}, std::pair{7U, 10U}}) {
            const auto thresholdFloor =
                block_budget_fraction_floor_ns(frames, 48'000U, numerator, denominator);
            const auto thresholdCeil =
                block_budget_fraction_ceil_ns(frames, 48'000U, numerator, denominator);
            REQUIRE(thresholdFloor > 20'000U);
            CHECK(thresholdCeil >= thresholdFloor);
            for (const bool above : {false, true}) {
                const std::uint64_t sample = above
                    ? thresholdCeil + 20'000U
                    : thresholdFloor - 20'000U;
                Histogram histogram;
                for (std::uint64_t index = 0; index < 989U; ++index)
                    histogram.record(sample - 1'000U + index);
                histogram.record(sample);
                for (std::uint64_t index = 1; index <= 10U; ++index)
                    histogram.record(sample + index * 1'000U);
                const auto snapshot = histogram.snapshot();
                CHECK(snapshot.samples == 1'000U);
                CHECK(snapshot.p99_ns >= sample);
                CHECK(snapshot.p99_ns <= sample + sample / 256U);
                if (numerator == 7U) {
                    const auto seventyPercentCeil =
                        block_budget_fraction_ceil_ns(frames, 48'000U, 7U, 10U);
                    CHECK((snapshot.p99_ns < seventyPercentCeil) != above);
                } else if (numerator == 4U) {
                    CHECK((snapshot.p99_ns > thresholdFloor) == above);
                } else {
                    const auto sixtyPercentCeil =
                        block_budget_fraction_ceil_ns(frames, 48'000U, 3U, 5U);
                    CHECK((snapshot.p99_ns < sixtyPercentCeil) != above);
                }
            }
        }
    }
}


namespace {

struct SyntheticSignal {
    std::atomic<std::uint64_t> callback_count{};
    std::atomic<std::uint64_t> frames_written{};
    std::atomic<std::uint64_t> invalid_rates{};
};

bool render_synthetic(void* userdata, float* left, float* right,
                      std::uint32_t frames, std::uint32_t sample_rate) noexcept {
    auto& signal = *static_cast<SyntheticSignal*>(userdata);
    for (std::uint32_t frame = 0; frame < frames; ++frame) {
        left[frame] = 0.125F;
        right[frame] = -0.125F;
    }
    if (sample_rate != 48'000)
        signal.invalid_rates.fetch_add(1, std::memory_order_relaxed);
    signal.frames_written.fetch_add(frames, std::memory_order_relaxed);
    signal.callback_count.fetch_add(1, std::memory_order_release);
    return true;
}

struct FailingSignal {
    std::atomic<std::uint32_t> callback_count{};
};

bool fail_after_warmup(void* userdata, float* left, float* right,
                       std::uint32_t frames, std::uint32_t) noexcept {
    auto& signal = *static_cast<FailingSignal*>(userdata);
    for (std::uint32_t frame = 0; frame < frames; ++frame) {
        left[frame] = 0.75F;
        right[frame] = 0.75F;
    }
    return signal.callback_count.fetch_add(1, std::memory_order_relaxed) < 8;
}

struct SingleFailure {
    std::uint32_t calls{};
};

struct TimedFailure {
    std::uint32_t calls{};
};

struct TimedSignal {
    std::uint32_t calls{};
};

bool fill_then_fail(void* userdata, float* left, float* right,
                    std::uint32_t frames, std::uint32_t) noexcept {
    auto& failure = *static_cast<SingleFailure*>(userdata);
    ++failure.calls;
    for (std::uint32_t frame = 0; frame < frames; ++frame) {
        left[frame] = 0.75F;
        right[frame] = -0.75F;
    }
    return false;
}

bool timed_fill_then_fail(void* userdata, float* left, float* right,
                          std::uint32_t frames, std::uint32_t,
                          const divisi::AudioCycle&) noexcept {
    auto& failure = *static_cast<TimedFailure*>(userdata);
    ++failure.calls;
    for (std::uint32_t frame = 0; frame < frames; ++frame) {
        left[frame] = 0.75F;
        right[frame] = -0.75F;
    }
    return false;
}

bool render_timed_synthetic(void* userdata, float* left, float* right,
                            std::uint32_t frames, std::uint32_t,
                            const divisi::AudioCycle&) noexcept {
    auto& signal = *static_cast<TimedSignal*>(userdata);
    ++signal.calls;
    for (std::uint32_t frame = 0; frame < frames; ++frame) {
        left[frame] = 0.125F;
        right[frame] = -0.125F;
    }
    return true;
}

bool wait_for_callbacks(const divisi::PipeWireOutput& output,
                        std::uint64_t target,
                        std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (output.stats().callbacks >= target)
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return output.stats().callbacks >= target;
}

bool wait_for_state(const divisi::PipeWireOutput& output,
                    divisi::PipeWireState expected,
                    std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (output.state() == expected)
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return output.state() == expected;
}

} // namespace

TEST_CASE("PipeWire block helper: nonzero warmup then zero on failure and later blocks") {
    constexpr std::uint32_t frames = 8;
    std::array<float, frames> left{};
    std::array<float, frames> right{};
    std::atomic<bool> callback_failed{};
    SyntheticSignal warmup;

    auto result = divisi::pipewire_detail::render_client_block(
        render_synthetic, &warmup, left.data(), right.data(), frames, 48'000, callback_failed);
    REQUIRE(result == divisi::pipewire_detail::ClientBlockResult::rendered);
    CHECK(std::all_of(left.begin(), left.end(), [](float sample) { return sample == 0.125F; }));
    CHECK(std::all_of(right.begin(), right.end(), [](float sample) { return sample == -0.125F; }));
    CHECK(warmup.callback_count.load(std::memory_order_relaxed) == 1);
    CHECK(callback_failed.load(std::memory_order_relaxed) == false);

    left.fill(0.5F);
    right.fill(0.5F);
    SingleFailure failure;
    result = divisi::pipewire_detail::render_client_block(
        fill_then_fail, &failure, left.data(), right.data(), frames, 48'000, callback_failed);
    CHECK(result == divisi::pipewire_detail::ClientBlockResult::callback_failed);
    CHECK(failure.calls == 1);
    CHECK(callback_failed.load(std::memory_order_relaxed));
    CHECK(std::all_of(left.begin(), left.end(), [](float sample) { return sample == 0.0F; }));
    CHECK(std::all_of(right.begin(), right.end(), [](float sample) { return sample == 0.0F; }));

    left.fill(0.5F);
    right.fill(0.5F);
    result = divisi::pipewire_detail::render_client_block(
        fill_then_fail, &failure, left.data(), right.data(), frames, 48'000, callback_failed);
    CHECK(result == divisi::pipewire_detail::ClientBlockResult::already_failed);
    CHECK(failure.calls == 1);
    CHECK(std::all_of(left.begin(), left.end(), [](float sample) { return sample == 0.0F; }));
    CHECK(std::all_of(right.begin(), right.end(), [](float sample) { return sample == 0.0F; }));
}

TEST_CASE("PipeWire timed block helper: missing negotiated rate is transient silence") {
    constexpr std::uint32_t frames = 8;
    std::array<float, frames> left{};
    std::array<float, frames> right{};
    std::atomic<bool> callback_failed{};
    TimedFailure failure;
    const divisi::AudioCycle cycle{};

    left.fill(0.5F);
    right.fill(0.5F);
    auto result = divisi::pipewire_detail::render_timed_client_block(
        timed_fill_then_fail, &failure, left.data(), right.data(), frames, 0,
        cycle, callback_failed);
    CHECK(result == divisi::pipewire_detail::ClientBlockResult::transient_silence);
    CHECK(failure.calls == 0);
    CHECK_FALSE(callback_failed.load(std::memory_order_relaxed));
    CHECK(std::all_of(left.begin(), left.end(), [](float sample) { return sample == 0.0F; }));
    CHECK(std::all_of(right.begin(), right.end(), [](float sample) { return sample == 0.0F; }));

    TimedSignal warmup;
    left.fill(0.5F);
    right.fill(0.5F);
    result = divisi::pipewire_detail::render_timed_client_block(
        render_timed_synthetic, &warmup, left.data(), right.data(), frames, 48'000,
        cycle, callback_failed);
    CHECK(result == divisi::pipewire_detail::ClientBlockResult::rendered);
    CHECK(warmup.calls == 1);
    CHECK_FALSE(callback_failed.load(std::memory_order_relaxed));
    CHECK(std::all_of(left.begin(), left.end(), [](float sample) { return sample == 0.125F; }));
    CHECK(std::all_of(right.begin(), right.end(), [](float sample) { return sample == -0.125F; }));

    left.fill(0.5F);
    right.fill(0.5F);
    result = divisi::pipewire_detail::render_timed_client_block(
        timed_fill_then_fail, &failure, left.data(), right.data(), frames, 48'000,
        cycle, callback_failed);
    CHECK(result == divisi::pipewire_detail::ClientBlockResult::callback_failed);
    CHECK(failure.calls == 1);
    CHECK(callback_failed.load(std::memory_order_relaxed));
    CHECK(std::all_of(left.begin(), left.end(), [](float sample) { return sample == 0.0F; }));
    CHECK(std::all_of(right.begin(), right.end(), [](float sample) { return sample == 0.0F; }));

    result = divisi::pipewire_detail::render_timed_client_block(
        timed_fill_then_fail, &failure, left.data(), right.data(), frames, 48'000,
        cycle, callback_failed);
    CHECK(result == divisi::pipewire_detail::ClientBlockResult::already_failed);
    CHECK(failure.calls == 1);
}

TEST_CASE("PipeWire: private null sink runs a synthetic planar callback and reports live stats") {
    const char* private_server = std::getenv("DIVISI_PRIVATE_PIPEWIRE");
    REQUIRE(private_server != nullptr);
    REQUIRE(std::strcmp(private_server, "1") == 0);
    const auto devices = divisi::PipeWireOutput::enumerate_devices();
    const auto sink = std::find_if(devices.begin(), devices.end(), [](const auto& device) {
        return device.name == "divisi-test-sink";
    });
    REQUIRE(sink != devices.end());

    SyntheticSignal signal;
    divisi::PipeWireOutput output;
    const divisi::PipeWireConfig config{
        .device_id = sink->name,
        .sample_rate = 48'000,
        .quantum = 128,
    };
    REQUIRE_MESSAGE(output.start(config, render_synthetic, &signal), output.last_error());
    CHECK(output.state() == divisi::PipeWireState::streaming);
    REQUIRE(wait_for_callbacks(output, 8, std::chrono::seconds(3)));

    output.reset_stats();
    REQUIRE(wait_for_callbacks(output, 64, std::chrono::seconds(3)));
    const auto stats = output.stats();
    CHECK(stats.state == divisi::PipeWireState::streaming);
    CHECK(stats.sample_rate == 48'000);
    CHECK(stats.quantum > 0);
    CHECK(stats.last_block_frames == stats.quantum);
    CHECK(stats.callbacks >= 64);
    CHECK(stats.frames_processed >= stats.callbacks);
    CHECK(stats.last_callback_ns > 0);
    CHECK(stats.max_callback_ns >= stats.last_callback_ns);
    CHECK(stats.p99_callback_ns > 0);
    CHECK(stats.p999_callback_ns >= stats.p99_callback_ns);
    std::uint64_t histogramSamples = 0;
    for (const auto count : stats.callback_duration_buckets)
        histogramSamples += count;
    CHECK(histogramSamples <= stats.callbacks);
    CHECK(stats.unavailable_buffers == 0);
    CHECK(signal.callback_count.load(std::memory_order_acquire) >= stats.callbacks + 8);
    CHECK(signal.frames_written.load(std::memory_order_relaxed) >= stats.frames_processed);
    CHECK(signal.invalid_rates.load(std::memory_order_relaxed) == 0);
    CHECK(stats.callback_overruns <= stats.xruns);
    output.stop();
    CHECK(output.state() == divisi::PipeWireState::stopped);
}

TEST_CASE("PipeWire: private callback failure reports error state") {
    const char* private_server = std::getenv("DIVISI_PRIVATE_PIPEWIRE");
    REQUIRE(private_server != nullptr);
    REQUIRE(std::strcmp(private_server, "1") == 0);
    const auto devices = divisi::PipeWireOutput::enumerate_devices();
    const auto sink = std::find_if(devices.begin(), devices.end(), [](const auto& device) {
        return device.name == "divisi-test-sink";
    });
    REQUIRE(sink != devices.end());

    FailingSignal signal;
    divisi::PipeWireOutput output;
    const divisi::PipeWireConfig config{
        .device_id = sink->name,
        .sample_rate = 48'000,
        .quantum = 128,
    };
    REQUIRE_MESSAGE(output.start(config, fail_after_warmup, &signal), output.last_error());
    REQUIRE(wait_for_state(output, divisi::PipeWireState::error, std::chrono::seconds(3)));
    CHECK(output.last_error() == "PipeWire process callback reported failure");
    CHECK(output.stats().callbacks == 9);
    CHECK(output.stats().xruns >= 1);
    output.stop();
}
