#include "divisi/plugin_host.hpp"
#include "protocol.hpp"

#include <atomic>
#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <mutex>
#include <new>
#include <poll.h>
#include <string_view>
#include <thread>
#include <utility>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <signal.h>
#include <unistd.h>
#include <linux/memfd.h>
#include <sys/syscall.h>

namespace divisi::plugin_host {
namespace {

using detail::AudioSlot;
using detail::ControlPacket;
using detail::ControlType;
using detail::FixedIdentity;
using detail::SharedRegion;
constexpr std::size_t kDryHistoryFrames = kMaximumPluginLatencyFrames +
    kMaximumQuantumFrames * (kPipelineQuanta + 1);
using detail::WorkerStatus;

constexpr std::string_view kWorkerBasename = "divisi-plugin-host-test-worker";
constexpr int kControlFd = 196;
constexpr int kSharedFd = 197;
constexpr int kExecutableFd = 198;
constexpr int kParentPidFd = 199;
constexpr std::chrono::milliseconds kCleanupGrace{80};
std::atomic<std::uint64_t> g_next_epoch{1};
std::atomic<std::size_t> g_active_instances{};
std::mutex g_scan_mutex;

struct Child {
    pid_t pid{-1};
    int control_fd{-1};
    int shared_fd{-1};
    SharedRegion* shared{};
};

struct SpawnResult {
    Error error{Error::worker_start_failed};
    Child child;
};

std::uint64_t next_epoch() noexcept {
    std::uint64_t value = g_next_epoch.fetch_add(1, std::memory_order_relaxed);
    if (value == 0) value = g_next_epoch.fetch_add(1, std::memory_order_relaxed);
    return value;
}

bool valid_quantum(std::uint32_t frames) noexcept {
    return frames == 64 || frames == 128 || frames == 256;
}

std::uint32_t bounded_deadline_ms(std::chrono::milliseconds deadline) noexcept {
    const auto value = deadline.count();
    if (value < 10) return 10;
    if (value > 10'000) return 10'000;
    return static_cast<std::uint32_t>(value);
}

std::uint64_t steady_ns() noexcept { return detail::monotonic_ns(); }

int fixed_worker_fd() noexcept {
#ifdef __linux__
    std::array<char, 4096> self{};
    const ssize_t size = ::readlink("/proc/self/exe", self.data(), self.size() - 1);
    if (size <= 0 || static_cast<std::size_t>(size) >= self.size() - 1) return -1;
    self[static_cast<std::size_t>(size)] = '\0';
    char* slash = std::strrchr(self.data(), '/');
    if (!slash) return -1;
    *slash = '\0';
    const int directory = ::open(self.data(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (directory < 0) return -1;
    const int worker = ::openat(directory, kWorkerBasename.data(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    const int saved_errno = errno;
    ::close(directory);
    errno = saved_errno;
    if (worker < 0) return -1;
    struct stat info{};
    if (::fstat(worker, &info) != 0 || !S_ISREG(info.st_mode) || info.st_uid != ::geteuid() ||
        (info.st_mode & (S_IWGRP | S_IWOTH)) != 0 ||
        (info.st_mode & (S_IXUSR | S_IXGRP | S_IXOTH)) == 0) {
        ::close(worker);
        errno = EACCES;
        return -1;
    }
    return worker;
#else
    errno = ENOSYS;
    return -1;
#endif
}

void close_shared(Child& child) noexcept {
    if (child.shared) {
        child.shared->~SharedRegion();
        ::munmap(child.shared, sizeof(SharedRegion));
        child.shared = nullptr;
    }
    if (child.shared_fd >= 0) {
        ::close(child.shared_fd);
        child.shared_fd = -1;
    }
}

void reap_child(pid_t pid, bool force) noexcept {
    if (pid <= 0) return;
    int status = 0;
    const auto deadline = std::chrono::steady_clock::now() + kCleanupGrace;
    while (std::chrono::steady_clock::now() < deadline) {
        const pid_t result = ::waitpid(pid, &status, WNOHANG);
        if (result == pid || (result < 0 && errno == ECHILD)) return;
        if (result < 0 && errno != EINTR) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    if (force) (void)::kill(pid, SIGKILL);
    else (void)::kill(pid, SIGTERM);
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
}

void cleanup_child(Child& child, bool force) noexcept {
    if (child.control_fd >= 0) {
        ::close(child.control_fd);
        child.control_fd = -1;
    }
    if (child.pid > 0) {
        reap_child(child.pid, force);
        child.pid = -1;
    }
    close_shared(child);
}

SpawnResult spawn_child(bool scan_mode, std::uint64_t epoch) noexcept {
    SpawnResult result{};
    const int executable = fixed_worker_fd();
    if (executable < 0) {
        result.error = errno == ENOENT ? Error::worker_missing : Error::worker_start_failed;
        return result;
    }
    const int shared_fd = static_cast<int>(::syscall(SYS_memfd_create,
        "divisi-plugin-host-test-ipc", MFD_CLOEXEC | MFD_ALLOW_SEALING));
    if (shared_fd < 0) {
        ::close(executable);
        return result;
    }
    if (::ftruncate(shared_fd, static_cast<off_t>(sizeof(SharedRegion))) != 0) {
        ::close(shared_fd);
        ::close(executable);
        return result;
    }
    (void)::fcntl(shared_fd, F_ADD_SEALS, F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL);
    void* mapping = ::mmap(nullptr, sizeof(SharedRegion), PROT_READ | PROT_WRITE, MAP_SHARED, shared_fd, 0);
    if (mapping == MAP_FAILED) {
        ::close(shared_fd);
        ::close(executable);
        return result;
    }
    auto* shared = new (mapping) SharedRegion{};
    shared->magic = detail::kSharedMagic;
    shared->protocol_version = detail::kProtocolVersion;
    shared->heartbeat_ns.store(steady_ns(), std::memory_order_relaxed);

    int sockets[2]{-1, -1};
    if (::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sockets) != 0) {
        shared->~SharedRegion();
        ::munmap(mapping, sizeof(SharedRegion));
        ::close(shared_fd);
        ::close(executable);
        return result;
    }
    const pid_t expected_parent = ::getpid();
    const int parent_pidfd = static_cast<int>(::syscall(
        SYS_pidfd_open, static_cast<long>(expected_parent), 0L));
    if (parent_pidfd < 0) {
        ::close(sockets[0]); ::close(sockets[1]);
        shared->~SharedRegion();
        ::munmap(mapping, sizeof(SharedRegion));
        ::close(shared_fd);
        ::close(executable);
        return result;
    }
    const pid_t pid = ::fork();
    if (pid < 0) {
        ::close(sockets[0]); ::close(sockets[1]);
        ::close(parent_pidfd);
        shared->~SharedRegion();
        ::munmap(mapping, sizeof(SharedRegion));
        ::close(shared_fd);
        ::close(executable);
        return result;
    }
    if (pid == 0) {
        ::close(sockets[0]);
        int sources[] = {sockets[1], shared_fd, executable, parent_pidfd};
        const int targets[] = {kControlFd, kSharedFd, kExecutableFd, kParentPidFd};
        bool pending[] = {true, true, true, true};
        std::size_t remaining = 4;
        int scratch = -1;
        while (remaining != 0) {
            bool progressed = false;
            for (std::size_t i = 0; i < 4; ++i) {
                if (!pending[i]) continue;
                bool destination_is_live_source = false;
                for (std::size_t j = 0; j < 4; ++j) {
                    if (j != i && pending[j] && sources[j] == targets[i]) {
                        destination_is_live_source = true;
                        break;
                    }
                }
                if (destination_is_live_source) continue;
                if (sources[i] == targets[i]) {
                    const int flags = ::fcntl(targets[i], F_GETFD, 0);
                    if (flags < 0 || ::fcntl(targets[i], F_SETFD, flags & ~FD_CLOEXEC) < 0)
                        _exit(126);
                } else if (::dup2(sources[i], targets[i]) < 0) {
                    _exit(126);
                }
                pending[i] = false;
                --remaining;
                if (sources[i] == scratch) {
                    ::close(scratch);
                    scratch = -1;
                }
                progressed = true;
            }
            if (progressed) continue;
            if (scratch >= 0) _exit(126);
            std::size_t cycle_source = 0;
            while (cycle_source < 4 && !pending[cycle_source]) ++cycle_source;
            if (cycle_source == 4) _exit(126);
            int minimum_fd = 0;
            for (;;) {
                scratch = ::fcntl(sources[cycle_source], F_DUPFD_CLOEXEC, minimum_fd);
                if (scratch < 0) _exit(126);
                if (scratch != kControlFd && scratch != kSharedFd &&
                    scratch != kExecutableFd && scratch != kParentPidFd) break;
                ::close(scratch);
                minimum_fd = scratch + 1;
            }
            sources[cycle_source] = scratch;
        }
        for (const int fd : sources) {
            if (fd < 3 && fd != kControlFd && fd != kSharedFd && fd != kExecutableFd)
                ::close(fd);
        }
#ifdef SYS_close_range
        (void)::syscall(SYS_close_range, 3U, static_cast<unsigned>(kControlFd - 1), 0U);
        (void)::syscall(SYS_close_range, static_cast<unsigned>(kParentPidFd + 1), ~0U, 0U);
#else
        for (int fd = 3; fd < 4096; ++fd)
            if (fd != kControlFd && fd != kSharedFd && fd != kExecutableFd &&
                fd != kParentPidFd) ::close(fd);
#endif
        char* const args[] = {
            const_cast<char*>("divisi-plugin-host-test-worker"),
            const_cast<char*>("--divisi-plugin-worker-v1"),
            const_cast<char*>("--control-fd=196"),
            const_cast<char*>("--shared-fd=197"),
            const_cast<char*>("--parent-pidfd=199"),
            const_cast<char*>(scan_mode ? "--mode=scan" : "--mode=runtime"),
            nullptr,
        };
        char* const environment[] = {nullptr};
#ifdef SYS_execveat
        (void)::syscall(SYS_execveat, kExecutableFd, "", args, environment, AT_EMPTY_PATH);
#endif
        _exit(127);
    }

    ::close(sockets[1]);
    ::close(executable);
    ::close(parent_pidfd);
    const int flags = ::fcntl(sockets[0], F_GETFL, 0);
    if (flags >= 0) (void)::fcntl(sockets[0], F_SETFL, flags | O_NONBLOCK);
    result.error = Error::ok;
    result.child = {pid, sockets[0], shared_fd, shared};
    (void)epoch;
    return result;
}

Error exchange_packet(int fd, ControlPacket& packet, std::chrono::milliseconds deadline) noexcept {
    const auto stop = std::chrono::steady_clock::now() + deadline;
    const auto wait_for = [fd, stop](short events) noexcept -> Error {
        for (;;) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= stop) return Error::timed_out;
            const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(stop - now);
            pollfd ready{fd, events, 0};
            const int polled = ::poll(&ready, 1, static_cast<int>(remaining.count()));
            if (polled > 0) {
                if ((ready.revents & events) != 0) return Error::ok;
                if ((ready.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0)
                    return Error::worker_crashed;
                continue;
            }
            if (polled == 0) return Error::timed_out;
            if (errno != EINTR) return Error::worker_crashed;
        }
    };
    bool sent = false;
    while (!sent) {
        const ssize_t amount = ::send(fd, &packet, sizeof(packet), MSG_DONTWAIT | MSG_NOSIGNAL);
        if (amount == static_cast<ssize_t>(sizeof(packet))) {
            sent = true;
            break;
        }
        if (amount >= 0) return Error::protocol_mismatch;
        if (errno == EINTR) {
            if (std::chrono::steady_clock::now() >= stop) return Error::timed_out;
            continue;
        }
        if (errno != EAGAIN && errno != EWOULDBLOCK) return Error::worker_crashed;
        const Error ready = wait_for(POLLOUT);
        if (ready != Error::ok) return ready;
    }
    for (;;) {
        ControlPacket reply{};
        const ssize_t amount = ::recv(fd, &reply, sizeof(reply), MSG_DONTWAIT);
        if (amount == static_cast<ssize_t>(sizeof(reply))) {
            if (reply.magic != detail::kSharedMagic || reply.protocol_version != detail::kProtocolVersion ||
                reply.type != ControlType::reply || reply.request_id != packet.request_id ||
                reply.epoch != packet.epoch) return Error::protocol_mismatch;
            packet = reply;
            return reply.status == WorkerStatus::ok ? Error::ok :
                (reply.status == WorkerStatus::rejected ? Error::unapproved_identity : Error::protocol_mismatch);
        }
        if (amount == 0) return Error::worker_crashed;
        if (amount > 0) return Error::protocol_mismatch;
        if (errno == EINTR) {
            if (std::chrono::steady_clock::now() >= stop) return Error::timed_out;
            continue;
        }
        if (errno != EAGAIN && errno != EWOULDBLOCK) return Error::worker_crashed;
        const Error ready = wait_for(POLLIN);
        if (ready != Error::ok) return ready;
    }
}

void set_identity(ControlPacket& packet, const Identity& identity) noexcept {
    packet.identity = detail::make_fixed_identity(identity);
}

bool same_identity(const Identity& left, const Identity& right) noexcept {
    return left.id == right.id && left.version == right.version && left.state_schema == right.state_schema;
}

Error map_status(Error error) noexcept {
    if (error == Error::unapproved_identity) return Error::unapproved_identity;
    return error;
}

void send_shutdown(int fd, std::uint64_t epoch) noexcept {
    ControlPacket packet{};
    packet.type = ControlType::shutdown;
    packet.epoch = epoch;
    packet.request_id = std::numeric_limits<std::uint64_t>::max();
    (void)::send(fd, &packet, sizeof(packet), MSG_DONTWAIT | MSG_NOSIGNAL);
}

} // namespace

IdentityApproval::IdentityApproval(
    const Identity& identity, std::uint64_t seal, std::uint64_t generation)
    : approved_identity_(identity), seal_(seal), scan_generation_(generation) {}

struct PluginHost::Impl {
    mutable std::mutex mutex;
    std::uint64_t generation{};
    bool latest_scan_succeeded{};
    Identity latest_candidate;
};

struct Instance::Impl {
    RuntimeOptions options;
    Identity identity;
    std::uint64_t approval_seal{};
    Child child;
    std::atomic<std::uint64_t> process_epoch{};
    std::atomic<std::uint64_t> published_epoch{};
    std::atomic<std::uint64_t> process_id{};
    std::atomic<std::uint32_t> published_latency{kPipelineLatencyFrames};
    std::atomic<std::uint32_t> callback_gate{};
    std::atomic<bool> is_running{};
    std::atomic<bool> monitor_stop{};
    std::atomic<Error> async_error{Error::ok};
    std::atomic<std::uint64_t> submitted_sequence{};
    std::atomic<std::uint64_t> control_request_id{1};
    std::thread monitor;
    std::timed_mutex control_mutex;
    bool has_cached_state{};
    bool holds_instance_budget{};
    StateSnapshot cached_state{};
    std::uint64_t sequence{};
    std::uint32_t last_latency{};
    float previous_peak{};
    float bypass_gain{};
    bool bypass_active{};
    float previous_left{};
    float previous_right{};
    std::uint64_t sample_cursor{};
    std::array<float, kDryHistoryFrames * 2> dry_audio{};
    explicit Impl(const RuntimeOptions& settings, const Identity& id, std::uint64_t grant_seal)
        : options(settings), identity(id), approval_seal(grant_seal), last_latency(kPipelineLatencyFrames) {}
    static constexpr std::uint32_t kGateClosed = 0x80000000U;
    static constexpr std::uint32_t kGateCountMask = ~kGateClosed;

    bool enter_callback() noexcept {
        auto value = callback_gate.load(std::memory_order_acquire);
        for (;;) {
            if ((value & kGateClosed) != 0 || (value & kGateCountMask) != 0) return false;
            if (callback_gate.compare_exchange_weak(value, value + 1,
                    std::memory_order_acq_rel, std::memory_order_acquire)) return true;
        }
    }

    void leave_callback() noexcept {
        callback_gate.fetch_sub(1, std::memory_order_release);
    }

    bool close_callback_gate(
        std::chrono::milliseconds timeout = std::chrono::milliseconds{100}) noexcept {
        auto value = callback_gate.load(std::memory_order_acquire);
        for (;;) {
            if ((value & kGateClosed) != 0) return false;
            if (callback_gate.compare_exchange_weak(value, value | kGateClosed,
                    std::memory_order_acq_rel, std::memory_order_acquire)) break;
        }
        const auto stop = std::chrono::steady_clock::now() + timeout;
        while ((callback_gate.load(std::memory_order_acquire) & kGateCountMask) != 0) {
            if (std::chrono::steady_clock::now() >= stop) {
                callback_gate.fetch_and(kGateCountMask, std::memory_order_release);
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return true;
    }

    void open_callback_gate() noexcept {
        callback_gate.fetch_and(kGateCountMask, std::memory_order_release);
    }

    Error wait_for_submitted(std::chrono::milliseconds deadline) noexcept {
        if (!child.shared || !is_running.load(std::memory_order_acquire)) return Error::worker_failed;
        const std::uint64_t target = submitted_sequence.load(std::memory_order_acquire);
        const auto stop = std::chrono::steady_clock::now() +
            std::chrono::milliseconds(bounded_deadline_ms(deadline));
        while (child.shared->last_completed_sequence.load(std::memory_order_acquire) < target) {
            if (!is_running.load(std::memory_order_acquire)) return Error::worker_failed;
            if (std::chrono::steady_clock::now() >= stop) return Error::timed_out;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return Error::ok;
    }


    Error start_runtime() {
        const std::uint64_t epoch = next_epoch();
        process_epoch.store(epoch, std::memory_order_release);
        auto spawned = spawn_child(false, epoch);
        if (spawned.error != Error::ok) return spawned.error;
        child = spawned.child;
        process_id.store(child.pid, std::memory_order_release);
        ControlPacket init{};
        init.type = ControlType::initialize;
        init.epoch = epoch;
        init.request_id = control_request_id.fetch_add(1, std::memory_order_relaxed);
        init.approval_seal = approval_seal;
        set_identity(init, identity);
        init.worker_fault = static_cast<std::uint8_t>(options.test_fault);
        init.fault_after_sequence = options.fault_after_sequence;
        init.initial_gain = options.initial_gain;
        init.initial_delay_frames = options.initial_delay_frames;
        init.request_deadline_ms = bounded_deadline_ms(options.request_deadline);
        init.quantum_frames = options.quantum_frames;
        const Error result = exchange_packet(child.control_fd, init, options.request_deadline);
        if (result != Error::ok) {
            cleanup_child(child, true);
            return map_status(result);
        }
        process_id.store(child.pid, std::memory_order_release);
        is_running.store(true, std::memory_order_release);
        monitor_stop.store(false, std::memory_order_release);
        async_error.store(Error::ok, std::memory_order_release);
        submitted_sequence.store(0, std::memory_order_release);
        sequence = 0;
        sample_cursor = 0;
        dry_audio.fill(0.0F);
        previous_peak = 0.0F;
        bypass_gain = 0.0F;
        bypass_active = false;
        previous_left = 0.0F;
        previous_right = 0.0F;
        last_latency = reported_latency();
        published_epoch.store(epoch, std::memory_order_release);
        published_latency.store(last_latency, std::memory_order_release);
        monitor = std::thread([this] { watch_worker(); });
        return Error::ok;
    }

    std::uint32_t reported_latency() const noexcept {
        const auto plugin = child.shared
            ? child.shared->plugin_latency_frames.load(std::memory_order_acquire) : 0U;
        if (plugin > kMaximumPluginLatencyFrames) return kMaximumPluginLatencyFrames +
            options.quantum_frames * kPipelineQuanta;
        return plugin + options.quantum_frames * kPipelineQuanta;
    }

    Error control(ControlPacket& packet, std::chrono::milliseconds deadline) {
        if (!is_running.load(std::memory_order_acquire) || child.control_fd < 0) return Error::worker_failed;
        packet.epoch = process_epoch.load(std::memory_order_acquire);
        packet.request_id = control_request_id.fetch_add(1, std::memory_order_relaxed);
        const Error result = exchange_packet(child.control_fd, packet,
            std::chrono::milliseconds(bounded_deadline_ms(deadline)));
        if (result == Error::timed_out || result == Error::worker_crashed || result == Error::protocol_mismatch)
            async_error.store(result, std::memory_order_release);
        return result;
    }

    SnapshotResult snapshot_locked(std::chrono::milliseconds deadline) {
        SnapshotResult result{};
        ControlPacket packet{};
        packet.type = ControlType::snapshot;
        result.error = control(packet, deadline);
        if (result.error == Error::ok) {
            result.state = packet.state;
            if (!detail::validate_snapshot(result.state)) result.error = Error::state_rejected;
            else {
                cached_state = result.state;
                has_cached_state = true;
            }
        }
        return result;
    }

    Error restore_locked(const StateSnapshot& state, std::chrono::milliseconds deadline) {
        if (!detail::validate_snapshot(state)) return Error::state_rejected;
        ControlPacket packet{};
        packet.type = ControlType::restore;
        packet.state = state;
        const Error result = control(packet, deadline);
        if (result == Error::unapproved_identity) return Error::state_rejected;
        if (result == Error::ok) {
            cached_state = state;
            has_cached_state = true;
            last_latency = reported_latency();
            published_latency.store(last_latency, std::memory_order_release);
        }
        return result;
    }

    void watch_worker() noexcept {
        const std::uint64_t timeout_ns = static_cast<std::uint64_t>(bounded_deadline_ms(options.request_deadline)) *
            1'000'000ULL;
        while (!monitor_stop.load(std::memory_order_acquire)) {
            int status = 0;
            const pid_t ended = ::waitpid(child.pid, &status, WNOHANG);
            if (ended == child.pid || (ended < 0 && errno == ECHILD)) {
                if (async_error.load(std::memory_order_acquire) == Error::ok)
                    async_error.store(Error::worker_crashed, std::memory_order_release);
                is_running.store(false, std::memory_order_release);
                break;
            }
            if (ended < 0 && errno != EINTR) {
                async_error.store(Error::worker_failed, std::memory_order_release);
                break;
            }
            const auto requested_fault = async_error.load(std::memory_order_acquire);
            const auto heartbeat = child.shared->heartbeat_ns.load(std::memory_order_acquire);
            const auto now = steady_ns();
            const bool future_heartbeat = heartbeat > now && heartbeat - now > timeout_ns;
            const bool heartbeat_expired = heartbeat == 0 || future_heartbeat ||
                (now >= heartbeat && now - heartbeat > timeout_ns);
            const auto ipc_error = child.shared->worker_error.load(std::memory_order_acquire);
            if (requested_fault != Error::ok || heartbeat_expired || ipc_error != 0) {
                if (requested_fault == Error::ok)
                    async_error.store(ipc_error ? Error::protocol_mismatch : Error::timed_out,
                        std::memory_order_release);
                (void)::kill(child.pid, SIGKILL);
                while (::waitpid(child.pid, &status, 0) < 0 && errno == EINTR) {}
                is_running.store(false, std::memory_order_release);
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        if (monitor_stop.load(std::memory_order_acquire) && is_running.load(std::memory_order_acquire)) {
            send_shutdown(child.control_fd, process_epoch.load(std::memory_order_acquire));
            int status = 0;
            const auto stop_at = std::chrono::steady_clock::now() + kCleanupGrace;
            bool reaped = false;
            while (std::chrono::steady_clock::now() < stop_at) {
                const pid_t ended = ::waitpid(child.pid, &status, WNOHANG);
                if (ended == child.pid || (ended < 0 && errno == ECHILD)) { reaped = true; break; }
                if (ended < 0 && errno != EINTR) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            if (!reaped) {
                (void)::kill(child.pid, SIGKILL);
                while (::waitpid(child.pid, &status, 0) < 0 && errno == EINTR) {}
            }
            is_running.store(false, std::memory_order_release);
        }
    }

    void stop_runtime() noexcept {
        monitor_stop.store(true, std::memory_order_release);
        if (child.pid > 0 && monitor.joinable()) {
            send_shutdown(child.control_fd, process_epoch.load(std::memory_order_acquire));
            monitor.join();
        } else if (child.pid > 0) {
            cleanup_child(child, true);
        }
        process_id.store(0, std::memory_order_release);
        child.pid = -1;
        if (child.control_fd >= 0) {
            ::close(child.control_fd);
            child.control_fd = -1;
        }
        close_shared(child);
    }

    ~Impl() {
        stop_runtime();
        if (holds_instance_budget) g_active_instances.fetch_sub(1, std::memory_order_acq_rel);
    }
};

PluginHost::PluginHost() : impl_(std::make_unique<Impl>()) {}
PluginHost::~PluginHost() = default;
PluginHost::PluginHost(PluginHost&&) noexcept = default;
PluginHost& PluginHost::operator=(PluginHost&&) noexcept = default;

ScanReport PluginHost::scan(ScanFault fault, std::chrono::milliseconds deadline) {
    ScanReport report{};
    if (!impl_) {
        report.failures.push_back({ScanFailureCode::worker_start_failed, "host is not initialized"});
        return report;
    }
    std::lock_guard scan_lock(g_scan_mutex);
    std::lock_guard lock(impl_->mutex);
    report.generation = ++impl_->generation;
    impl_->latest_scan_succeeded = false;
    if (fault > ScanFault::hang) {
        report.failures.push_back({ScanFailureCode::protocol_mismatch, "unknown fixed scan fault value"});
        return report;
    }
    auto spawned = spawn_child(true, 0);
    if (spawned.error != Error::ok) {
        const auto code = spawned.error == Error::worker_missing ? ScanFailureCode::worker_missing :
            ScanFailureCode::worker_start_failed;
        report.failures.push_back({code, spawned.error == Error::worker_missing
            ? "fixed sibling test worker is missing" : "could not start fixed sibling test worker"});
        report.retryable = true;
        return report;
    }
    report.worker_available = true;
    report.worker_pid = spawned.child.pid;
    ControlPacket request{};
    request.type = ControlType::scan;
    request.request_id = report.generation;
    request.scan_fault = static_cast<std::uint8_t>(fault);
    const Error exchanged = exchange_packet(spawned.child.control_fd, request,
        std::chrono::milliseconds(bounded_deadline_ms(deadline)));
    if (exchanged == Error::ok) {
        const Identity candidate = detail::make_public_identity(request.identity);
        const FixedIdentity fixed = detail::make_fixed_identity(candidate);
        if (!detail::exact_identity(fixed)) {
            report.failures.push_back({ScanFailureCode::identity_mismatch, "worker scan identity was not approved"});
        } else {
            report.candidate = candidate;
            report.scan_succeeded = true;
            impl_->latest_candidate = candidate;
            impl_->latest_scan_succeeded = true;
        }
    } else if (exchanged == Error::timed_out) {
        report.failures.push_back({ScanFailureCode::timed_out, "scan worker exceeded its explicit deadline"});
    } else if (exchanged == Error::worker_crashed) {
        report.failures.push_back({ScanFailureCode::worker_crashed, "scan worker exited before its response"});
    } else {
        report.failures.push_back({ScanFailureCode::protocol_mismatch, "scan worker returned an invalid protocol reply"});
    }
    report.retryable = !report.scan_succeeded;
    cleanup_child(spawned.child, !report.scan_succeeded);
    return report;
}

IdentityApproval PluginHost::grant_scanned_identity(
    const ScanReport& report, const Identity& explicitly_reviewed_identity) const {
    if (!impl_) return {};
    std::lock_guard lock(impl_->mutex);
    if (!impl_->latest_scan_succeeded || !report.scan_succeeded ||
        report.generation != impl_->generation || !same_identity(report.candidate, impl_->latest_candidate) ||
        !same_identity(explicitly_reviewed_identity, impl_->latest_candidate)) return {};
    const FixedIdentity fixed = detail::make_fixed_identity(explicitly_reviewed_identity);
    const auto seal = detail::grant_seal(fixed);
    if (seal == 0) return {};
    return IdentityApproval(explicitly_reviewed_identity, seal, impl_->generation);
}

InstanceResult PluginHost::create_instance(
    const IdentityApproval& approval, const Identity& requested_identity, const RuntimeOptions& options) {
    InstanceResult result{};
    if (!impl_) { result.error = Error::unavailable; return result; }
    std::unique_lock host_lock(impl_->mutex);
    if (!impl_->latest_scan_succeeded) { result.error = Error::scan_required; return result; }
    const std::uint64_t scan_generation = impl_->generation;
    if (!valid_quantum(options.quantum_frames) || !std::isfinite(options.initial_gain) ||
        options.initial_gain < 0.0F || options.initial_gain > 4.0F ||
        options.initial_delay_frames > kMaximumDelayFrames ||
        options.test_fault > WorkerFault::malformed_audio_response || options.fault_after_sequence == 0 ||
        options.request_deadline.count() < 10 || options.request_deadline.count() > 5000) {
        result.error = Error::invalid_argument;
        return result;
    }
    std::size_t active = g_active_instances.load(std::memory_order_acquire);
    for (;;) {
        if (active >= kMaximumLiveInstances) {
            result.error = Error::unavailable;
            return result;
        }
        if (g_active_instances.compare_exchange_weak(active, active + 1, std::memory_order_acq_rel)) break;
    }
    bool budget_reserved = true;
    try {
        const std::uint64_t seal = approval.valid() && approval.scan_generation_ == scan_generation &&
            same_identity(approval.approved_identity_, requested_identity) ? approval.seal_ : 0;
        auto runtime = std::make_unique<Instance::Impl>(options, requested_identity, seal);
        runtime->holds_instance_budget = true;
        budget_reserved = false;
        result.error = runtime->start_runtime();
        result.worker_pid = runtime->process_id.load(std::memory_order_acquire);
        result.worker_started = result.worker_pid > 0;
        if (result.error != Error::ok) return result;
        result.instance.reset(new Instance(std::move(runtime)));
        return result;
    } catch (...) {
        if (budget_reserved) g_active_instances.fetch_sub(1, std::memory_order_acq_rel);
        result.error = Error::worker_start_failed;
        return result;
    }
}

Instance::Instance(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
Instance::~Instance() = default;
Instance::Instance(Instance&&) noexcept = default;
Instance& Instance::operator=(Instance&&) noexcept = default;

ProcessResult Instance::process(std::span<const float> input_left, std::span<const float> input_right,
    std::span<float> output_left, std::span<float> output_right,
    std::span<const ControlEvent> events) noexcept {
    ProcessResult result{};
    if (!impl_) { result.error = Error::unavailable; return result; }
    auto& state = *impl_;
    const auto frames = state.options.quantum_frames;
    if (!state.enter_callback()) {
        const std::size_t silent_frames = std::min(std::min(output_left.size(), output_right.size()),
            static_cast<std::size_t>(frames));
        for (std::size_t i = 0; i < silent_frames; ++i) output_left[i] = output_right[i] = 0.0F;
        result.error = Error::unavailable;
        result.epoch = state.published_epoch.load(std::memory_order_acquire);
        result.latency_frames = state.published_latency.load(std::memory_order_acquire);
        return result;
    }
    struct CallbackRelease {
        Instance::Impl* state;
        ~CallbackRelease() { state->leave_callback(); }
    } release{&state};
    const std::uint64_t callback_epoch = state.process_epoch.load(std::memory_order_acquire);
    result.epoch = callback_epoch;
    result.latency_frames = state.reported_latency();
    result.latency_changed = result.latency_frames != state.last_latency;
    state.last_latency = result.latency_frames;
    state.published_latency.store(result.latency_frames, std::memory_order_release);
    if (input_left.size() != frames || input_right.size() != frames ||
        output_left.size() != frames || output_right.size() != frames || events.size() > kMaximumControlEvents) {
        const std::size_t silent_frames = std::min(std::min(output_left.size(), output_right.size()),
            static_cast<std::size_t>(frames));
        for (std::size_t i = 0; i < silent_frames; ++i) {
            output_left[i] = 0.0F;
            output_right[i] = 0.0F;
        }
        result.error = Error::invalid_argument;
        return result;
    }
    std::uint16_t previous_offset = 0;
    for (const auto& event : events) {
        if (event.frame_offset >= frames || event.frame_offset < previous_offset || !std::isfinite(event.value) ||
            (event.type == EventType::set_gain && (event.value < 0.0F || event.value > 4.0F)) ||
            (event.type == EventType::set_delay_frames &&
                (event.value < 0.0F || event.value > static_cast<float>(kMaximumDelayFrames) ||
                    std::trunc(event.value) != event.value)) ||
            (event.type != EventType::set_gain && event.type != EventType::set_delay_frames)) {
            result.error = Error::invalid_argument;
            for (std::size_t i = 0; i < frames; ++i) output_left[i] = output_right[i] = 0.0F;
            return result;
        }
        previous_offset = event.frame_offset;
    }

    if (state.sequence == std::numeric_limits<std::uint64_t>::max() ||
        state.sample_cursor > std::numeric_limits<std::uint64_t>::max() - frames) {
        state.async_error.store(Error::worker_failed, std::memory_order_release);
        for (std::uint32_t i = 0; i < frames; ++i) output_left[i] = output_right[i] = 0.0F;
        result.error = Error::worker_failed;
        return result;
    }
    const std::uint64_t sequence = ++state.sequence;
    result.input_sequence = sequence;
    const std::size_t slot_index = static_cast<std::size_t>(sequence % detail::kSlotCount);
    const std::uint64_t input_base = state.sample_cursor;
    for (std::uint32_t i = 0; i < frames; ++i) {
        const std::size_t offset = static_cast<std::size_t>((input_base + i) % kDryHistoryFrames) * 2;
        state.dry_audio[offset] = std::isfinite(input_left[i]) ? input_left[i] : 0.0F;
        state.dry_audio[offset + 1] = std::isfinite(input_right[i]) ? input_right[i] : 0.0F;
    }

    const bool process_running = state.is_running.load(std::memory_order_acquire) && state.child.shared;
    const bool ipc_ok = !process_running ||
        state.child.shared->worker_error.load(std::memory_order_acquire) == 0;
    const bool alive = process_running && ipc_ok;
    if (process_running && !ipc_ok) {
        state.async_error.store(Error::protocol_mismatch, std::memory_order_release);
        result.error = Error::protocol_mismatch;
    }
    if (alive) {
        const std::uint64_t due_before = sequence > kPipelineQuanta ? sequence - kPipelineQuanta : 0;
        for (auto& slot : state.child.shared->slots) {
            if (slot.state.load(std::memory_order_acquire) == detail::kSlotDone &&
                slot.epoch == callback_epoch && slot.sequence < due_before)
                slot.state.store(detail::kSlotFree, std::memory_order_release);
        }
        AudioSlot& slot = state.child.shared->slots[slot_index];
        std::uint32_t slot_state = slot.state.load(std::memory_order_acquire);
        if (slot_state == detail::kSlotDone && sequence > slot.sequence &&
            sequence - slot.sequence > kPipelineQuanta) {
            slot.state.store(detail::kSlotFree, std::memory_order_release);
            slot_state = detail::kSlotFree;
        }
        if (slot_state != detail::kSlotFree) {
            result.error = Error::queue_full;
            state.async_error.store(Error::queue_full, std::memory_order_release);
        } else {
            slot.epoch = callback_epoch;
            slot.sequence = sequence;
            slot.frame_count = frames;
            slot.event_count = static_cast<std::uint32_t>(events.size());
            for (std::size_t i = 0; i < events.size(); ++i) slot.events[i] = events[i];
            for (std::uint32_t i = 0; i < frames; ++i) {
                const std::size_t offset = static_cast<std::size_t>((input_base + i) % kDryHistoryFrames) * 2;
                slot.input[i * 2] = state.dry_audio[offset];
                slot.input[i * 2 + 1] = state.dry_audio[offset + 1];
            }
            slot.state.store(detail::kSlotReady, std::memory_order_release);
            state.submitted_sequence.store(sequence, std::memory_order_release);
        }
    }

    const std::uint64_t expected_output = sequence > kPipelineQuanta ? sequence - kPipelineQuanta : 0;
    result.output_sequence = expected_output;
    bool wet = false;
    if (expected_output != 0 && alive && result.error != Error::queue_full) {
        AudioSlot& output = state.child.shared->slots[expected_output % detail::kSlotCount];
        const auto output_state = output.state.load(std::memory_order_acquire);
        if (output_state == detail::kSlotDone) {
            if (output.epoch == callback_epoch && output.sequence == expected_output &&
                output.frame_count == frames) {
                bool finite = true;
                float peak = 0.0F;
                for (std::uint32_t i = 0; i < frames * 2; ++i) {
                    const float sample = output.output[i];
                    if (!std::isfinite(sample)) { finite = false; break; }
                    peak = std::max(peak, std::abs(sample));
                }
                if (finite) {
                    for (std::uint32_t i = 0; i < frames; ++i) {
                        output_left[i] = output.output[i * 2];
                        output_right[i] = output.output[i * 2 + 1];
                    }
                    output.state.store(detail::kSlotFree, std::memory_order_release);
                    wet = true;
                    state.previous_peak = peak;
                    state.bypass_gain = 0.0F;
                    state.bypass_active = false;
                } else {
                    state.async_error.store(Error::non_finite_output, std::memory_order_release);
                    result.error = Error::non_finite_output;
                    output.state.store(detail::kSlotFree, std::memory_order_release);
                }
            } else {
                output.state.store(detail::kSlotFree, std::memory_order_release);
                if (output.epoch != callback_epoch || output.sequence < expected_output) {
                    result.error = Error::stale_response;
                } else {
                    state.async_error.store(Error::protocol_mismatch, std::memory_order_release);
                    result.error = Error::protocol_mismatch;
                }
            }
        } else if (output_state != detail::kSlotFree && output_state != detail::kSlotReady) {
            state.async_error.store(Error::protocol_mismatch, std::memory_order_release);
            result.error = Error::protocol_mismatch;
        } else if (result.error == Error::ok) {
            result.error = Error::timed_out;
        }
    }

    if (!wet && expected_output == 0) {
        for (std::uint32_t i = 0; i < frames; ++i) output_left[i] = output_right[i] = 0.0F;
        state.previous_peak = 0.0F;
        if (result.error == Error::ok && !alive) {
            const Error async = state.async_error.load(std::memory_order_acquire);
            result.error = async == Error::ok ? Error::worker_crashed : async;
        }
    } else if (!wet) {
        if (result.error == Error::ok) {
            const Error async = state.async_error.load(std::memory_order_acquire);
            result.error = async == Error::ok ? Error::timed_out : async;
        }
        const std::uint32_t plugin_latency = state.child.shared
            ? std::min(state.child.shared->plugin_latency_frames.load(std::memory_order_acquire),
                kMaximumPluginLatencyFrames) : 0U;
        const std::uint64_t dry_delay = static_cast<std::uint64_t>(frames) * kPipelineQuanta +
            plugin_latency;
        float dry_peak = 0.0F;
        for (std::uint32_t i = 0; i < frames; ++i) {
            const std::uint64_t output_sample = input_base + i;
            if (output_sample < dry_delay) continue;
            const std::uint64_t source_sample = output_sample - dry_delay;
            if (input_base > source_sample && input_base - source_sample > kDryHistoryFrames) continue;
            const std::size_t offset = static_cast<std::size_t>(source_sample % kDryHistoryFrames) * 2;
            dry_peak = std::max(dry_peak, std::abs(state.dry_audio[offset]));
            dry_peak = std::max(dry_peak, std::abs(state.dry_audio[offset + 1]));
        }
        const float target_gain = dry_peak > 0.0F
            ? (state.previous_peak > 0.0F
                ? std::min(0.5F, state.previous_peak / dry_peak) : 0.5F)
            : 0.0F;
        const float gain_step = 0.5F /
            (static_cast<float>(frames) * static_cast<float>(kPipelineQuanta * 2U));
        const bool entering_bypass = !state.bypass_active;
        state.bypass_active = true;
        for (std::uint32_t i = 0; i < frames; ++i) {
            if (target_gain < state.bypass_gain) state.bypass_gain = target_gain;
            else state.bypass_gain = std::min(target_gain, state.bypass_gain + gain_step);
            const std::uint64_t output_sample = input_base + i;
            float target_l = 0.0F;
            float target_r = 0.0F;
            if (output_sample >= dry_delay) {
                const std::uint64_t source_sample = output_sample - dry_delay;
                if (input_base <= source_sample || input_base - source_sample <= kDryHistoryFrames) {
                    const std::size_t offset = static_cast<std::size_t>(source_sample % kDryHistoryFrames) * 2;
                    target_l = state.dry_audio[offset] * state.bypass_gain;
                    target_r = state.dry_audio[offset + 1] * state.bypass_gain;
                }
            }
            if (entering_bypass && i < 16) {
                const float blend = static_cast<float>(i + 1) / 16.0F;
                output_left[i] = state.previous_left * (1.0F - blend) + target_l;
                output_right[i] = state.previous_right * (1.0F - blend) + target_r;
            } else {
                output_left[i] = target_l;
                output_right[i] = target_r;
            }
        }
    }
    state.previous_left = output_left[frames - 1];
    state.previous_right = output_right[frames - 1];
    result.wet_output = wet;
    result.latency_frames = state.reported_latency();
    result.latency_changed = result.latency_changed || result.latency_frames != state.last_latency;
    state.last_latency = result.latency_frames;
    state.published_latency.store(result.latency_frames, std::memory_order_release);
    state.sample_cursor += frames;
    return result;
}

SnapshotResult Instance::snapshot(std::chrono::milliseconds deadline) {
    SnapshotResult result{};
    if (!impl_) { result.error = Error::unavailable; return result; }
    auto& runtime = *impl_;
    std::unique_lock lock(runtime.control_mutex, std::defer_lock);
    if (!lock.try_lock_for(std::chrono::milliseconds(bounded_deadline_ms(deadline)))) {
        result.error = Error::timed_out;
        return result;
    }
    if (!runtime.close_callback_gate()) {
        result.error = Error::unavailable;
        return result;
    }
    struct GateReopen {
        Instance::Impl& runtime;
        ~GateReopen() { runtime.open_callback_gate(); }
    } reopen{runtime};
    const Error flushed = runtime.wait_for_submitted(deadline);
    if (flushed != Error::ok) {
        result.error = flushed;
        return result;
    }
    return runtime.snapshot_locked(deadline);
}

Error Instance::restore(const StateSnapshot& state, std::chrono::milliseconds deadline) {
    if (!impl_) return Error::unavailable;
    if (!detail::validate_snapshot(state)) return Error::state_rejected;
    auto& runtime = *impl_;
    std::unique_lock lock(runtime.control_mutex, std::defer_lock);
    if (!lock.try_lock_for(std::chrono::milliseconds(bounded_deadline_ms(deadline))))
        return Error::timed_out;
    if (!runtime.close_callback_gate()) return Error::unavailable;
    struct GateReopen {
        Instance::Impl& runtime;
        ~GateReopen() { runtime.open_callback_gate(); }
    } reopen{runtime};
    runtime.stop_runtime();
    const Error started = runtime.start_runtime();
    if (started != Error::ok) return started;
    return runtime.restore_locked(state, deadline);
}

Error Instance::restart() {
    if (!impl_) return Error::unavailable;
    auto& runtime = *impl_;
    std::unique_lock lock(runtime.control_mutex, std::defer_lock);
    if (!lock.try_lock_for(std::chrono::milliseconds(bounded_deadline_ms(runtime.options.request_deadline))))
        return Error::timed_out;
    if (!runtime.close_callback_gate()) return Error::unavailable;
    struct GateReopen {
        Instance::Impl& runtime;
        ~GateReopen() { runtime.open_callback_gate(); }
    } reopen{runtime};

    if (runtime.is_running.load(std::memory_order_acquire) &&
        runtime.wait_for_submitted(runtime.options.request_deadline) == Error::ok) {
        const auto snapshot = runtime.snapshot_locked(runtime.options.request_deadline);
        if (snapshot.error == Error::ok) {
            runtime.cached_state = snapshot.state;
            runtime.has_cached_state = true;
        }
    }
    const StateSnapshot saved_state = runtime.cached_state;
    const bool restore_state = runtime.has_cached_state && detail::validate_snapshot(saved_state);
    runtime.stop_runtime();
    const Error started = runtime.start_runtime();
    if (started != Error::ok) return started;
    if (restore_state) return runtime.restore_locked(saved_state, runtime.options.request_deadline);
    return Error::ok;
}

bool Instance::running() const noexcept {
    return impl_ && impl_->is_running.load(std::memory_order_acquire);
}

std::uint64_t Instance::epoch() const noexcept {
    return impl_ ? impl_->published_epoch.load(std::memory_order_acquire) : 0;
}

std::int64_t Instance::worker_pid() const noexcept {
    return impl_ ? static_cast<std::int64_t>(impl_->process_id.load(std::memory_order_acquire)) : -1;
}

std::uint32_t Instance::quantum_frames() const noexcept {
    return impl_ ? impl_->options.quantum_frames : 0;
}

std::uint32_t Instance::reported_latency_frames() const noexcept {
    return impl_ ? impl_->published_latency.load(std::memory_order_acquire) : 0;
}

} // namespace divisi::plugin_host
