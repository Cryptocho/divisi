#pragma once

#include <array>
#include <divisi/audio_cycle.hpp>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace divisi {

/// A PipeWire playback node suitable for the adapter's stereo output stream.
struct PipeWireDevice {
    std::string id;          ///< PipeWire object.serial selector when available.
    std::string name;        ///< Stable node.name, also accepted as a target selector.
    std::string description; ///< Human-readable description, if supplied by the node.
};

enum class PipeWireState : std::uint8_t {
    stopped,
    connecting,
    streaming,
    error,
};

/// Requested stream settings. A zero quantum leaves the server's current quantum in control.
struct PipeWireConfig {
    std::string device_id; ///< PipeWireDevice.id or .name; empty selects the default playback target.
    std::uint32_t sample_rate{48'000};
    std::uint32_t quantum{128};
};

/// Called once per PipeWire playback block with preallocated planar float32 output.
/// The callback must fill both planes, perform bounded work, and must not allocate,
/// block, perform I/O, or allow exceptions to cross the callback boundary.
/// Return false to report a processing failure; the adapter outputs silence thereafter.
using PipeWireProcessCallback = bool (*)(void* context,
                                          float* left,
                                          float* right,
                                          std::uint32_t frames,
                                          std::uint32_t sample_rate) noexcept;
/// Timed counterpart to PipeWireProcessCallback. `sample_rate` is the negotiated
/// playback format rate in Hz and remains available if graph timing is invalid.
/// The cycle is copied from SPA_IO_Position; position_valid is clear whenever the
/// graph origin is unavailable or cannot be validated for this output block. Before
/// the format rate is negotiated, the adapter emits silence without invoking it.
using PipeWireTimedProcessCallback = bool (*)(void* context,
                                              float* left,
                                              float* right,
                                              std::uint32_t frames,
                                              std::uint32_t sample_rate,
                                              const AudioCycle& cycle) noexcept;


/// Lock-free counters and timing snapshot. Durations are wall time measured around the
/// client's process callback. xruns counts local buffer misses, callback failures and
/// callbacks that exceeded their block budget. pipewire_xruns counts PipeWire-reported
/// XRUN_RECOVER cycles separately. Percentiles use nearest-rank semantics (ceil(p*n))
/// and conservative upper bounds from a fixed histogram: exact through 255 ns, then
/// 256 buckets per power of two with error no greater than 1/256 of the true rank
/// value. When the nearest rank is the last sample (as p99 is below 100 samples and
/// p99.9 below 1,000), the returned quantile is the exact observed maximum.
/// Both estimates are capped at max_callback_ns and maintain p99 <= p99.9 <= max.
/// Live statistics are not transactionally aligned: a callback may race a read.
/// If reset_stats() overlaps a histogram snapshot, that query returns an empty timing
/// distribution rather than mixing pre-reset and post-reset generations.
/// max_callback_ns remains the exact observed maximum. reset_stats() clears this
/// measurement baseline without stopping playback.
struct PipeWireStats {
    PipeWireState state{PipeWireState::stopped};
    std::uint32_t sample_rate{};
    std::uint32_t quantum{};
    std::uint32_t last_block_frames{};
    std::uint64_t callbacks{};
    std::uint64_t frames_processed{};
    std::uint64_t xruns{};
    std::uint64_t callback_overruns{};
    std::uint64_t pipewire_xruns{};
    std::uint64_t unavailable_buffers{};
    std::uint64_t last_callback_ns{};
    std::uint64_t max_callback_ns{};
    std::uint64_t p99_callback_ns{};
    std::uint64_t p999_callback_ns{};
    std::int64_t device_delay_frames{};
    static constexpr std::uint64_t callback_duration_bucket_width_ns = 32'000;
    static constexpr std::size_t callback_duration_range_buckets = 256;
    static constexpr std::size_t callback_duration_bucket_count =
        callback_duration_range_buckets + 1;
    /// Fixed-size bounded QA distribution. Slots 0..255 cover successive 32 us
    /// intervals below 8.192 ms; slot 256 covers the overflow. Each sample is
    /// assigned by its fine histogram bucket's conservative upper bound.
    std::array<std::uint64_t, callback_duration_bucket_count> callback_duration_buckets{};
};

/// Native PipeWire stereo planar-float playback adapter; owns no engine state.
/// All PipeWire types are hidden from this public header. This is intentionally audio-only;
/// future MIDI input should use a separate adapter without changing this callback ABI.
class PipeWireOutput final {
public:
    PipeWireOutput();
    ~PipeWireOutput();

    PipeWireOutput(const PipeWireOutput&) = delete;
    PipeWireOutput& operator=(const PipeWireOutput&) = delete;
    PipeWireOutput(PipeWireOutput&&) = delete;
    PipeWireOutput& operator=(PipeWireOutput&&) = delete;

    /// Start the stream. False indicates an initialization/connection failure;
    /// inspect last_error() for a control-thread diagnostic.
    bool start(const PipeWireConfig& config,
               PipeWireProcessCallback callback,
               void* context);
    /// Start with graph-clock metadata. The callback retains the same real-time
    /// restrictions as start(); invalid graph timing is reported in cycle.flags.
    bool start_timed(const PipeWireConfig& config,
                     PipeWireTimedProcessCallback callback,
                     void* context);

    void stop() noexcept;

    /// Reset performance and xrun counters while leaving the stream running.
    /// Intended to establish the measurement baseline after warmup.
    void reset_stats() noexcept;

    [[nodiscard]] PipeWireState state() const noexcept;
    [[nodiscard]] PipeWireStats stats() const noexcept;
    [[nodiscard]] std::string last_error() const;

    /// Enumerate playback-capable PipeWire nodes on the current PipeWire remote.
    /// Requires a running PipeWire server; this is a control-thread operation.
    [[nodiscard]] static std::vector<PipeWireDevice> enumerate_devices();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace divisi
