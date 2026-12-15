#pragma once

#include "divisi/plugin_host.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace divisi::plugin_host::detail {

inline constexpr std::uint32_t kSharedMagic = 0x44565031U; // DVP1
inline constexpr std::uint16_t kProtocolVersion = 1;
inline constexpr std::size_t kMaximumQuantumFrames = 256;
inline constexpr std::size_t kSlotCount = 8;
inline constexpr std::uint32_t kSlotFree = 0;
inline constexpr std::uint32_t kSlotReady = 1;
inline constexpr std::uint32_t kSlotDone = 2;
inline constexpr std::uint64_t kApprovalSeal = 0x44564953494f4c31ULL;

struct FixedIdentity {
    std::array<char, StateSnapshot::kIdentityBytes> id{};
    std::array<char, StateSnapshot::kVersionBytes> version{};
    std::array<char, StateSnapshot::kStateSchemaBytes> state_schema{};
};

struct alignas(64) AudioSlot {
    std::atomic<std::uint32_t> state{kSlotFree};
    std::uint32_t event_count{};
    std::array<ControlEvent, kMaximumControlEvents> events{};
    std::uint64_t epoch{};
    std::uint64_t sequence{};
    std::uint32_t frame_count{};
    // Interleaved stereo input and output, fixed at the largest supported quantum.
    std::array<float, kMaximumQuantumFrames * 2> input{};
    std::array<float, kMaximumQuantumFrames * 2> output{};
};

struct alignas(64) SharedRegion {
    std::uint32_t magic{kSharedMagic};
    std::uint16_t protocol_version{kProtocolVersion};
    std::uint16_t reserved{};
    std::atomic<std::uint64_t> heartbeat_ns{};
    std::atomic<std::uint64_t> last_completed_sequence{};
    std::atomic<std::uint32_t> plugin_latency_frames{};
    std::atomic<std::uint32_t> worker_error{};
    std::array<AudioSlot, kSlotCount> slots{};
};

enum class ControlType : std::uint16_t { scan = 1, initialize, snapshot, restore, shutdown, reply };

enum class WorkerStatus : std::uint16_t { ok = 0, rejected, malformed, unsupported, internal_error };

struct ControlPacket {
    std::uint32_t magic{kSharedMagic};
    std::uint16_t protocol_version{kProtocolVersion};
    ControlType type{ControlType::reply};
    WorkerStatus status{WorkerStatus::ok};
    std::uint16_t reserved{};
    std::uint64_t epoch{};
    std::uint64_t request_id{};
    std::uint64_t approval_seal{};
    FixedIdentity identity{};
    std::uint8_t scan_fault{};
    std::uint8_t worker_fault{};
    std::uint16_t padding{};
    std::uint64_t fault_after_sequence{};
    float initial_gain{1.0F};
    std::uint32_t initial_delay_frames{};
    std::uint32_t request_deadline_ms{250};
    std::uint32_t quantum_frames{kDefaultQuantumFrames};
    StateSnapshot state{};
};

static_assert(std::atomic<std::uint32_t>::is_always_lock_free);
static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
static_assert(std::is_trivially_copyable_v<ControlPacket>);
static_assert(std::is_trivially_copyable_v<StateSnapshot>);

[[nodiscard]] std::uint64_t monotonic_ns() noexcept;
[[nodiscard]] std::uint64_t snapshot_checksum(const StateSnapshot& state) noexcept;
[[nodiscard]] bool validate_snapshot(const StateSnapshot& state) noexcept;
[[nodiscard]] bool exact_identity(const FixedIdentity& identity) noexcept;
[[nodiscard]] FixedIdentity make_fixed_identity(const Identity& identity) noexcept;
[[nodiscard]] Identity make_public_identity(const FixedIdentity& identity);
[[nodiscard]] std::uint64_t grant_seal(const FixedIdentity& identity) noexcept;
[[nodiscard]] int run_worker(int control_fd, int shared_fd, int parent_pidfd, bool scan_mode) noexcept;

} // namespace divisi::plugin_host::detail
