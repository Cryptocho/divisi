#include "protocol.hpp"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <thread>
#include <time.h>
#include <type_traits>
#include <chrono>
#include <limits>
#include <poll.h>
#include <signal.h>
#include <sys/prctl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/socket.h>

namespace divisi::plugin_host::detail {
namespace {

constexpr std::size_t kControlBytes = sizeof(ControlPacket);
constexpr float kGainMin = 0.0F;
constexpr float kGainMax = 4.0F;

bool copy_text(auto& destination, std::string_view source) noexcept {
    if (source.size() >= destination.size()) return false;
    destination.fill('\0');
    std::copy(source.begin(), source.end(), destination.begin());
    return true;
}

template <std::size_t N>
std::string text_from(const std::array<char, N>& value) {
    std::size_t length = 0;
    while (length < N && value[length] != '\0') ++length;
    return std::string(value.data(), length);
}

std::uint64_t hash_bytes(std::uint64_t hash, const void* data, std::size_t size) noexcept {
    const auto* bytes = static_cast<const unsigned char*>(data);
    for (std::size_t i = 0; i < size; ++i) {
        hash ^= bytes[i];
        hash *= 1099511628211ULL;
    }
    return hash;
}

bool valid_quantum(std::uint32_t frames) noexcept {
    return frames == 64 || frames == 128 || frames == 256;
}

bool start_parent_lifetime_guard(int parent_pidfd) noexcept {
    try {
        // pidfd tracks the host process, not the thread that happened to fork this worker.
        std::thread([parent_pidfd] {
            pollfd parent{parent_pidfd, POLLIN, 0};
            int result = 0;
            do {
                result = ::poll(&parent, 1, -1);
            } while (result < 0 && errno == EINTR);
            // Let the control loop consume EOF and exit normally before the hard-kill fallback.
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            (void)::kill(::getpid(), SIGKILL);
        }).detach();
        return true;
    } catch (...) {
        return false;
    }
}

void reply(int fd, ControlPacket& packet, WorkerStatus status) noexcept {
    packet.type = ControlType::reply;
    packet.status = status;
    const auto sent = ::send(fd, &packet, kControlBytes, MSG_NOSIGNAL);
    (void)sent;
}

bool recv_packet(int fd, ControlPacket& packet) noexcept {
    ssize_t received = 0;
    do {
        received = ::recv(fd, &packet, kControlBytes, 0);
    } while (received < 0 && errno == EINTR);
    return received == static_cast<ssize_t>(kControlBytes) &&
        packet.magic == kSharedMagic && packet.protocol_version == kProtocolVersion;
}

void copy_state(StateSnapshot& destination, float gain, std::uint32_t delay_frames,
    std::uint32_t delay_cursor, const std::array<float, StateSnapshot::kDelayStorageFrames * 2>& delay_memory,
    const FixedIdentity& identity) noexcept {
    destination = StateSnapshot{};
    destination.identity = identity.id;
    destination.version = identity.version;
    destination.state_schema = identity.state_schema;
    destination.gain = gain;
    destination.delay_frames = delay_frames;
    destination.delay_cursor = delay_cursor;
    destination.delay_memory = delay_memory;
    destination.checksum = snapshot_checksum(destination);
}

} // namespace

std::uint64_t monotonic_ns() noexcept {
    timespec value{};
    if (::clock_gettime(CLOCK_MONOTONIC, &value) != 0) return 0;
    return static_cast<std::uint64_t>(value.tv_sec) * 1'000'000'000ULL +
        static_cast<std::uint64_t>(value.tv_nsec);
}

std::uint64_t snapshot_checksum(const StateSnapshot& state) noexcept {
    std::uint64_t hash = 1469598103934665603ULL;
    hash = hash_bytes(hash, &state.magic, sizeof(state.magic));
    hash = hash_bytes(hash, &state.schema_version, sizeof(state.schema_version));
    hash = hash_bytes(hash, &state.reserved, sizeof(state.reserved));
    hash = hash_bytes(hash, state.identity.data(), state.identity.size());
    hash = hash_bytes(hash, state.version.data(), state.version.size());
    hash = hash_bytes(hash, state.state_schema.data(), state.state_schema.size());
    hash = hash_bytes(hash, &state.gain, sizeof(state.gain));
    hash = hash_bytes(hash, &state.delay_frames, sizeof(state.delay_frames));
    hash = hash_bytes(hash, &state.delay_cursor, sizeof(state.delay_cursor));
    hash = hash_bytes(hash, state.delay_memory.data(), state.delay_memory.size() * sizeof(float));
    return hash;
}

FixedIdentity make_fixed_identity(const Identity& identity) noexcept {
    FixedIdentity fixed{};
    if (!copy_text(fixed.id, identity.id) || !copy_text(fixed.version, identity.version) ||
        !copy_text(fixed.state_schema, identity.state_schema)) return {};
    return fixed;
}

Identity make_public_identity(const FixedIdentity& identity) {
    return {text_from(identity.id), text_from(identity.version), text_from(identity.state_schema)};
}

bool exact_identity(const FixedIdentity& identity) noexcept {
    const FixedIdentity expected = make_fixed_identity({
        std::string(kSyntheticIdentity), std::string(kSyntheticVersion), std::string(kSyntheticStateSchema)});
    return identity.id == expected.id && identity.version == expected.version &&
        identity.state_schema == expected.state_schema;
}

std::uint64_t grant_seal(const FixedIdentity& identity) noexcept {
    return exact_identity(identity) ? kApprovalSeal : 0;
}

bool validate_snapshot(const StateSnapshot& state) noexcept {
    const FixedIdentity id{state.identity, state.version, state.state_schema};
    if (state.magic != StateSnapshot::kMagic || state.schema_version != StateSnapshot::kSchemaVersion ||
        state.reserved != 0 || !exact_identity(id) || !std::isfinite(state.gain) ||
        state.gain < kGainMin || state.gain > kGainMax ||
        state.delay_frames > kMaximumDelayFrames ||
        state.delay_cursor >= StateSnapshot::kDelayStorageFrames ||
        (state.delay_frames == 0 ? state.delay_cursor != 0 : state.delay_cursor >= state.delay_frames)) return false;
    for (float sample : state.delay_memory) if (!std::isfinite(sample)) return false;
    return state.checksum == snapshot_checksum(state);
}

int run_worker(int control_fd, int shared_fd, int parent_pidfd, bool scan_mode) noexcept {
    if (!start_parent_lifetime_guard(parent_pidfd)) return 69;
    void* mapped = ::mmap(nullptr, sizeof(SharedRegion), PROT_READ | PROT_WRITE, MAP_SHARED, shared_fd, 0);
    if (mapped == MAP_FAILED) return 70;
    auto* shared = static_cast<SharedRegion*>(mapped);
    if (shared->magic != kSharedMagic || shared->protocol_version != kProtocolVersion) {
        ::munmap(mapped, sizeof(SharedRegion));
        return 71;
    }

    if (scan_mode) {
        ControlPacket packet{};
        if (!recv_packet(control_fd, packet) || packet.type != ControlType::scan) {
            ::munmap(mapped, sizeof(SharedRegion));
            return 72;
        }
        if (packet.scan_fault > static_cast<std::uint8_t>(ScanFault::hang)) {
            reply(control_fd, packet, WorkerStatus::malformed);
            ::munmap(mapped, sizeof(SharedRegion));
            return 79;
        }
        if (packet.scan_fault == static_cast<std::uint8_t>(ScanFault::crash)) _exit(77);
        if (packet.scan_fault == static_cast<std::uint8_t>(ScanFault::hang)) {
            for (;;) ::pause();
        }
        const Identity fixed{kSyntheticIdentity.data(), kSyntheticVersion.data(), kSyntheticStateSchema.data()};
        packet.identity = make_fixed_identity(fixed);
        packet.epoch = 0;
        reply(control_fd, packet, WorkerStatus::ok);
        ::munmap(mapped, sizeof(SharedRegion));
        return 0;
    }

    ControlPacket init{};
    if (!recv_packet(control_fd, init) || init.type != ControlType::initialize) {
        ::munmap(mapped, sizeof(SharedRegion));
        return 73;
    }
    const FixedIdentity identity = init.identity;
    const bool approved = init.approval_seal == grant_seal(identity);
    const bool options_valid = valid_quantum(init.quantum_frames) && std::isfinite(init.initial_gain) &&
        init.initial_gain >= kGainMin && init.initial_gain <= kGainMax &&
        init.initial_delay_frames <= kMaximumDelayFrames && init.request_deadline_ms >= 10 &&
        init.request_deadline_ms <= 5000 && init.fault_after_sequence != 0 &&
        init.worker_fault <= static_cast<std::uint8_t>(WorkerFault::malformed_audio_response);
    if (!approved || !exact_identity(identity) || !options_valid || init.epoch == 0) {
        reply(control_fd, init, WorkerStatus::rejected);
        ::munmap(mapped, sizeof(SharedRegion));
        return 74;
    }
    const std::uint64_t epoch = init.epoch;
    const auto quantum = init.quantum_frames;
    const auto fault = static_cast<WorkerFault>(init.worker_fault);
    const auto fault_after = init.fault_after_sequence;
    float gain = init.initial_gain;
    std::uint32_t delay_frames = init.initial_delay_frames;
    std::uint32_t delay_cursor = 0;
    std::array<float, StateSnapshot::kDelayStorageFrames * 2> delay_memory{};
    shared->plugin_latency_frames.store(delay_frames, std::memory_order_relaxed);
    shared->last_completed_sequence.store(0, std::memory_order_relaxed);
    reply(control_fd, init, WorkerStatus::ok);

    bool shutdown = false;
    while (!shutdown) {
        shared->heartbeat_ns.store(monotonic_ns(), std::memory_order_release);
        ControlPacket command{};
        const ssize_t received = ::recv(control_fd, &command, kControlBytes, MSG_DONTWAIT);
        if (received > 0) {
            if (received != static_cast<ssize_t>(kControlBytes) || command.magic != kSharedMagic ||
                command.protocol_version != kProtocolVersion || command.epoch != epoch) {
                shared->worker_error.store(static_cast<std::uint32_t>(Error::protocol_mismatch),
                    std::memory_order_release);
                return 75;
            }
            switch (command.type) {
            case ControlType::snapshot:
                copy_state(command.state, gain, delay_frames, delay_cursor, delay_memory, identity);
                reply(control_fd, command, WorkerStatus::ok);
                break;
            case ControlType::restore:
                if (!validate_snapshot(command.state)) {
                    reply(control_fd, command, WorkerStatus::rejected);
                    break;
                }
                gain = command.state.gain;
                delay_frames = command.state.delay_frames;
                delay_cursor = command.state.delay_cursor;
                delay_memory = command.state.delay_memory;
                shared->plugin_latency_frames.store(delay_frames, std::memory_order_release);
                reply(control_fd, command, WorkerStatus::ok);
                break;
            case ControlType::shutdown:
                reply(control_fd, command, WorkerStatus::ok);
                shutdown = true;
                break;
            default:
                reply(control_fd, command, WorkerStatus::unsupported);
                break;
            }
        } else if (received < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            break;
        } else if (received == 0) {
            break;
        }
        if (shutdown) break;

        AudioSlot* next = nullptr;
        for (auto& slot : shared->slots) {
            if (slot.state.load(std::memory_order_acquire) != kSlotReady) continue;
            if (!next || slot.sequence < next->sequence) next = &slot;
        }
        if (!next) {
            std::this_thread::sleep_for(std::chrono::microseconds(100));
            continue;
        }
        const auto previous_sequence = shared->last_completed_sequence.load(std::memory_order_relaxed);
        if (next->epoch != epoch || next->frame_count != quantum || next->event_count > kMaximumControlEvents ||
            next->sequence != previous_sequence + 1) {
            shared->worker_error.store(static_cast<std::uint32_t>(Error::protocol_mismatch),
                std::memory_order_release);
            next->state.store(kSlotDone, std::memory_order_release);
            continue;
        }
        if (next->sequence >= fault_after) {
            if (fault == WorkerFault::crash_during_process) _exit(78);
            if (fault == WorkerFault::hang_during_process) {
                (void)::prctl(PR_SET_NAME, "divisi-ph-hang", 0, 0, 0);
                for (;;) ::pause();
            }
        }
        bool valid_events = true;
        std::uint16_t checked_offset = 0;
        for (std::uint32_t i = 0; i < next->event_count; ++i) {
            const auto& event = next->events[i];
            const bool valid_value = event.type == EventType::set_gain
                ? event.value >= kGainMin && event.value <= kGainMax
                : event.type == EventType::set_delay_frames && event.value >= 0.0F &&
                    event.value <= static_cast<float>(kMaximumDelayFrames) &&
                    std::trunc(event.value) == event.value;
            if (event.frame_offset >= quantum || (i != 0 && event.frame_offset < checked_offset) ||
                !std::isfinite(event.value) || !valid_value) {
                valid_events = false;
                break;
            }
            checked_offset = event.frame_offset;
        }
        if (!valid_events) {
            shared->worker_error.store(static_cast<std::uint32_t>(Error::protocol_mismatch),
                std::memory_order_release);
            next->state.store(kSlotDone, std::memory_order_release);
            continue;
        }

        std::uint32_t event_index = 0;
        std::uint16_t previous_offset = 0;
        for (std::uint32_t frame = 0; frame < quantum; ++frame) {
            while (event_index < next->event_count && next->events[event_index].frame_offset == frame) {
                const auto& event = next->events[event_index++];
                if (event.frame_offset >= quantum || event.frame_offset < previous_offset ||
                    !std::isfinite(event.value)) {
                    shared->worker_error.store(static_cast<std::uint32_t>(Error::protocol_mismatch),
                        std::memory_order_release);
                    break;
                }
                previous_offset = event.frame_offset;
                if (event.type == EventType::set_gain && event.value >= kGainMin && event.value <= kGainMax) {
                    gain = event.value;
                } else if (event.type == EventType::set_delay_frames && event.value >= 0.0F &&
                    event.value <= static_cast<float>(kMaximumDelayFrames)) {
                    delay_frames = static_cast<std::uint32_t>(event.value);
                    if (delay_frames != 0) delay_cursor %= delay_frames;
                    else delay_cursor = 0;
                    shared->plugin_latency_frames.store(delay_frames, std::memory_order_release);
                } else {
                    shared->worker_error.store(static_cast<std::uint32_t>(Error::protocol_mismatch),
                        std::memory_order_release);
                    break;
                }
            }
            const float in_left = next->input[frame * 2];
            const float in_right = next->input[frame * 2 + 1];
            float wet_left = in_left * gain;
            float wet_right = in_right * gain;
            if (delay_frames != 0) {
                const std::size_t offset = static_cast<std::size_t>(delay_cursor) * 2;
                const float delayed_left = delay_memory[offset];
                const float delayed_right = delay_memory[offset + 1];
                delay_memory[offset] = wet_left;
                delay_memory[offset + 1] = wet_right;
                delay_cursor = (delay_cursor + 1) % delay_frames;
                wet_left = delayed_left;
                wet_right = delayed_right;
            }
            next->output[frame * 2] = wet_left;
            next->output[frame * 2 + 1] = wet_right;
        }
        if (shared->worker_error.load(std::memory_order_acquire) != 0) {
            next->state.store(kSlotDone, std::memory_order_release);
            continue;
        }
        if (fault == WorkerFault::report_dynamic_latency && next->sequence >= fault_after) {
            shared->plugin_latency_frames.store(64, std::memory_order_release);
        }
        if (fault == WorkerFault::non_finite_output && next->sequence >= fault_after) {
            next->output[0] = std::numeric_limits<float>::quiet_NaN();
        }
        if (fault == WorkerFault::malformed_audio_response && next->sequence >= fault_after) {
            next->frame_count = quantum + 1U;
        }
        shared->last_completed_sequence.store(next->sequence, std::memory_order_release);
        next->state.store(kSlotDone, std::memory_order_release);
    }

    ::munmap(mapped, sizeof(SharedRegion));
    return 0;
}

} // namespace divisi::plugin_host::detail
