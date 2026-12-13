#include "playback.hpp"

#include <divisi/pipewire.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <thread>

namespace divisi::cli {
namespace {

static_assert(std::atomic<int>::is_always_lock_free);
static_assert(std::atomic<std::uint32_t>::is_always_lock_free);
static_assert(std::atomic<bool>::is_always_lock_free);
std::atomic<int> stopSignal{};

void request_stop(int signal) noexcept {
    stopSignal.store(signal, std::memory_order_relaxed);
}

class StopHandlers {
public:
    StopHandlers() {
        stopSignal.store(0, std::memory_order_relaxed);
        interrupt_ = std::signal(SIGINT, request_stop);
        if (interrupt_ == SIG_ERR) throw std::runtime_error("could not register SIGINT handler");
        terminate_ = std::signal(SIGTERM, request_stop);
        if (terminate_ == SIG_ERR) {
            std::signal(SIGINT, interrupt_);
            throw std::runtime_error("could not register SIGTERM handler");
        }
    }
    ~StopHandlers() {
        std::signal(SIGTERM, terminate_);
        std::signal(SIGINT, interrupt_);
    }
    StopHandlers(const StopHandlers&) = delete;
    StopHandlers& operator=(const StopHandlers&) = delete;

private:
    using Handler = void (*)(int);
    Handler interrupt_{};
    Handler terminate_{};
};

struct PlaybackContext {
    const PlaybackSource& source;
    const bool looping;
    std::uint64_t remaining;
    std::atomic<std::uint32_t> unexpectedRate{};
    std::atomic<bool> wrongRate{};
    std::atomic<bool> finished{};
};

bool process_block(void* opaque, float* left, float* right, std::uint32_t frames,
                   std::uint32_t rate) noexcept {
    auto& playback = *static_cast<PlaybackContext*>(opaque);
    if (rate != playback.source.sampleRate) {
        playback.unexpectedRate.store(rate, std::memory_order_relaxed);
        playback.wrongRate.store(true, std::memory_order_release);
        return false;
    }
    if (frames == 0) return true;
    const auto wanted = playback.looping ? frames : static_cast<std::uint32_t>(
        std::min<std::uint64_t>(playback.remaining, frames));
    std::uint32_t offset = 0;
    while (offset < wanted) {
        const auto count = std::min(playback.source.maxBlockFrames, wanted - offset);
        if (!playback.source.render(playback.source.context, left + offset, right + offset, count)) {
            return false;
        }
        offset += count;
    }
    std::fill(left + wanted, left + frames, 0.0F);
    std::fill(right + wanted, right + frames, 0.0F);
    if (!playback.looping && playback.remaining > 0) {
        playback.remaining -= wanted;
        if (playback.remaining == 0) playback.finished.store(true, std::memory_order_release);
    }
    return true;
}

std::runtime_error stream_error(const PipeWireOutput& output, std::string_view fallback) {
    const auto detail = output.last_error();
    return std::runtime_error(detail.empty() ? std::string(fallback) : "PipeWire: " + detail);
}

} // namespace

int play_on_pipewire(const Options& options, const PlaybackSource& source) {
    using Clock = std::chrono::steady_clock;
    using namespace std::chrono_literals;
    if (source.render == nullptr || source.sampleRate == 0 || source.maxBlockFrames == 0 ||
        source.frameCount == 0) {
        throw std::invalid_argument("invalid prepared playback source");
    }
    const StopHandlers handlers;
    PlaybackContext playback{source, options.loop, source.frameCount};
    PipeWireOutput output;
    PipeWireConfig config;
    config.sample_rate = source.sampleRate;
    if (options.quantum) config.quantum = *options.quantum;
    if (options.device) config.device_id = *options.device;
    if (!output.start(config, process_block, &playback)) {
        throw stream_error(output, "could not start the PipeWire stream");
    }

    auto lastActivity = Clock::now();
    std::uint64_t lastCallbacks = 0;
    std::optional<Clock::time_point> stopAfter;
    PipeWireStats stats;
    while (stopSignal.load(std::memory_order_relaxed) == 0) {
        const auto now = Clock::now();
        stats = output.stats();
        if (playback.wrongRate.load(std::memory_order_acquire)) {
            throw std::runtime_error("PipeWire negotiated " +
                std::to_string(playback.unexpectedRate.load(std::memory_order_relaxed)) +
                " Hz; the project requires " + std::to_string(source.sampleRate) + " Hz");
        }
        if (stats.state == PipeWireState::error || stats.state == PipeWireState::stopped) {
            throw stream_error(output, "PipeWire stream stopped unexpectedly");
        }
        if (stats.callbacks != lastCallbacks) {
            lastActivity = now;
            lastCallbacks = stats.callbacks;
        }
        if (playback.finished.load(std::memory_order_acquire)) {
            if (!stopAfter) {
                // Already-submitted audio needs time to leave downstream buffers.
                // A server that doesn't report delay still gets one final period.
                const auto delay = std::clamp<std::int64_t>(
                    stats.device_delay_frames, 0, std::int64_t(source.sampleRate) * 2);
                const auto period = std::max({stats.last_block_frames, stats.quantum, config.quantum});
                const auto drain = std::chrono::duration<double>(double(delay + period) / source.sampleRate);
                stopAfter = now + std::chrono::ceil<Clock::duration>(drain);
            }
            if (now >= *stopAfter) break;
        } else if (now - lastActivity >= 5s) {
            throw std::runtime_error("no PipeWire playback callbacks for 5 seconds; check the selected device");
        }
        std::this_thread::sleep_for(5ms);
    }
    output.stop();
    if (const int signal = stopSignal.load(std::memory_order_relaxed); signal != 0) {
        std::cerr << "Playback interrupted\n";
        return 128 + signal;
    }
    std::cout << "Played " << source.frameCount << " frames at " << source.sampleRate << " Hz"
              << " (callbacks=" << stats.callbacks << ", quantum=" << stats.quantum
              << ", xruns=" << stats.xruns << ", pipewire_xruns=" << stats.pipewire_xruns
              << ", callback_ns_p99=" << stats.p99_callback_ns
              << ", callback_ns_p999=" << stats.p999_callback_ns
              << ", callback_ns_max=" << stats.max_callback_ns << ")\n";
    return 0;
}

void list_pipewire_devices() {
    auto devices = PipeWireOutput::enumerate_devices();
    std::ranges::sort(devices, [](const PipeWireDevice& left, const PipeWireDevice& right) {
        return left.name < right.name || (left.name == right.name && left.id < right.id);
    });
    if (devices.empty()) {
        throw std::runtime_error("no playback devices found; check the current PipeWire remote and audio devices");
    }
    for (const auto& device : devices) {
        std::cout << device.id << '\t' << device.name;
        if (!device.description.empty()) std::cout << '\t' << device.description;
        std::cout << '\n';
    }
}

} // namespace divisi::cli
