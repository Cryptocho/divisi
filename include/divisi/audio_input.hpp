#pragma once

#include <divisi/audio_cycle.hpp>

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace divisi {

/// A real PipeWire Audio/Source node. `serial` is object.serial, never a transient
/// registry id; monitor nodes and nodes without a durable serial are not enumerated.
struct AudioInputSource {
    std::string serial;
    std::string name;
    std::string description;
    std::uint32_t channel_count{};
};

/// Explicit stream request. source_serial must be a currently enumerated serial;
/// channels are zero-based source channel indices, in the desired callback-plane order.
struct AudioInputConfig {
    std::string source_serial;
    std::vector<std::uint32_t> channels;
    std::uint32_t sample_rate{48'000};
};

/// Planar F32 audio received for one PipeWire process cycle. `cycle` is stamped
/// only from SPA_IO_Position and may have an invalid position; sampleRate is the
/// negotiated stream rate in Hz independently. Pointers are borrowed only for the
/// synchronous callback. planes[i] always denotes channels[i] from AudioInputConfig,
/// regardless of PipeWire's negotiated channel-position order. A mask bit is set only
/// when the whole plane contains `frames` valid finite samples; unset planes are null.

struct AudioInputBlock {
    AudioCycle cycle{};
    const float* const* planes{};
    std::uint32_t frames{};
    std::uint32_t sampleRate{}; ///< Negotiated F32P stream rate in Hz, independent of cycle timing.
    std::uint32_t channels{};
    std::uint64_t validChannelMask{};
};

namespace detail {

/// Verifies that structurally valid SPA plane spans describe the stamped graph
/// cycle. An empty span list means no PCM span was available to compare.
[[nodiscard]] constexpr bool audio_input_frame_spans_match_cycle(
    const AudioCycle& cycle, std::span<const std::uint32_t> frameSpans) noexcept {
    if (!has_audio_cycle_flag(cycle, AudioCycleFlag::position_valid))
        return true;
    for (const std::uint32_t frames : frameSpans) {
        if (frames != cycle.duration)
            return false;
    }
    return true;
}

} // namespace detail

using AudioInputCallback = bool (*)(void* context, const AudioInputBlock& block) noexcept;

enum class AudioInputState : std::uint8_t {
    stopped,
    connecting,
    streaming,
    error,
};

struct AudioInputStats {
    AudioInputState state{AudioInputState::stopped};
    std::uint32_t sample_rate{};
    std::uint32_t last_block_frames{};
    std::uint64_t callbacks{};
    std::uint64_t frames_delivered{};
    std::uint64_t missing_buffers{};
    std::uint64_t invalid_chunks{};
    std::uint64_t invalid_samples{};
    std::uint64_t rejected_blocks{};
};

/// Explicitly-targeted native PipeWire source capture. Enumeration never opens or
/// connects an input stream. start() requires a durable source serial and selected
/// channels; it never chooses a default or substitutes a monitor node.
class AudioInput final {
public:
    AudioInput();
    ~AudioInput();

    AudioInput(const AudioInput&) = delete;
    AudioInput& operator=(const AudioInput&) = delete;
    AudioInput(AudioInput&&) = delete;
    AudioInput& operator=(AudioInput&&) = delete;

    [[nodiscard]] static std::vector<AudioInputSource> enumerate_sources();

    bool start(const AudioInputConfig& config, AudioInputCallback callback, void* context);
    void stop() noexcept;

    [[nodiscard]] AudioInputState state() const noexcept;
    [[nodiscard]] AudioInputStats stats() const noexcept;
    [[nodiscard]] std::string last_error() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace divisi
