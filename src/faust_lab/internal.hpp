#pragma once

#include <algorithm>
#include <cstdint>
#include <fcntl.h>
#include <limits>
#include <optional>
#include <signal.h>
#include <string>
#include <string_view>

namespace divisi::faust_lab_detail {

/// Maximum extra tasks for bwrap, supervisor, fixed compiler/worker children, and bounded desktop churn
/// between the per-UID task snapshot and compiler process creation.
inline constexpr std::uint64_t kFaustLabWorkerTaskReserve = 16U;
inline constexpr std::uint64_t kFaustLabDesktopChurnReserve = 256U;
inline constexpr std::uint64_t kFaustLabTaskReserve =
    kFaustLabWorkerTaskReserve + kFaustLabDesktopChurnReserve;
/// Hard ceiling keeps the per-real-UID process budget finite even with an unlimited inherited rlimit.
inline constexpr std::uint64_t kFaustLabMaxTasks = 65'536U;
inline constexpr int kFaustLabFirstSourceFd = 4;

enum class FaustLabStopReason : std::uint8_t {
    none,
    cancelled,
    timedOut,
};

[[nodiscard]] inline FaustLabStopReason stopReason(bool stopRequested,
                                                    bool deadlineReached) noexcept {
    if (stopRequested) return FaustLabStopReason::cancelled;
    if (deadlineReached) return FaustLabStopReason::timedOut;
    return FaustLabStopReason::none;
}

[[nodiscard]] inline bool trustedSupervisorOwner(std::uint64_t ownerUid,
                                                  std::uint64_t effectiveUid) noexcept {
    return ownerUid == 0U || ownerUid == effectiveUid;
}

[[nodiscard]] inline bool inaccessibleProcEntryIsForeign(std::uint64_t ownerUid,
                                                          std::uint64_t targetUid) noexcept {
    return ownerUid != targetUid;
}

[[nodiscard]] inline int duplicateSourceFdForSandbox(int fd) noexcept {
    return fd < 0 ? -1 : ::fcntl(fd, F_DUPFD_CLOEXEC, kFaustLabFirstSourceFd);
}

[[nodiscard]] inline bool ignoreSigpipe() noexcept {
    struct sigaction action{};
    action.sa_handler = SIG_IGN;
    return ::sigemptyset(&action.sa_mask) == 0 && ::sigaction(SIGPIPE, &action, nullptr) == 0;
}

[[nodiscard]] inline bool validFaustVersionToken(std::string_view version) noexcept {
    if (version.empty() || version.size() > 64U ||
        version.front() < '0' || version.front() > '9') return false;
    return std::all_of(version.begin(), version.end(), [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
               (c >= 'a' && c <= 'z') || c == '.' || c == '-' || c == '+' || c == '_';
    });
}

[[nodiscard]] inline std::optional<std::string> bubblewrapVersionFromOutput(
    std::string_view output) {
    constexpr std::string_view prefix = "bubblewrap ";
    if (output.size() > 128U || !output.starts_with(prefix)) return std::nullopt;
    output.remove_prefix(prefix.size());
    while (!output.empty() && (output.back() == '\n' || output.back() == '\r'))
        output.remove_suffix(1U);
    if (!validFaustVersionToken(output)) return std::nullopt;
    return std::string(output);
}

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
