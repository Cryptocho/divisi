#pragma once

#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>

namespace divisi::faust_lab_detail {

/// Maximum extra concurrent Linux tasks needed by bwrap, the supervisor, and fixed compiler/worker children.
inline constexpr std::uint64_t kFaustLabTaskReserve = 16U;
/// Hard ceiling keeps the per-real-UID process budget finite even with an unlimited inherited rlimit.
inline constexpr std::uint64_t kFaustLabMaxTasks = 4096U;

/// Returns a finite RLIMIT_NPROC value accounting for existing tasks and inherited soft/hard limits.
/// This never raises either inherited limit; nullopt means safe launch capacity is unavailable.
[[nodiscard]] inline std::optional<std::uint64_t> nprocLimitForTaskCount(
    std::uint64_t existingTasks,
    std::uint64_t inheritedSoft,
    std::uint64_t inheritedHard,
    std::uint64_t reserve = kFaustLabTaskReserve,
    std::uint64_t hardCap = kFaustLabMaxTasks) noexcept {
    if (reserve == 0U || hardCap == 0U ||
        existingTasks > std::numeric_limits<std::uint64_t>::max() - reserve) {
        return std::nullopt;
    }
    const std::uint64_t requested = existingTasks + reserve;
    const std::uint64_t limit = std::min({inheritedSoft, inheritedHard, hardCap});
    if (requested > limit || requested <= existingTasks) return std::nullopt;
    return requested;
}

} // namespace divisi::faust_lab_detail
