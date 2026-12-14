#pragma once

#include <cstdint>

namespace divisi {

enum class AudioCycleFlag : std::uint32_t {
    position_valid = 1U << 0,
    discontinuity = 1U << 1,
    sample_rate_changed = 1U << 2,
    quantum_changed = 1U << 3,
};

/// Graph-clock stamp for one half-open audio cycle. `position` and `duration` are
/// graph sample frames, not nanoseconds. `rateNum/rateDen` is graph samples/second.
/// SPA_IO_Position is the only authority for a valid position; a missing/invalid
/// position leaves position and duration unusable and clears position_valid.
struct AudioCycle {
    std::uint32_t clockId{};
    std::uint64_t position{};
    std::uint64_t duration{};
    std::uint32_t rateNum{};
    std::uint32_t rateDen{};
    std::int64_t delayFrames{};
    std::uint32_t flags{};
};

[[nodiscard]] constexpr bool has_audio_cycle_flag(const AudioCycle& cycle,
                                                    AudioCycleFlag flag) noexcept {
    return (cycle.flags & static_cast<std::uint32_t>(flag)) != 0;
}

} // namespace divisi
