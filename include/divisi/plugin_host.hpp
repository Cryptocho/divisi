#pragma once

// M4 preflight only: this API launches one fixed, bundled synthetic worker.
// It does not discover or load a plugin format, library, script, or user path.
// Construction and all authority/lifecycle operations are non-real-time. No
// project loader invokes scan() or create_instance() implicitly.

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace divisi::plugin_host {

inline constexpr std::uint32_t kDefaultQuantumFrames = 128;
inline constexpr std::uint32_t kMaximumQuantumFrames = 256;
inline constexpr std::uint32_t kPipelineQuanta = 2;
inline constexpr std::uint32_t kPipelineLatencyFrames =
    kDefaultQuantumFrames * kPipelineQuanta;
inline constexpr std::uint32_t kMaximumPluginLatencyFrames = 2048;
inline constexpr std::size_t kMaximumControlEvents = 16;
inline constexpr std::size_t kMaximumLiveInstances = 32;
inline constexpr std::size_t kMaximumDelayFrames = 512;

inline constexpr std::string_view kSyntheticIdentity = "org.divisi.synthetic.stereo-gain";
inline constexpr std::string_view kSyntheticVersion = "1.0.0-test";
inline constexpr std::string_view kSyntheticStateSchema = "synthetic-gain-state-v1";

struct Identity {
    std::string id;
    std::string version;
    std::string state_schema;
};

enum class Error : std::uint8_t {
    ok,
    invalid_argument,
    unapproved_identity,
    scan_required,
    worker_missing,
    worker_start_failed,
    worker_crashed,
    timed_out,
    protocol_mismatch,
    state_rejected,
    worker_failed,
    queue_full,
    stale_response,
    non_finite_output,
    unavailable,
};

enum class ScanFault : std::uint8_t { none, crash, hang };
enum class WorkerFault : std::uint8_t {
    none,
    crash_during_process,
    hang_during_process,
    non_finite_output,
    report_dynamic_latency,
    malformed_audio_response,
};

enum class ScanFailureCode : std::uint8_t {
    worker_missing,
    worker_start_failed,
    worker_crashed,
    timed_out,
    protocol_mismatch,
    identity_mismatch,
};

struct ScanFailure {
    ScanFailureCode code{};
    std::string detail;
};

struct ScanReport {
    bool worker_available{};
    bool scan_succeeded{};
    bool retryable{};
    std::uint64_t generation{};
    std::int64_t worker_pid{-1};
    Identity candidate;
    std::vector<ScanFailure> failures;
};

// A scan result is discovery only. This token is minted only by the explicit
// grant_scanned_identity() action on the host and is bound to that exact result.
class IdentityApproval final {
public:
    IdentityApproval() = default;
    [[nodiscard]] bool valid() const noexcept { return seal_ != 0; }

private:
    explicit IdentityApproval(const Identity& identity, std::uint64_t seal, std::uint64_t generation);
    Identity approved_identity_;
    std::uint64_t seal_{};
    std::uint64_t scan_generation_{};
    friend class PluginHost;
};

enum class EventType : std::uint8_t { set_gain, set_delay_frames };
struct ControlEvent {
    std::uint16_t frame_offset{};
    EventType type{};
    float value{};
};

struct RuntimeOptions {
    std::uint32_t quantum_frames{kDefaultQuantumFrames}; // exactly 64, 128, or 256
    float initial_gain{1.0F};
    std::uint32_t initial_delay_frames{};
    WorkerFault test_fault{WorkerFault::none};
    std::uint64_t fault_after_sequence{4};
    std::chrono::milliseconds request_deadline{250};
};

// Fixed-size, checksummed state for this synthetic fixture only. A state is
// accepted only for the exact identity/version/schema and bounded state values.
struct StateSnapshot {
    static constexpr std::uint32_t kMagic = 0x44565331U; // DVS1
    static constexpr std::uint16_t kSchemaVersion = 1;
    static constexpr std::size_t kIdentityBytes = 64;
    static constexpr std::size_t kVersionBytes = 24;
    static constexpr std::size_t kStateSchemaBytes = 40;
    static constexpr std::size_t kDelayStorageFrames = kMaximumDelayFrames;

    std::uint32_t magic{kMagic};
    std::uint16_t schema_version{kSchemaVersion};
    std::uint16_t reserved{};
    std::array<char, kIdentityBytes> identity{};
    std::array<char, kVersionBytes> version{};
    std::array<char, kStateSchemaBytes> state_schema{};
    float gain{1.0F};
    std::uint32_t delay_frames{};
    std::uint32_t delay_cursor{};
    std::array<float, kDelayStorageFrames * 2> delay_memory{};
    std::uint64_t checksum{};
};

struct SnapshotResult {
    Error error{Error::unavailable};
    StateSnapshot state{};
};

struct ProcessResult {
    Error error{Error::ok};
    std::uint64_t epoch{};
    std::uint64_t input_sequence{};
    std::uint64_t output_sequence{};
    std::uint32_t latency_frames{kPipelineLatencyFrames};
    bool latency_changed{};
    bool wet_output{};
};

class Instance final {
public:
    ~Instance();
    Instance(Instance&&) noexcept;
    Instance& operator=(Instance&&) noexcept;
    Instance(const Instance&) = delete;
    Instance& operator=(const Instance&) = delete;

    // Exactly the configured 64/128/256-frame quantum per call. This method
    // is callback-safe: fixed preallocated memory and lock-free atomics only;
    // no syscalls, waits, locks, allocation, freeing, formatting, or exceptions.
    // During a non-RT lifecycle gate it returns unavailable and zero output.
    // Concurrent callers are rejected with unavailable and bounded silence.
    [[nodiscard]] ProcessResult process(
        std::span<const float> input_left,
        std::span<const float> input_right,
        std::span<float> output_left,
        std::span<float> output_right,
        std::span<const ControlEvent> events = {}) noexcept;

    // Control and lifecycle calls are non-real-time and have finite deadlines.
    // The object must outlive all process() calls; restart/restore retire and
    // drain admitted callbacks before replacing any shared mapping or epoch.
    [[nodiscard]] SnapshotResult snapshot(
        std::chrono::milliseconds deadline = std::chrono::milliseconds{250});
    [[nodiscard]] Error restore(
        const StateSnapshot& state,
        std::chrono::milliseconds deadline = std::chrono::milliseconds{250});
    [[nodiscard]] Error restart();
    [[nodiscard]] bool running() const noexcept;
    [[nodiscard]] std::uint64_t epoch() const noexcept;
    [[nodiscard]] std::uint32_t quantum_frames() const noexcept;
    [[nodiscard]] std::int64_t worker_pid() const noexcept;
    [[nodiscard]] std::uint32_t reported_latency_frames() const noexcept;

private:
    struct Impl;
    explicit Instance(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
    friend class PluginHost;
};

struct InstanceResult {
    Error error{Error::unavailable};
    bool worker_started{};
    std::int64_t worker_pid{-1};
    std::unique_ptr<Instance> instance;
};

class PluginHost final {
public:
    PluginHost();
    ~PluginHost();
    PluginHost(PluginHost&&) noexcept;
    PluginHost& operator=(PluginHost&&) noexcept;
    PluginHost(const PluginHost&) = delete;
    PluginHost& operator=(const PluginHost&) = delete;

    // Each call is one explicit scan attempt in a separate worker process.
    // Failures are returned structurally; retry is always caller-initiated.
    [[nodiscard]] ScanReport scan(
        ScanFault fault = ScanFault::none,
        std::chrono::milliseconds deadline = std::chrono::milliseconds{250});

    // Explicit trust grant: identity must exactly match this host's latest
    // successful scan result. Discovery itself is never authorization.
    [[nodiscard]] IdentityApproval grant_scanned_identity(
        const ScanReport& report, const Identity& explicitly_reviewed_identity) const;

    // Identity is repeated at launch so the fixed worker independently checks
    // id/version/state schema and the grant seal before initialization.
    [[nodiscard]] InstanceResult create_instance(
        const IdentityApproval& approval,
        const Identity& requested_identity,
        const RuntimeOptions& options = {});

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace divisi::plugin_host
