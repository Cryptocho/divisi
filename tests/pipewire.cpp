#include <divisi/pipewire.hpp>

#include "../src/pipewire/block_processor.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <thread>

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
