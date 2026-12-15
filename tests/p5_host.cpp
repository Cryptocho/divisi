#include <divisi/plugin_host.hpp>
#include <cstdlib>
#include <exception>
#include <numbers>
#include <fcntl.h>


#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <numeric>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <csignal>
#include <sys/types.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
namespace ph = divisi::plugin_host;

void require(bool condition, std::string_view message) {
    if (!condition) throw std::runtime_error(std::string(message));
}

[[nodiscard]] std::filesystem::path executablePath(pid_t pid) {
    return std::filesystem::read_symlink(
        std::filesystem::path("/proc") / std::to_string(pid) / "exe");
}

[[nodiscard]] std::filesystem::path selfExecutablePath() {
    return executablePath(::getpid());
}

[[nodiscard]] std::filesystem::path fixedWorkerPath() {
    return selfExecutablePath().parent_path() / "divisi-plugin-host-test-worker";
}

[[nodiscard]] bool processExists(pid_t pid) noexcept {
    if (pid <= 0) return false;
    if (::kill(pid, 0) == 0) return true;
    return errno == EPERM;
}

[[nodiscard]] std::set<pid_t> directChildren() {
    const auto childrenPath = std::filesystem::path("/proc") /
        std::to_string(::getpid()) / "task" / std::to_string(::getpid()) / "children";
    std::ifstream input(childrenPath);
    require(input.good(), "cannot inspect this test process's child list");
    std::set<pid_t> children;
    long long child = 0;
    while (input >> child) children.insert(static_cast<pid_t>(child));
    return children;
}

[[nodiscard]] bool isFixedWorker(pid_t pid) noexcept {
    try {
        return executablePath(pid).lexically_normal() == fixedWorkerPath().lexically_normal();
    } catch (...) {
        return false;
    }
}
[[nodiscard]] bool isFaultHungWorker(pid_t pid) {
    std::ifstream input(std::filesystem::path("/proc") / std::to_string(pid) / "comm");
    std::string name;
    return input && std::getline(input, name) && name == "divisi-ph-hang";
}

[[nodiscard]] bool waitForFaultHungWorker(pid_t pid, std::chrono::milliseconds timeout) {
    const auto deadline = Clock::now() + timeout;
    while (Clock::now() < deadline) {
        if (isFaultHungWorker(pid)) return true;
        std::this_thread::sleep_for(1ms);
    }
    return isFaultHungWorker(pid);
}

void waitForExit(pid_t pid, std::chrono::milliseconds timeout = 2s) {
    const auto deadline = Clock::now() + timeout;
    while (processExists(pid) && Clock::now() < deadline)
        std::this_thread::sleep_for(1ms);
    require(!processExists(pid), "worker process was not reaped before the cleanup deadline");
}

void requireLiveWorker(pid_t pid, std::string_view message) {
    require(pid > 0, message);
    require(processExists(pid), "reported worker PID is not an operating-system process");
    require(isFixedWorker(pid), "worker PID does not execute the fixed synthetic test worker");
}
[[nodiscard]] bool hasScanFailure(const ph::ScanReport& report, ph::ScanFailureCode code) {
    return std::any_of(report.failures.begin(), report.failures.end(),
                       [code](const ph::ScanFailure& failure) { return failure.code == code; });
}

void requireBoundedFailures(const ph::ScanReport& report) {
    require(report.failures.size() <= 8U, "scan failure list is not bounded");
    for (const auto& failure : report.failures)
        require(failure.detail.size() <= 512U, "scan failure detail is not bounded");
}

struct ApprovedHost {
    ph::PluginHost host;
    ph::ScanReport scan;
    ph::IdentityApproval approval;

    ApprovedHost() : scan(host.scan(ph::ScanFault::none, 500ms)) {
        require(scan.scan_succeeded && scan.worker_available, "synthetic fixture scan did not succeed");
        require(scan.failures.empty(), "successful synthetic scan returned failures");
        approval = host.grant_scanned_identity(scan, scan.candidate);
        require(approval.valid(), "explicitly reviewed synthetic identity was not granted");
    }
};

[[nodiscard]] std::uint64_t percentile(std::vector<std::uint64_t> values, unsigned percent) {
    if (values.empty()) return 0;
    std::sort(values.begin(), values.end());
    const std::size_t index = std::min(values.size() - 1U,
        (static_cast<std::size_t>(percent) * values.size() + 99U) / 100U - 1U);
    return values[index];
}

struct TimingSummary {
    std::vector<std::uint64_t> call_ns;
    std::vector<std::uint64_t> interval_jitter_ns;
    std::uint64_t deadline_misses{};

    [[nodiscard]] std::uint64_t maxCall() const {
        return call_ns.empty() ? 0 : *std::max_element(call_ns.begin(), call_ns.end());
    }
};

struct Capture {
    std::uint32_t quantum{};
    std::vector<float> left;
    std::vector<float> right;
    std::vector<ph::ProcessResult> results;
    TimingSummary timing;
};

// Drives exactly one declared audio callback quantum per call, pacing the calls
// against 48 kHz with bounded ±5% cadence jitter. All PCM/event storage exists
// before process(), so the measured path is the public callback API itself.
template <typename Fill>
[[nodiscard]] Capture runPaced(ph::Instance& instance, std::uint32_t quantum,
                              std::size_t blocks, Fill&& fill,
                              std::size_t event_block = std::numeric_limits<std::size_t>::max(),
                              ph::ControlEvent event = {}) {
    require(instance.quantum_frames() == quantum, "instance quantum differs from requested callback size");
    Capture capture;
    capture.quantum = quantum;
    capture.left.resize(blocks * quantum);
    capture.right.resize(blocks * quantum);
    capture.results.reserve(blocks);
    capture.timing.call_ns.reserve(blocks);
    capture.timing.interval_jitter_ns.reserve(blocks > 0 ? blocks - 1U : 0U);

    const auto period = std::chrono::nanoseconds(
        static_cast<std::int64_t>((static_cast<std::uint64_t>(quantum) * 1'000'000'000ULL) / 48'000ULL));
    auto next_start = Clock::now();
    Clock::time_point previous_start{};
    std::array<float, ph::kMaximumQuantumFrames> input_left{};
    std::array<float, ph::kMaximumQuantumFrames> input_right{};
    std::array<ph::ControlEvent, 1> events{event};

    for (std::size_t block = 0; block < blocks; ++block) {
        if (block != 0) {
            const int jitter_step = static_cast<int>(block % 7U) - 3;
            next_start += period + period * jitter_step / 60;
            std::this_thread::sleep_until(next_start);
        }
        std::fill_n(input_left.begin(), quantum, 0.0F);
        std::fill_n(input_right.begin(), quantum, 0.0F);
        fill(block, std::span<float>(input_left.data(), quantum),
             std::span<float>(input_right.data(), quantum));

        const auto call_start = Clock::now();
        const auto output_offset = block * quantum;
        const bool has_event = block == event_block;
        const auto result = instance.process(
            std::span<const float>(input_left.data(), quantum),
            std::span<const float>(input_right.data(), quantum),
            std::span<float>(capture.left.data() + output_offset, quantum),
            std::span<float>(capture.right.data() + output_offset, quantum),
            has_event ? std::span<const ph::ControlEvent>(events.data(), 1U)
                      : std::span<const ph::ControlEvent>{});
        const auto call_end = Clock::now();
        const auto call_time = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(call_end - call_start).count());
        capture.timing.call_ns.push_back(call_time);
        if (call_time > static_cast<std::uint64_t>(period.count())) ++capture.timing.deadline_misses;
        if (block != 0) {
            const auto interval = std::chrono::duration_cast<std::chrono::nanoseconds>(call_start - previous_start).count();
            const auto signed_jitter = interval - period.count();
            capture.timing.interval_jitter_ns.push_back(static_cast<std::uint64_t>(
                signed_jitter < 0 ? -signed_jitter : signed_jitter));
        }
        previous_start = call_start;
        capture.results.push_back(result);
    }
    return capture;
}

void printTiming(std::uint32_t quantum, const TimingSummary& timing) {
    const auto period_ns = static_cast<std::uint64_t>(
        (static_cast<std::uint64_t>(quantum) * 1'000'000'000ULL) / 48'000ULL);
    std::cout << "TIMING q=" << quantum << " sr=48000 budget_ns=" << period_ns
              << " process_p99_ns=" << percentile(timing.call_ns, 99)
              << " process_max_ns=" << timing.maxCall()
              << " cadence_jitter_p99_ns=" << percentile(timing.interval_jitter_ns, 99)
              << " cadence_jitter_max_ns=" << (timing.interval_jitter_ns.empty() ? 0 :
                    *std::max_element(timing.interval_jitter_ns.begin(), timing.interval_jitter_ns.end()))
              << " callback_deadline_misses=" << timing.deadline_misses << '\n';
    // Report jitter/misses rather than fail on a scheduler-sensitive callback
    // percentile. A 250 ms hard ceiling still catches an accidentally blocking
    // audio call by orders of magnitude beyond every configured block budget.
    require(timing.maxCall() < 250'000'000ULL, "process() exceeded the generous nonblocking hard ceiling");
}

[[nodiscard]] std::size_t peakIndex(std::span<const float> samples) {
    require(!samples.empty(), "cannot locate a peak in empty audio");
    return static_cast<std::size_t>(std::distance(samples.begin(),
        std::max_element(samples.begin(), samples.end(), [](float a, float b) {
            return std::abs(a) < std::abs(b);
        })));
}

void requireNear(float actual, float expected, float tolerance, std::string_view message) {
    require(std::isfinite(actual), "audio output is non-finite");
    if (std::abs(actual - expected) > tolerance) throw std::runtime_error(std::string(message));
}

void testScanGrantAndRealProcesses() {
    const auto baseline_children = directChildren();
    ph::PluginHost host;
    require(directChildren() == baseline_children, "PluginHost construction unexpectedly auto-started a worker");

    const auto crash_start = Clock::now();
    const auto crashed = host.scan(ph::ScanFault::crash, 300ms);
    const auto crash_elapsed = Clock::now() - crash_start;
    require(!crashed.scan_succeeded && crashed.retryable, "crashing scan did not return a retryable failure");
    require(hasScanFailure(crashed, ph::ScanFailureCode::worker_crashed),
            "scan crash failure code was not structured");
    requireBoundedFailures(crashed);
    require(crashed.worker_pid > 0 && !processExists(static_cast<pid_t>(crashed.worker_pid)),
            "scan crash did not leave an exited, reaped worker PID");
    require(crash_elapsed < 2s, "scan crash exceeded the generous bounded deadline");
    require(directChildren() == baseline_children, "scan crash left an unreaped child process");

    std::atomic<bool> scan_done{false};
    std::atomic<pid_t> observed_scan_pid{-1};
    std::thread observer([&] {
        while (!scan_done.load(std::memory_order_acquire)) {
            for (const pid_t child : directChildren()) {
                if (!baseline_children.contains(child) && isFixedWorker(child)) {
                    observed_scan_pid.store(child, std::memory_order_release);
                    break;
                }
            }
            std::this_thread::sleep_for(200us);
        }
    });
    const auto hang_start = Clock::now();
    const auto hung = host.scan(ph::ScanFault::hang, 100ms);
    const auto hang_elapsed = Clock::now() - hang_start;
    scan_done.store(true, std::memory_order_release);
    observer.join();
    require(!hung.scan_succeeded && hung.retryable, "hung scan did not return a retryable failure");
    require(hasScanFailure(hung, ph::ScanFailureCode::timed_out), "scan hang was not reported as a timeout");
    requireBoundedFailures(hung);
    require(hang_elapsed < 2s, "hung scan exceeded the generous bounded deadline");
    const pid_t scan_pid = observed_scan_pid.load(std::memory_order_acquire);
    require(scan_pid > 0 && scan_pid == hung.worker_pid,
            "scan-hang fixture was not observed as the reported real child process");
    waitForExit(scan_pid);
    require(directChildren() == baseline_children, "timed-out scan left a worker child alive");

    const auto scan = host.scan(ph::ScanFault::none, 500ms);
    require(scan.scan_succeeded && scan.worker_available, "explicit retry did not recover scan service");
    require(scan.generation > hung.generation, "explicit retry did not advance scan generation");
    requireBoundedFailures(scan);
    const ph::Identity project_identity{"project.supplied.plugin", "9.9", "project-state"};
    const auto project_grant = host.grant_scanned_identity(scan, project_identity);
    require(!project_grant.valid(), "a project-supplied identity acquired local authority");
    const auto no_grant = host.create_instance(ph::IdentityApproval{}, project_identity);
    require(no_grant.error == ph::Error::unapproved_identity && !no_grant.instance,
            "an unapproved project identity started a runtime instance");

    const auto altered_version = ph::Identity{scan.candidate.id, "wrong-version", scan.candidate.state_schema};
    require(!host.grant_scanned_identity(scan, altered_version).valid(),
            "a mismatched version acquired a scan grant");
    const auto missing_state = ph::Identity{scan.candidate.id, scan.candidate.version, {}};
    require(!host.grant_scanned_identity(scan, missing_state).valid(),
            "identity with missing state schema acquired a grant");
    require(directChildren() == baseline_children, "rejected project identity left a worker process behind");

    const auto grant = host.grant_scanned_identity(scan, scan.candidate);
    require(grant.valid(), "explicit grant of the exact scanned identity failed");
    const auto wrong_version = host.create_instance(grant, altered_version);
    require(wrong_version.error == ph::Error::unapproved_identity && !wrong_version.instance,
            "worker did not independently reject the granted identity at a wrong version");
    const auto invalid_state = host.create_instance(grant, missing_state);
    require(invalid_state.error == ph::Error::unapproved_identity && !invalid_state.instance,
            "worker did not independently reject a granted identity with missing state schema");
    require(directChildren() == baseline_children, "rejected version/state left a worker process behind");

    auto accepted = host.create_instance(grant, scan.candidate);
    require(accepted.error == ph::Error::ok && accepted.instance,
            "exact explicitly granted synthetic identity was rejected");
    const pid_t runtime_pid = static_cast<pid_t>(accepted.instance->worker_pid());
    requireLiveWorker(runtime_pid, "running instance has no worker process id");
    accepted.instance.reset();
    waitForExit(runtime_pid);
    require(directChildren() == baseline_children, "instance destruction left a worker child alive");
    std::cout << "PASS scan/grant/crash/hang/retry/real-process\n";
}

class TemporaryDirectory {
public:
    TemporaryDirectory() {
        auto pattern = (std::filesystem::temp_directory_path() / "divisi-p5-host-XXXXXX").string();
        std::vector<char> writable(pattern.begin(), pattern.end());
        writable.push_back('\0');
        const char* created = ::mkdtemp(writable.data());
        if (!created) throw std::runtime_error("mkdtemp failed for private test fixture");
        path_ = created;
    }
    ~TemporaryDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }
    TemporaryDirectory(const TemporaryDirectory&) = delete;
    TemporaryDirectory& operator=(const TemporaryDirectory&) = delete;
    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }
private:
    std::filesystem::path path_;
};

[[nodiscard]] int missingWorkerProbe() {
    const auto baseline = directChildren();
    ph::PluginHost host;
    const auto report = host.scan(ph::ScanFault::none, 100ms);
    require(!report.scan_succeeded && !report.worker_available,
            "worker-missing scan unexpectedly succeeded without its fixed sibling");
    require(hasScanFailure(report, ph::ScanFailureCode::worker_missing),
            "missing worker did not produce worker_missing failure");
    requireBoundedFailures(report);
    require(directChildren() == baseline, "worker-missing scan unexpectedly launched a child");
    return 0;
}

void testMissingWorkerInPrivateCopy() {
    TemporaryDirectory scratch;
    const auto probe = scratch.path() / "p5_host_missing_probe";
    std::filesystem::copy_file(selfExecutablePath(), probe);
    std::filesystem::permissions(probe,
        std::filesystem::perms::owner_read | std::filesystem::perms::owner_write |
        std::filesystem::perms::owner_exec, std::filesystem::perm_options::replace);
    require(!std::filesystem::exists(scratch.path() / "divisi-plugin-host-test-worker"),
            "private missing-worker fixture accidentally contains the worker sibling");

    const pid_t child = ::fork();
    require(child >= 0, "could not start the private missing-worker probe");
    if (child == 0) {
        ::execl(probe.c_str(), probe.c_str(), "--missing-worker-probe", static_cast<char*>(nullptr));
        _exit(127);
    }
    int status = 0;
    const auto deadline = Clock::now() + 3s;
    pid_t waited = 0;
    do {
        waited = ::waitpid(child, &status, WNOHANG);
        if (waited == child) break;
        if (waited < 0 && errno != EINTR) throw std::runtime_error("waitpid failed for missing-worker probe");
        std::this_thread::sleep_for(1ms);
    } while (Clock::now() < deadline);
    if (waited != child) {
        (void)::kill(child, SIGKILL);
        while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {}
        throw std::runtime_error("private missing-worker probe exceeded its deadline");
    }
    require(WIFEXITED(status) && WEXITSTATUS(status) == 0,
            "private test-runner copy did not report the fixed sibling worker as missing");
    std::cout << "PASS missing-worker/private-copy\n";
}

void testHighDescriptorCollision() {
    const pid_t probe = ::fork();
    require(probe >= 0, "could not fork fixed-worker FD-remapping fixture");
    if (probe == 0) {
#ifdef SYS_close_range
        if (::syscall(SYS_close_range, 3U, ~0U, 0U) != 0) _exit(20);
#else
        _exit(20);
#endif
        const int keeper = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
        if (keeper < 0) _exit(21);
        for (int fd = 3; fd <= 195; ++fd) {
            if (fd == keeper) continue;
            if (::fcntl(fd, F_GETFD, 0) >= 0) continue;
            if (errno != EBADF || ::dup3(keeper, fd, O_CLOEXEC) != fd) _exit(22);
        }
        try {
            const auto baseline_children = directChildren();
            ph::PluginHost host;
            const auto scan = host.scan(ph::ScanFault::none, 500ms);
            if (!scan.scan_succeeded) _exit(23);
            const auto approval = host.grant_scanned_identity(scan, scan.candidate);
            if (!approval.valid()) _exit(24);
            auto created = host.create_instance(approval, scan.candidate);
            if (created.error != ph::Error::ok || !created.instance) _exit(25);
            const pid_t worker = static_cast<pid_t>(created.instance->worker_pid());
            created.instance.reset();
            waitForExit(worker);
            if (directChildren() != baseline_children) _exit(26);
        } catch (...) {
            _exit(27);
        }
        _exit(0);
    }
    int status = 0;
    const auto deadline = Clock::now() + 3s;
    pid_t waited = 0;
    do {
        waited = ::waitpid(probe, &status, WNOHANG);
        if (waited == probe) break;
        if (waited < 0 && errno != EINTR) break;
        std::this_thread::sleep_for(1ms);
    } while (Clock::now() < deadline);
    if (waited != probe) {
        (void)::kill(probe, SIGKILL);
        while (::waitpid(probe, &status, 0) < 0 && errno == EINTR) {}
        throw std::runtime_error("fixed-worker FD-remapping fixture timed out");
    }
    require(WIFEXITED(status) && WEXITSTATUS(status) == 0,
            "fixed-worker FD-remapping fixture failed");
    std::cout << "PASS fixed-worker/high-fd-remapping\n";
}

void testParentDeathCleanup(bool hang_worker) {
    int previous_subreaper = 0;
    require(::prctl(PR_GET_CHILD_SUBREAPER, &previous_subreaper) == 0,
            "could not inspect child-subreaper state");
    require(::prctl(PR_SET_CHILD_SUBREAPER, 1) == 0,
            "could not enable child-subreaper state for parent-death test");
    struct RestoreSubreaper {
        int previous;
        ~RestoreSubreaper() { (void)::prctl(PR_SET_CHILD_SUBREAPER, previous); }
    } restore{previous_subreaper};

    const auto baseline_children = directChildren();
    int pipe_fds[2]{-1, -1};
    require(::pipe2(pipe_fds, O_CLOEXEC) == 0, "could not create parent-death test pipe");
    const pid_t owner = ::fork();
    if (owner < 0) {
        ::close(pipe_fds[0]);
        ::close(pipe_fds[1]);
        require(false, "could not fork parent-death test owner");
    }
    if (owner == 0) {
        ::close(pipe_fds[0]);
        ph::PluginHost host;
        const auto scan = host.scan(ph::ScanFault::none, 500ms);
        if (!scan.scan_succeeded) _exit(10);
        const auto approval = host.grant_scanned_identity(scan, scan.candidate);
        if (!approval.valid()) _exit(11);
        ph::RuntimeOptions options;
        if (hang_worker) {
            options.test_fault = ph::WorkerFault::hang_during_process;
            options.fault_after_sequence = 1;
            options.request_deadline = 5000ms;
        }
        auto created = host.create_instance(approval, scan.candidate, options);
        if (created.error != ph::Error::ok || !created.instance) _exit(12);
        const pid_t worker = static_cast<pid_t>(created.instance->worker_pid());
        if (hang_worker) {
            std::array<float, ph::kDefaultQuantumFrames> input{};
            std::array<float, ph::kDefaultQuantumFrames> output_left{};
            std::array<float, ph::kDefaultQuantumFrames> output_right{};
            std::fill(input.begin(), input.end(), 0.1F);
            bool timed_out = false;
            for (unsigned block = 0; block < 4; ++block) {
                const auto result = created.instance->process(input, input, output_left, output_right);
                timed_out |= result.error == ph::Error::timed_out;
                std::this_thread::sleep_for(3ms);
            }
            if (!timed_out || !waitForFaultHungWorker(worker, 1s) || !created.instance->running())
                _exit(14);
        }
        if (::write(pipe_fds[1], &worker, sizeof(worker)) != static_cast<ssize_t>(sizeof(worker))) _exit(13);
        _exit(0);
    }
    ::close(pipe_fds[1]);
    pid_t worker = -1;
    ssize_t received = 0;
    do {
        received = ::read(pipe_fds[0], &worker, sizeof(worker));
    } while (received < 0 && errno == EINTR);
    ::close(pipe_fds[0]);
    int owner_status = 0;
    while (::waitpid(owner, &owner_status, 0) < 0 && errno == EINTR) {}
    require(WIFEXITED(owner_status) && WEXITSTATUS(owner_status) == 0,
            "parent-death owner failed before exiting");
    require(received == static_cast<ssize_t>(sizeof(worker)) && worker > 0,
            "parent-death owner did not report its worker PID");

    int worker_status = 0;
    const auto deadline = Clock::now() + 2s;
    pid_t waited = 0;
    do {
        waited = ::waitpid(worker, &worker_status, WNOHANG);
        if (waited == worker) break;
        if (waited < 0 && errno != EINTR) break;
        std::this_thread::sleep_for(1ms);
    } while (Clock::now() < deadline);
    if (waited != worker) {
        (void)::kill(worker, SIGKILL);
        while (::waitpid(worker, &worker_status, 0) < 0 && errno == EINTR) {}
        throw std::runtime_error("worker survived its owning host process");
    }
    if (hang_worker) {
        require(WIFSIGNALED(worker_status) && WTERMSIG(worker_status) == SIGKILL,
                "hung worker was not forcibly cleaned up by the process-lifetime guard");
    } else {
        require(WIFEXITED(worker_status) && WEXITSTATUS(worker_status) == 0,
                "idle worker did not exit through the control-channel EOF path");
    }
    require(directChildren() == baseline_children,
            "parent-death worker was not reaped after its host exited");
    std::cout << (hang_worker ? "PASS worker-parent-death/hung-pidfd-cleanup\n"
                              : "PASS worker-parent-death/idle-eof-cleanup\n");
}

void testParentDeathKillsWorker() {
    testParentDeathCleanup(false);
}

void testParentDeathKillsHungWorker() {
    testParentDeathCleanup(true);
}

void testQuantumImpulseLatencyAndPacedTiming(ApprovedHost& ready) {
    for (const std::uint32_t quantum : {64U, 128U, 256U}) {
        ph::RuntimeOptions options;
        options.quantum_frames = quantum;
        options.initial_gain = 0.75F;
        options.request_deadline = 100ms;
        auto created = ready.host.create_instance(ready.approval, ready.scan.candidate, options);
        require(created.error == ph::Error::ok && created.instance,
                "synthetic worker rejected an allowed fixed quantum");
        auto& instance = *created.instance;
        require(instance.reported_latency_frames() == 2U * quantum,
                "reported fixed pipeline latency is not two declared quanta");
        const std::uint32_t left_impulse = std::max(3U, quantum / 3U);
        const std::uint32_t right_impulse = quantum - 5U;
        const auto capture = runPaced(instance, quantum, 7,
            [=](std::size_t block, std::span<float> left, std::span<float> right) {
                if (block == 0) {
                    left[left_impulse] = 0.5F;
                    right[right_impulse] = -0.25F;
                }
            });
        const auto expected_left = 2U * quantum + left_impulse;
        const auto expected_right = 2U * quantum + right_impulse;
        require(peakIndex(capture.left) >= expected_left - 1U &&
                peakIndex(capture.left) <= expected_left + 1U,
                "left impulse was not aligned to the reported two-quantum pipeline latency");
        require(peakIndex(capture.right) >= expected_right - 1U &&
                peakIndex(capture.right) <= expected_right + 1U,
                "right impulse was not aligned to the reported two-quantum pipeline latency");
        requireNear(capture.left[expected_left], 0.375F, 1.0e-5F,
                    "left impulse gain/stereo output was incorrect");
        requireNear(capture.right[expected_right], -0.1875F, 1.0e-5F,
                    "right impulse gain/stereo output was incorrect");
        require(std::count_if(capture.results.begin(), capture.results.end(),
                              [](const ph::ProcessResult& r) { return r.wet_output; }) >= 2,
                "real worker did not deliver wet output through the process API");

        ph::RuntimeOptions timing_options;
        timing_options.quantum_frames = quantum;
        timing_options.request_deadline = 100ms;
        auto timed = ready.host.create_instance(ready.approval, ready.scan.candidate, timing_options);
        require(timed.error == ph::Error::ok && timed.instance,
                "could not create instance for paced callback timing");
        const auto timing = runPaced(*timed.instance, quantum, 256,
            [](std::size_t block, std::span<float> left, std::span<float> right) {
                const float level = 0.1F + static_cast<float>(block % 5U) * 0.01F;
                std::fill(left.begin(), left.end(), level);
                std::fill(right.begin(), right.end(), -level * 0.5F);
            });
        require(timed.instance->reported_latency_frames() == 2U * quantum,
                "pipeline latency changed without a plugin latency report");
        printTiming(quantum, timing.timing);
        std::cout << "PASS impulse/pipeline q=" << quantum << " frames latency="
                  << timed.instance->reported_latency_frames() << " ("
                  << static_cast<double>(timed.instance->reported_latency_frames()) / 48.0 << " ms @48k)\n";
    }
}

void testTimedParameterAndLatencyChange(ApprovedHost& ready) {
    ph::RuntimeOptions parameter_options;
    parameter_options.quantum_frames = 128;
    parameter_options.initial_gain = 1.0F;
    parameter_options.request_deadline = 100ms;
    auto parameter_instance = ready.host.create_instance(ready.approval, ready.scan.candidate, parameter_options);
    require(parameter_instance.error == ph::Error::ok && parameter_instance.instance,
            "could not create instance for timed parameter test");
    const ph::ControlEvent gain_event{64, ph::EventType::set_gain, 0.25F};
    const auto parameter_capture = runPaced(*parameter_instance.instance, 128, 6,
        [](std::size_t block, std::span<float> left, std::span<float> right) {
            if (block == 0) {
                left[32] = 0.4F;
                left[96] = 0.4F;
                right[32] = -0.2F;
                right[96] = -0.2F;
            }
        }, 0, gain_event);
    requireNear(parameter_capture.left[256U + 32U], 0.4F, 1.0e-5F,
                "parameter event affected samples before its in-block timestamp");
    requireNear(parameter_capture.left[256U + 96U], 0.1F, 1.0e-5F,
                "timed gain event was not delivered to later samples in the block");
    requireNear(parameter_capture.right[256U + 32U], -0.2F, 1.0e-5F,
                "timed parameter delivery altered stereo routing");
    requireNear(parameter_capture.right[256U + 96U], -0.05F, 1.0e-5F,
                "timed parameter delivery was not applied to right channel");

    ph::RuntimeOptions delay_options;
    delay_options.quantum_frames = 128;
    delay_options.initial_gain = 0.8F;
    delay_options.request_deadline = 100ms;
    auto delay_instance = ready.host.create_instance(ready.approval, ready.scan.candidate, delay_options);
    require(delay_instance.error == ph::Error::ok && delay_instance.instance,
            "could not create instance for plugin latency change");
    const ph::ControlEvent delay_event{0, ph::EventType::set_delay_frames, 32.0F};
    const auto delay_capture = runPaced(*delay_instance.instance, 128, 7,
        [](std::size_t block, std::span<float> left, std::span<float>) {
            if (block == 0) left[20] = 0.5F;
        }, 0, delay_event);
    require(delay_instance.instance->reported_latency_frames() == 288U,
            "plugin delay change was not included in total reported pipeline latency");
    const auto delayed_peak = peakIndex(delay_capture.left);
    require(delayed_peak >= 256U + 32U + 20U - 1U &&
            delayed_peak <= 256U + 32U + 20U + 1U,
            "delayed impulse did not move with the reported plugin latency change");
    requireNear(delay_capture.left[256U + 32U + 20U], 0.4F, 1.0e-5F,
                "latency-changing delay event altered the impulse gain");

    ph::RuntimeOptions dynamic_options;
    dynamic_options.quantum_frames = 128;
    dynamic_options.test_fault = ph::WorkerFault::report_dynamic_latency;
    dynamic_options.fault_after_sequence = 3;
    dynamic_options.request_deadline = 100ms;
    auto dynamic = ready.host.create_instance(ready.approval, ready.scan.candidate, dynamic_options);
    require(dynamic.error == ph::Error::ok && dynamic.instance,
            "could not create instance for worker-reported latency change");
    const auto dynamic_capture = runPaced(*dynamic.instance, 128, 9,
        [](std::size_t, std::span<float> left, std::span<float> right) {
            std::fill(left.begin(), left.end(), 0.02F);
            std::fill(right.begin(), right.end(), -0.03F);
        });
    require(dynamic.instance->reported_latency_frames() == 320U,
            "worker-reported dynamic latency was not reflected in total delay");
    require(std::any_of(dynamic_capture.results.begin(), dynamic_capture.results.end(),
                        [](const ph::ProcessResult& r) { return r.latency_changed; }),
            "dynamic latency change was not surfaced in a process result");
    std::cout << "PASS timed-parameter/stateful-delay/dynamic-latency\n";
}

void testInvalidAndMissingState(ApprovedHost& ready) {
    ph::RuntimeOptions options;
    options.initial_gain = 0.37F;
    auto created = ready.host.create_instance(ready.approval, ready.scan.candidate, options);
    require(created.error == ph::Error::ok && created.instance,
            "could not create instance for state validation test");
    auto& instance = *created.instance;
    const auto before = instance.snapshot(500ms);
    require(before.error == ph::Error::ok, "worker state snapshot failed");
    requireNear(before.state.gain, 0.37F, 1.0e-6F, "snapshot did not preserve runtime gain");

    ph::StateSnapshot missing{};
    require(instance.restore(missing, 500ms) == ph::Error::state_rejected,
            "missing state was not explicitly rejected");
    ph::StateSnapshot wrong_version = before.state;
    wrong_version.version[0] = wrong_version.version[0] == '1' ? '2' : '1';
    require(instance.restore(wrong_version, 500ms) == ph::Error::state_rejected,
            "wrong-version serialized state was not rejected");
    require(instance.running(), "invalid/missing state made the instance non-inert");
    const auto after = instance.snapshot(500ms);
    require(after.error == ph::Error::ok, "worker did not remain usable after rejected state");
    requireNear(after.state.gain, 0.37F, 1.0e-6F,
                "rejected state changed the live instance parameters");
    std::cout << "PASS wrong-version/missing-state-inert\n";
}

void testNonfiniteAndBoundedFaults(ApprovedHost& ready) {
    const auto baseline_children = directChildren();
    for (const auto& [fault, expected_error] : {
             std::pair{ph::WorkerFault::crash_during_process, ph::Error::worker_crashed},
             std::pair{ph::WorkerFault::hang_during_process, ph::Error::timed_out}}) {
        ph::RuntimeOptions options;
        options.quantum_frames = 128;
        options.test_fault = fault;
        options.fault_after_sequence = 3;
        options.request_deadline = 40ms;
        auto created = ready.host.create_instance(ready.approval, ready.scan.candidate, options);
        require(created.error == ph::Error::ok && created.instance,
                "could not create fault-injection worker");
        auto& instance = *created.instance;
        const pid_t pid = static_cast<pid_t>(instance.worker_pid());
        requireLiveWorker(pid, "fault-injection instance did not launch a real worker process");
        const auto capture = runPaced(instance, 128, 10,
            [](std::size_t block, std::span<float> left, std::span<float> right) {
                const float level = 0.05F + static_cast<float>(block % 3U) * 0.025F;
                std::fill(left.begin(), left.end(), level);
                std::fill(right.begin(), right.end(), -level);
            });
        const auto deadline = Clock::now() + 2s;
        while (instance.running() && Clock::now() < deadline) std::this_thread::sleep_for(1ms);
        require(!instance.running(), fault == ph::WorkerFault::hang_during_process
                    ? "hung worker was not killed by its bounded watchdog"
                    : "crashed worker was reported as running");
        waitForExit(pid);
        require(capture.timing.maxCall() < 200'000'000ULL,
                "process() waited on a failed/hung worker beyond its generous hard ceiling");
        for (float sample : capture.left) require(std::isfinite(sample), "fault path emitted non-finite left audio");
        for (float sample : capture.right) require(std::isfinite(sample), "fault path emitted non-finite right audio");
        const auto last_error = capture.results.back().error;
        require(last_error == ph::Error::ok || last_error == expected_error ||
                last_error == ph::Error::stale_response || last_error == ph::Error::unavailable,
                "fault did not produce a bounded structured process result");
        created.instance.reset();
        require(directChildren() == baseline_children, "faulted worker cleanup left a child process behind");
    }

    ph::RuntimeOptions nan_options;
    nan_options.quantum_frames = 128;
    nan_options.test_fault = ph::WorkerFault::non_finite_output;
    nan_options.fault_after_sequence = 3;
    nan_options.request_deadline = 100ms;
    auto nan = ready.host.create_instance(ready.approval, ready.scan.candidate, nan_options);
    require(nan.error == ph::Error::ok && nan.instance, "could not create non-finite-output fixture");
    auto& instance = *nan.instance;
    const pid_t pid = static_cast<pid_t>(instance.worker_pid());
    requireLiveWorker(pid, "non-finite-output fixture is not a real worker process");
    const auto capture = runPaced(instance, 128, 10,
        [](std::size_t, std::span<float> left, std::span<float> right) {
            std::fill(left.begin(), left.end(), 0.15F);
            std::fill(right.begin(), right.end(), -0.1F);
        });
    for (float sample : capture.left) require(std::isfinite(sample), "NaN escaped into left output");
    for (float sample : capture.right) require(std::isfinite(sample), "NaN escaped into right output");
    require(std::all_of(capture.left.begin(), capture.left.end(),
                        [](float value) { return std::abs(value) <= 0.151F; }),
            "NaN fault fallback unexpectedly boosted left output");
    require(std::all_of(capture.right.begin(), capture.right.end(),
                        [](float value) { return std::abs(value) <= 0.101F; }),
            "NaN fault fallback unexpectedly boosted right output");
    const bool nonfinite_reported = std::any_of(capture.results.begin(), capture.results.end(),
        [](const ph::ProcessResult& result) { return result.error == ph::Error::non_finite_output; });
    require(nonfinite_reported, "non-finite worker output was not reported as a structured process fault");
    const auto deadline = Clock::now() + 2s;
    while (instance.running() && Clock::now() < deadline) std::this_thread::sleep_for(1ms);
    require(!instance.running(), "non-finite worker was not terminated by the fault watchdog");
    nan.instance.reset();
    waitForExit(pid);
    require(directChildren() == baseline_children, "non-finite worker cleanup left a child process behind");
    std::cout << "PASS crash/hang-bounded/nonfinite-safe-output\n";
}

void testSafeAlignedBypass(ApprovedHost& ready) {
    ph::RuntimeOptions options;
    options.quantum_frames = 128;
    options.test_fault = ph::WorkerFault::crash_during_process;
    options.fault_after_sequence = 5;
    options.request_deadline = 100ms;
    auto created = ready.host.create_instance(ready.approval, ready.scan.candidate, options);
    require(created.error == ph::Error::ok && created.instance,
            "could not create worker for aligned bypass test");
    auto& instance = *created.instance;
    const pid_t pid = static_cast<pid_t>(instance.worker_pid());
    requireLiveWorker(pid, "aligned bypass test does not own a real worker");

    constexpr std::size_t blocks = 13;
    constexpr std::size_t quantum = 128;
    constexpr float sample_rate = 48'000.0F;
    std::vector<float> source_left(blocks * quantum);
    std::vector<float> source_right(blocks * quantum);
    for (std::size_t frame = 0; frame < source_left.size(); ++frame) {
        const float phase = 2.0F * std::numbers::pi_v<float> * 997.0F *
                            static_cast<float>(frame) / sample_rate;
        source_left[frame] = 0.2F * std::sin(phase);
        source_right[frame] = -0.15F * std::sin(phase);
    }
    const auto capture = runPaced(instance, 128, blocks,
        [&](std::size_t block, std::span<float> left, std::span<float> right) {
            const auto offset = block * quantum;
            std::copy_n(source_left.begin() + static_cast<std::ptrdiff_t>(offset), quantum, left.begin());
            std::copy_n(source_right.begin() + static_cast<std::ptrdiff_t>(offset), quantum, right.begin());
        });
    const auto deadline = Clock::now() + 2s;
    while (instance.running() && Clock::now() < deadline) std::this_thread::sleep_for(1ms);
    require(!instance.running(), "crash fixture did not reach the safe bypass state");
    waitForExit(pid);

    float maximum_output = 0.0F;
    float maximum_step = 0.0F;
    for (std::size_t i = 0; i < capture.left.size(); ++i) {
        require(std::isfinite(capture.left[i]) && std::isfinite(capture.right[i]),
                "aligned bypass emitted non-finite output");
        maximum_output = std::max({maximum_output, std::abs(capture.left[i]),
                                   std::abs(capture.right[i])});
        if (i != 0) {
            maximum_step = std::max(maximum_step, std::abs(capture.left[i] - capture.left[i - 1U]));
            maximum_step = std::max(maximum_step, std::abs(capture.right[i] - capture.right[i - 1U]));
        }
    }
    require(maximum_output <= 0.2001F, "safe bypass caused an output gain jump above the source peak");
    require(maximum_step <= 0.1F, "safe bypass caused an abrupt discontinuity instead of a safe transition");

    for (std::size_t block = 8; block < blocks; ++block) {
        const std::size_t begin = block * quantum;
        const std::size_t end = begin + quantum;
        for (std::size_t i = begin + 16U; i < end; ++i) {
            const float expected_left = source_left[i - 256U];
            const float expected_right = source_right[i - 256U];
            if (std::abs(expected_left) > 1.0e-4F) {
                const float gain = capture.left[i] / expected_left;
                require(gain >= -1.0e-4F && gain <= 0.5001F,
                        "aligned left dry fallback exceeded its fail-closed gain limit");
            } else {
                require(std::abs(capture.left[i]) < 1.0e-4F,
                        "left fallback was not aligned to dry audio near a zero crossing");
            }
            if (std::abs(expected_right) > 1.0e-4F) {
                const float gain = capture.right[i] / expected_right;
                require(gain >= -1.0e-4F && gain <= 0.5001F,
                        "aligned right dry fallback exceeded its fail-closed gain limit");
            } else {
                require(std::abs(capture.right[i]) < 1.0e-4F,
                        "right fallback was not aligned to dry audio near a zero crossing");
            }
        }
    }
    std::cout << "PASS aligned-safe-bypass/no-gain-jump\n";
}

void testBypassGainRecoveryAndMalformedResponse(ApprovedHost& ready) {
    ph::RuntimeOptions bypass_options;
    bypass_options.quantum_frames = 128;
    bypass_options.test_fault = ph::WorkerFault::crash_during_process;
    bypass_options.fault_after_sequence = 1;
    bypass_options.request_deadline = 100ms;
    auto bypass = ready.host.create_instance(ready.approval, ready.scan.candidate, bypass_options);
    require(bypass.error == ph::Error::ok && bypass.instance,
            "could not create the early-crash bypass recovery fixture");
    const pid_t bypass_pid = static_cast<pid_t>(bypass.instance->worker_pid());
    const auto recovered = runPaced(*bypass.instance, 128, 12,
        [](std::size_t, std::span<float> left, std::span<float> right) {
            std::fill(left.begin(), left.end(), 0.2F);
            std::fill(right.begin(), right.end(), -0.1F);
        });
    require(std::none_of(recovered.results.begin(), recovered.results.end(),
                         [](const ph::ProcessResult& result) { return result.wet_output; }),
            "early-crash fixture unexpectedly produced wet output");
    float previous_gain = 0.0F;
    float last_gain = 0.0F;
    for (std::size_t frame = 0; frame < recovered.left.size(); ++frame) {
        if (frame < 256U) {
            require(std::abs(recovered.left[frame]) < 1.0e-6F &&
                    std::abs(recovered.right[frame]) < 1.0e-6F,
                    "early-crash bypass violated the declared pipeline alignment");
            continue;
        }
        const float left_gain = recovered.left[frame] / 0.2F;
        const float right_gain = recovered.right[frame] / -0.1F;
        require(left_gain >= -1.0e-5F && left_gain <= 0.5001F &&
                right_gain >= -1.0e-5F && right_gain <= 0.5001F,
                "recovery bypass exceeded its bounded gain");
        require(std::abs(left_gain - right_gain) < 1.0e-4F,
                "recovery bypass changed stereo gain asymmetrically");
        require(left_gain + 1.0e-5F >= previous_gain &&
                left_gain - previous_gain <= 0.0011F,
                "bypass gain did not recover monotonically with a bounded slew");
        previous_gain = left_gain;
        last_gain = left_gain;
    }
    require(last_gain >= 0.49F,
            "bypass gain remained stuck at zero after an early worker failure");
    const auto bypass_deadline = Clock::now() + 2s;
    while (bypass.instance->running() && Clock::now() < bypass_deadline)
        std::this_thread::sleep_for(1ms);
    require(!bypass.instance->running(), "early-crash worker was not reaped");
    bypass.instance.reset();
    waitForExit(bypass_pid);

    ph::RuntimeOptions malformed_options;
    malformed_options.quantum_frames = 128;
    malformed_options.test_fault = ph::WorkerFault::malformed_audio_response;
    malformed_options.fault_after_sequence = 1;
    malformed_options.request_deadline = 100ms;
    auto malformed = ready.host.create_instance(ready.approval, ready.scan.candidate, malformed_options);
    require(malformed.error == ph::Error::ok && malformed.instance,
            "could not create malformed-response protocol fixture");
    const pid_t malformed_pid = static_cast<pid_t>(malformed.instance->worker_pid());
    const auto malformed_capture = runPaced(*malformed.instance, 128, 12,
        [](std::size_t, std::span<float> left, std::span<float> right) {
            std::fill(left.begin(), left.end(), 0.1F);
            std::fill(right.begin(), right.end(), -0.1F);
        });
    require(std::any_of(malformed_capture.results.begin(), malformed_capture.results.end(),
                        [](const ph::ProcessResult& result) {
                            return result.error == ph::Error::protocol_mismatch;
                        }),
            "malformed audio-slot response was misreported as a timeout");
    for (float sample : malformed_capture.left)
        require(std::isfinite(sample) && std::abs(sample) <= 0.1001F,
                "malformed-response bypass emitted unsafe left audio");
    for (float sample : malformed_capture.right)
        require(std::isfinite(sample) && std::abs(sample) <= 0.1001F,
                "malformed-response bypass emitted unsafe right audio");
    const auto malformed_deadline = Clock::now() + 2s;
    while (malformed.instance->running() && Clock::now() < malformed_deadline)
        std::this_thread::sleep_for(1ms);
    require(!malformed.instance->running(), "protocol-fault worker was not terminated");
    malformed.instance.reset();
    waitForExit(malformed_pid);
    std::cout << "PASS bypass-gain-recovery/malformed-response-classification\n";
}

void testRestartRestoreAndStaleEpoch(ApprovedHost& ready) {
    ph::RuntimeOptions options;
    options.quantum_frames = 128;
    options.initial_gain = 0.37F;
    options.request_deadline = 100ms;
    auto created = ready.host.create_instance(ready.approval, ready.scan.candidate, options);
    require(created.error == ph::Error::ok && created.instance,
            "could not create worker for restart/state test");
    auto& instance = *created.instance;
    const auto saved = instance.snapshot(500ms);
    require(saved.error == ph::Error::ok, "pre-restart state snapshot failed");
    const pid_t old_pid = static_cast<pid_t>(instance.worker_pid());
    const auto old_epoch = instance.epoch();
    requireLiveWorker(old_pid, "restart test did not launch a real worker");

    // Abruptly fail only this owned test worker, then use the public explicit restart API.
    require(::kill(old_pid, SIGKILL) == 0, "could not terminate the owned synthetic worker for restart test");
    const auto failed_deadline = Clock::now() + 2s;
    while (instance.running() && Clock::now() < failed_deadline) std::this_thread::sleep_for(1ms);
    require(!instance.running(), "externally killed worker was still reported as running");
    waitForExit(old_pid);
    require(instance.restart() == ph::Error::ok, "explicit restart did not recover worker process");
    const pid_t new_pid = static_cast<pid_t>(instance.worker_pid());
    require(new_pid > 0 && new_pid != old_pid, "restart did not create a fresh worker process");
    requireLiveWorker(new_pid, "restarted worker PID is not the owned fixed executable");
    require(instance.epoch() > old_epoch, "restart did not advance the audio epoch");
    require(instance.restore(saved.state, 500ms) == ph::Error::ok,
            "saved state could not be restored after explicit worker restart");
    const auto restored = instance.snapshot(500ms);
    require(restored.error == ph::Error::ok, "post-restart snapshot failed");
    requireNear(restored.state.gain, 0.37F, 1.0e-6F, "restart/restore did not preserve gain state");

    const auto pulse = runPaced(instance, 128, 6,
        [](std::size_t block, std::span<float> left, std::span<float> right) {
            if (block == 0) {
                left[20] = 0.5F;
                right[30] = -0.25F;
            }
        });
    requireNear(pulse.left[256U + 20U], 0.185F, 1.0e-5F,
                "restored gain was not used by the restarted process");
    requireNear(pulse.right[256U + 30U], -0.0925F, 1.0e-5F,
                "restored state was not independent across stereo channels");

    ph::RuntimeOptions stale_options;
    stale_options.quantum_frames = 128;
    stale_options.test_fault = ph::WorkerFault::hang_during_process;
    stale_options.fault_after_sequence = 6;
    stale_options.request_deadline = 50ms;
    auto stale_created = ready.host.create_instance(ready.approval, ready.scan.candidate, stale_options);
    require(stale_created.error == ph::Error::ok && stale_created.instance,
            "could not create delayed-result fixture");
    auto& stale = *stale_created.instance;
    const auto stale_epoch = stale.epoch();
    const pid_t stale_pid = static_cast<pid_t>(stale.worker_pid());
    requireLiveWorker(stale_pid, "stale-result fixture does not own a real worker");
    const auto old_audio = runPaced(stale, 128, 8,
        [](std::size_t block, std::span<float> left, std::span<float> right) {
            const float level = 0.2F + static_cast<float>(block % 3U) * 0.1F;
            std::fill(left.begin(), left.end(), level);
            std::fill(right.begin(), right.end(), -level);
        });
    (void)old_audio;
    const auto stale_deadline = Clock::now() + 2s;
    while (stale.running() && Clock::now() < stale_deadline) std::this_thread::sleep_for(1ms);
    require(!stale.running(), "processing hang did not time out before stale-epoch restart");
    waitForExit(stale_pid);
    require(stale.restart() == ph::Error::ok, "stale-result worker restart failed");
    const pid_t fresh_pid = static_cast<pid_t>(stale.worker_pid());
    requireLiveWorker(fresh_pid, "stale-result restart did not launch a new child process");
    require(stale.epoch() > stale_epoch, "stale-result restart did not advance epoch");
    const auto silence = runPaced(stale, 128, 5,
        [](std::size_t, std::span<float>, std::span<float>) {});
    require(std::all_of(silence.left.begin(), silence.left.end(),
                        [](float sample) { return std::isfinite(sample) && std::abs(sample) < 1.0e-6F; }),
            "stale delayed left audio from an older epoch was replayed after restart");
    require(std::all_of(silence.right.begin(), silence.right.end(),
                        [](float sample) { return std::isfinite(sample) && std::abs(sample) < 1.0e-6F; }),
            "stale delayed right audio from an older epoch was replayed after restart");
    std::cout << "PASS restart/state-restore/stale-epoch-discard\n";
}

void testIndependentConcurrentInstances(ApprovedHost& ready) {
    ph::RuntimeOptions a_options;
    a_options.quantum_frames = 128;
    a_options.initial_gain = 0.5F;
    a_options.request_deadline = 100ms;
    ph::RuntimeOptions b_options = a_options;
    b_options.initial_gain = 1.5F;
    auto a = ready.host.create_instance(ready.approval, ready.scan.candidate, a_options);
    auto b = ready.host.create_instance(ready.approval, ready.scan.candidate, b_options);
    require(a.error == ph::Error::ok && a.instance && b.error == ph::Error::ok && b.instance,
            "could not create independent concurrent instances");
    const pid_t pid_a = static_cast<pid_t>(a.instance->worker_pid());
    const pid_t pid_b = static_cast<pid_t>(b.instance->worker_pid());
    requireLiveWorker(pid_a, "first concurrent instance has no real worker process");
    requireLiveWorker(pid_b, "second concurrent instance has no real worker process");
    require(pid_a != pid_b, "independent instances unexpectedly share one worker process");

    Capture capture_a, capture_b;
    std::exception_ptr error_a, error_b;
    std::thread thread_a([&] {
        try {
            capture_a = runPaced(*a.instance, 128, 7,
                [](std::size_t block, std::span<float> left, std::span<float> right) {
                    if (block == 0) { left[17] = 0.2F; right[41] = -0.4F; }
                });
        } catch (...) { error_a = std::current_exception(); }
    });
    std::thread thread_b([&] {
        try {
            capture_b = runPaced(*b.instance, 128, 7,
                [](std::size_t block, std::span<float> left, std::span<float> right) {
                    if (block == 0) { left[17] = 0.2F; right[41] = -0.4F; }
                });
        } catch (...) { error_b = std::current_exception(); }
    });
    thread_a.join();
    thread_b.join();
    if (error_a) std::rethrow_exception(error_a);
    if (error_b) std::rethrow_exception(error_b);
    requireNear(capture_a.left[256U + 17U], 0.1F, 1.0e-5F,
                "first instance output was contaminated by the concurrent peer");
    requireNear(capture_a.right[256U + 41U], -0.2F, 1.0e-5F,
                "first instance right channel was cross-contaminated");
    requireNear(capture_b.left[256U + 17U], 0.3F, 1.0e-5F,
                "second instance output did not retain its independent gain");
    requireNear(capture_b.right[256U + 41U], -0.6F, 1.0e-5F,
                "second instance stereo state was not independent");
    a.instance.reset();
    b.instance.reset();
    waitForExit(pid_a);
    waitForExit(pid_b);
    std::cout << "PASS independent-concurrent-instances\n";
}

void testControlThreadWorkerLifetime(ApprovedHost& ready) {
    ph::RuntimeOptions options;
    options.quantum_frames = 128;
    options.initial_gain = 0.5F;
    options.request_deadline = 100ms;
    ph::InstanceResult created{};
    std::thread creator([&] {
        created = ready.host.create_instance(ready.approval, ready.scan.candidate, options);
    });
    creator.join();
    require(created.error == ph::Error::ok && created.instance,
            "short-lived control thread could not create a worker instance");
    auto& instance = *created.instance;
    const pid_t first_pid = static_cast<pid_t>(instance.worker_pid());
    requireLiveWorker(first_pid, "created instance lost its worker when the control thread exited");
    const auto first_audio = runPaced(instance, 128, 6,
        [](std::size_t block, std::span<float> left, std::span<float> right) {
            if (block == 0) {
                left[20] = 0.2F;
                right[30] = -0.4F;
            }
        });
    requireNear(first_audio.left[256U + 20U], 0.1F, 1.0e-5F,
                "caller thread could not use the worker after creator-thread exit");
    requireNear(first_audio.right[256U + 30U], -0.2F, 1.0e-5F,
                "post-creation worker use changed stereo routing");

    ph::Error restart_result = ph::Error::unavailable;
    std::thread restarter([&] { restart_result = instance.restart(); });
    restarter.join();
    require(restart_result == ph::Error::ok,
            "short-lived control thread could not restart the worker");
    const pid_t restarted_pid = static_cast<pid_t>(instance.worker_pid());
    require(restarted_pid > 0 && restarted_pid != first_pid,
            "control-thread restart did not replace the worker process");
    requireLiveWorker(restarted_pid, "restarted worker died with its creator thread");
    waitForExit(first_pid);
    const auto restarted_audio = runPaced(instance, 128, 6,
        [](std::size_t block, std::span<float> left, std::span<float> right) {
            if (block == 0) {
                left[40] = 0.2F;
                right[50] = -0.4F;
            }
        });
    requireNear(restarted_audio.left[256U + 40U], 0.1F, 1.0e-5F,
                "caller thread could not use the restarted worker after control-thread exit");
    requireNear(restarted_audio.right[256U + 50U], -0.2F, 1.0e-5F,
                "restarted worker lost its state after creator-thread exit");
    require(instance.running(), "healthy worker stopped after its short-lived control thread exited");
    std::cout << "PASS worker-lifetime-independent-of-control-thread\n";
}

void testConcurrentProducerRestartRace(ApprovedHost& ready) {
    const auto baseline_children = directChildren();
    ph::RuntimeOptions options;
    options.quantum_frames = 64;
    options.initial_gain = 0.5F;
    options.request_deadline = 150ms;
    auto created = ready.host.create_instance(ready.approval, ready.scan.candidate, options);
    require(created.error == ph::Error::ok && created.instance,
            "could not create worker for concurrent process/restart race");
    auto& instance = *created.instance;
    const pid_t initial_pid = static_cast<pid_t>(instance.worker_pid());
    requireLiveWorker(initial_pid, "race test did not start a real worker process");
    const auto initial_epoch = instance.epoch();
    require(initial_epoch != 0, "race test started with an invalid epoch");

    struct SeenInput {
        std::uint64_t epoch{};
        std::uint64_t sequence{};
        float level{};
    };
    std::array<SeenInput, 16> seen{};
    std::atomic<bool> stop{false};
    std::atomic<bool> restart_active{false};
    std::atomic<bool> force_callback{false};
    std::atomic<bool> callback_armed{false};
    std::atomic<bool> release_callback{false};
    std::atomic<bool> zero_validation{false};
    std::atomic<float> input_level{0.08F};
    std::atomic<std::uint64_t> completed_epoch{initial_epoch};
    std::atomic<std::uint64_t> recovered_wet_epoch{0};
    std::atomic<std::uint64_t> callbacks{};
    std::atomic<std::uint64_t> overlap_callbacks{};
    std::atomic<std::uint64_t> zero_callbacks{};
    std::atomic<std::uint64_t> gate_closed_callbacks{};
    std::atomic<std::uint64_t> bad_silence{};
    std::atomic<std::uint64_t> bad_finite{};
    std::atomic<std::uint64_t> bad_bound{};
    std::atomic<std::uint64_t> bad_latency{};
    std::atomic<std::uint64_t> bad_epoch{};
    std::atomic<std::uint64_t> old_epoch_results{};
    std::atomic<std::uint64_t> bad_wet_signal{};
    std::atomic<std::uint64_t> structural_errors{};
    std::atomic<std::uint64_t> callback_deadline_misses{};
    std::atomic<std::uint64_t> max_process_ns{};

    const auto callback_period = std::chrono::nanoseconds(1'333'333);
    std::thread producer([&] {
        std::array<float, ph::kMaximumQuantumFrames> in_left{};
        std::array<float, ph::kMaximumQuantumFrames> in_right{};
        std::array<float, ph::kMaximumQuantumFrames> out_left{};
        std::array<float, ph::kMaximumQuantumFrames> out_right{};
        auto next_callback = Clock::now();
        std::uint64_t last_observed_epoch = initial_epoch;
        while (!stop.load(std::memory_order_acquire)) {
            const bool forced = force_callback.exchange(false, std::memory_order_acq_rel);
            if (forced) {
                callback_armed.store(true, std::memory_order_release);
                while (!release_callback.load(std::memory_order_acquire) &&
                       !stop.load(std::memory_order_acquire))
                    std::this_thread::yield();
                callback_armed.store(false, std::memory_order_release);
                release_callback.store(false, std::memory_order_release);
            } else if (restart_active.load(std::memory_order_acquire)) {
                std::this_thread::sleep_for(200us);
            } else {
                next_callback += callback_period;
                std::this_thread::sleep_until(next_callback);
                if (Clock::now() > next_callback + callback_period)
                    next_callback = Clock::now();
            }
            if (stop.load(std::memory_order_acquire)) break;

            const float level = input_level.load(std::memory_order_acquire);
            std::fill_n(in_left.begin(), 64, level);
            std::fill_n(in_right.begin(), 64, -0.5F * level);
            std::fill_n(out_left.begin(), 64, 0.0F);
            std::fill_n(out_right.begin(), 64, 0.0F);
            const bool restart_before = restart_active.load(std::memory_order_acquire);
            const auto epoch_before = instance.epoch();
            const auto latency_before = instance.reported_latency_frames();
            const auto call_start = Clock::now();
            const auto result = instance.process(
                std::span<const float>(in_left.data(), 64),
                std::span<const float>(in_right.data(), 64),
                std::span<float>(out_left.data(), 64),
                std::span<float>(out_right.data(), 64));
            const auto call_end = Clock::now();
            const bool restart_after = restart_active.load(std::memory_order_acquire);
            const auto elapsed_ns = static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(call_end - call_start).count());
            auto maximum = max_process_ns.load(std::memory_order_relaxed);
            while (maximum < elapsed_ns &&
                   !max_process_ns.compare_exchange_weak(maximum, elapsed_ns,
                       std::memory_order_relaxed, std::memory_order_relaxed)) {}
            if (elapsed_ns > static_cast<std::uint64_t>(callback_period.count()))
                callback_deadline_misses.fetch_add(1, std::memory_order_relaxed);

            const auto epoch_after = instance.epoch();
            const auto latency_after = instance.reported_latency_frames();
            if (epoch_before < last_observed_epoch || epoch_after < epoch_before ||
                result.epoch == 0 || result.epoch > epoch_after)
                bad_epoch.fetch_add(1, std::memory_order_relaxed);
            last_observed_epoch = std::max(last_observed_epoch, epoch_after);
            for (const auto latency : {latency_before, result.latency_frames, latency_after}) {
                if (latency != 0 && (latency < 128U ||
                    latency > 128U + ph::kMaximumPluginLatencyFrames))
                    bad_latency.fetch_add(1, std::memory_order_relaxed);
            }
            if (result.error == ph::Error::invalid_argument ||
                result.error == ph::Error::protocol_mismatch ||
                result.error == ph::Error::queue_full ||
                result.error == ph::Error::non_finite_output)
                structural_errors.fetch_add(1, std::memory_order_relaxed);

            for (std::size_t frame = 0; frame < 64; ++frame) {
                if (!std::isfinite(out_left[frame]) || !std::isfinite(out_right[frame]))
                    bad_finite.fetch_add(1, std::memory_order_relaxed);
                if (std::abs(out_left[frame]) > 0.201F || std::abs(out_right[frame]) > 0.201F)
                    bad_bound.fetch_add(1, std::memory_order_relaxed);
            }

            const auto mark_index = static_cast<std::size_t>(result.input_sequence % seen.size());
            if (result.input_sequence != 0)
                seen[mark_index] = SeenInput{result.epoch, result.input_sequence, level};
            if (result.output_sequence != 0 && result.wet_output) {
                const auto& source = seen[static_cast<std::size_t>(result.output_sequence % seen.size())];
                if (source.epoch != result.epoch || source.sequence != result.output_sequence) {
                    bad_wet_signal.fetch_add(1, std::memory_order_relaxed);
                } else if (source.level > 0.0F) {
                    const float expected_left = source.level * 0.5F;
                    const float expected_right = -source.level * 0.25F;
                    bool exact = true;
                    for (std::size_t frame = 0; frame < 64; ++frame) {
                        exact &= std::abs(out_left[frame] - expected_left) <= 1.0e-5F;
                        exact &= std::abs(out_right[frame] - expected_right) <= 1.0e-5F;
                    }
                    if (exact) {
                        auto recovered = recovered_wet_epoch.load(std::memory_order_relaxed);
                        while (recovered < result.epoch &&
                               !recovered_wet_epoch.compare_exchange_weak(recovered, result.epoch,
                                   std::memory_order_release, std::memory_order_relaxed)) {}
                    } else {
                        bad_wet_signal.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }

            const auto completed = completed_epoch.load(std::memory_order_acquire);
            if (completed != 0 && result.epoch < completed)
                old_epoch_results.fetch_add(1, std::memory_order_relaxed);
            const bool overlap = restart_before || restart_after;
            if (overlap) overlap_callbacks.fetch_add(1, std::memory_order_relaxed);
            if (result.error == ph::Error::unavailable) {
                gate_closed_callbacks.fetch_add(1, std::memory_order_relaxed);
                bool silent = true;
                for (std::size_t frame = 0; frame < 64; ++frame)
                    silent &= std::abs(out_left[frame]) < 1.0e-6F &&
                              std::abs(out_right[frame]) < 1.0e-6F;
                if (!silent) bad_silence.fetch_add(1, std::memory_order_relaxed);
                else zero_callbacks.fetch_add(1, std::memory_order_relaxed);
            }
            if (zero_validation.load(std::memory_order_acquire) || overlap) {
                bool silent = true;
                for (std::size_t frame = 0; frame < 64; ++frame)
                    silent &= std::abs(out_left[frame]) < 1.0e-6F &&
                              std::abs(out_right[frame]) < 1.0e-6F;
                if (!silent) bad_silence.fetch_add(1, std::memory_order_relaxed);
                else zero_callbacks.fetch_add(1, std::memory_order_relaxed);
            }
            callbacks.fetch_add(1, std::memory_order_release);
        }
    });
    struct ProducerJoin {
        std::atomic<bool>& stop;
        std::thread& thread;
        ~ProducerJoin() {
            stop.store(true, std::memory_order_release);
            if (thread.joinable()) thread.join();
        }
    } join{stop, producer};

    auto waitFor = [](auto&& predicate, std::chrono::milliseconds timeout,
                      std::string_view message) {
        const auto deadline = Clock::now() + timeout;
        while (!predicate() && Clock::now() < deadline) std::this_thread::sleep_for(100us);
        require(predicate(), message);
    };
    std::uint64_t target_epoch = initial_epoch;
    waitFor([&] { return recovered_wet_epoch.load(std::memory_order_acquire) >= target_epoch; },
            2s, "initial worker did not recover wet audio in the producer thread");

    constexpr unsigned restart_count = 24;
    for (unsigned restart_index = 0; restart_index < restart_count; ++restart_index) {
        const pid_t old_pid = static_cast<pid_t>(instance.worker_pid());
        requireLiveWorker(old_pid, "restart race lost its current real worker before restart");
        input_level.store(0.0F, std::memory_order_release);
        const auto flush_target = callbacks.load(std::memory_order_acquire) + 4U;
        waitFor([&] { return callbacks.load(std::memory_order_acquire) >= flush_target; },
                2s, "producer did not flush the aligned pipeline to silence");
        zero_validation.store(true, std::memory_order_release);

        force_callback.store(true, std::memory_order_release);
        waitFor([&] { return callback_armed.load(std::memory_order_acquire); },
                2s, "producer did not arm a callback for restart overlap");
        restart_active.store(true, std::memory_order_release);
        release_callback.store(true, std::memory_order_release);
        const auto restart_result = instance.restart();
        const auto new_epoch = instance.epoch();
        completed_epoch.store(new_epoch, std::memory_order_release);
        restart_active.store(false, std::memory_order_release);
        require(restart_result == ph::Error::ok, "concurrent explicit restart failed");
        require(new_epoch > target_epoch, "concurrent restart did not rotate the epoch");
        const pid_t new_pid = static_cast<pid_t>(instance.worker_pid());
        require(new_pid > 0 && new_pid != old_pid, "concurrent restart did not turn over the worker PID");
        requireLiveWorker(new_pid, "concurrent restart PID is not a live fixed worker");
        require(instance.reported_latency_frames() == 128U,
                "restarted fixed-quantum instance reported an invalid latency");
        waitForExit(old_pid);
        auto expected_children = baseline_children;
        expected_children.insert(new_pid);
        require(directChildren() == expected_children,
                "concurrent restart leaked a worker or zombie process");

        const auto post_restart_flush = callbacks.load(std::memory_order_acquire) + 3U;
        waitFor([&] { return callbacks.load(std::memory_order_acquire) >= post_restart_flush; },
                2s, "producer did not observe bounded silence after restart returned");
        zero_validation.store(false, std::memory_order_release);
        const float new_level = 0.08F + static_cast<float>((restart_index + 1U) % 6U) * 0.01F;
        input_level.store(new_level, std::memory_order_release);
        target_epoch = new_epoch;
        waitFor([&] { return recovered_wet_epoch.load(std::memory_order_acquire) >= target_epoch; },
                2s, "new epoch did not recover wet audio after restart");
    }

    stop.store(true, std::memory_order_release);
    if (producer.joinable()) producer.join();
    const auto race_windows = overlap_callbacks.load(std::memory_order_relaxed);
    const auto closed_windows = gate_closed_callbacks.load(std::memory_order_relaxed);
    std::cout << "RACE restarts=" << restart_count
              << " producer_callbacks=" << callbacks.load(std::memory_order_relaxed)
              << " overlapping_callbacks=" << race_windows
              << " gate_closed_callbacks=" << closed_windows
              << " max_process_ns=" << max_process_ns.load(std::memory_order_relaxed)
              << " callback_deadline_misses=" << callback_deadline_misses.load(std::memory_order_relaxed)
              << " old_epoch_results=" << old_epoch_results.load(std::memory_order_relaxed) << '\n';
    require(race_windows > 0, "producer did not overlap any restart operation");
    require(closed_windows > 0, "producer never observed an admission-closed callback during restart");
    require(zero_callbacks.load(std::memory_order_relaxed) > 0,
            "restart race never observed a bounded-silence callback");
    require(bad_silence.load(std::memory_order_relaxed) == 0,
            "non-silent audio escaped during the closed-admission/zero-input window");
    require(bad_finite.load(std::memory_order_relaxed) == 0,
            "concurrent process/restart emitted non-finite audio");
    require(bad_bound.load(std::memory_order_relaxed) == 0,
            "concurrent process/restart exceeded the bounded output level");
    require(bad_latency.load(std::memory_order_relaxed) == 0,
            "concurrent public latency queries returned an out-of-range value");
    require(bad_epoch.load(std::memory_order_relaxed) == 0,
            "concurrent public epoch queries regressed or returned an impossible epoch");
    require(old_epoch_results.load(std::memory_order_relaxed) == 0,
            "process() returned an old-epoch result after restart returned");
    require(bad_wet_signal.load(std::memory_order_relaxed) == 0,
            "new epoch wet output was stale or did not recover the independent gain state");
    require(structural_errors.load(std::memory_order_relaxed) == 0,
            "restart race produced a queue/protocol/non-finite callback error");
    require(max_process_ns.load(std::memory_order_relaxed) < 100'000'000ULL,
            "callback blocked beyond the generous restart-race hard ceiling");

    const pid_t final_pid = static_cast<pid_t>(instance.worker_pid());
    created.instance.reset();
    waitForExit(final_pid);
    require(directChildren() == baseline_children,
            "concurrent restart fixture left a worker process or zombie behind");
    std::cout << "PASS concurrent-producer/restart-gate/epoch-lifetime/wet-recovery\n";
}

void testHundredFastLifecycles(ApprovedHost& ready) {
    const auto baseline_children = directChildren();
    ph::RuntimeOptions options;
    options.quantum_frames = 64;
    options.initial_gain = 1.0F;
    options.request_deadline = 250ms;
    for (unsigned lifecycle = 0; lifecycle < 100; ++lifecycle) {
        auto created = ready.host.create_instance(ready.approval, ready.scan.candidate, options);
        require(created.error == ph::Error::ok && created.instance,
                "fast lifecycle failed to create its isolated worker");
        const pid_t pid = static_cast<pid_t>(created.instance->worker_pid());
        requireLiveWorker(pid, "fast lifecycle did not start a real worker process");
        created.instance.reset();
        waitForExit(pid);
        require(directChildren() == baseline_children,
                "fast lifecycle left a child process or zombie behind");
    }
    std::cout << "PASS process-cleanup/100-fast-lifecycles\n";
}

} // namespace

int main(int argc, char** argv) {
    try {
        if (argc == 2 && std::string_view(argv[1]) == "--missing-worker-probe")
            return missingWorkerProbe();

        testScanGrantAndRealProcesses();
        testMissingWorkerInPrivateCopy();
        testParentDeathKillsWorker();
        testParentDeathKillsHungWorker();
        testHighDescriptorCollision();
        {
            ApprovedHost ready;
            testQuantumImpulseLatencyAndPacedTiming(ready);
            testTimedParameterAndLatencyChange(ready);
            testInvalidAndMissingState(ready);
            testNonfiniteAndBoundedFaults(ready);
            testSafeAlignedBypass(ready);
            testBypassGainRecoveryAndMalformedResponse(ready);
            testRestartRestoreAndStaleEpoch(ready);
            testIndependentConcurrentInstances(ready);
            testControlThreadWorkerLifetime(ready);
            testConcurrentProducerRestartRace(ready);
            testHundredFastLifecycles(ready);
        }
        std::cout << "COMPAT synthetic isolated worker=EXERCISED; CLAP=NOT TESTED; VST3=NOT TESTED; LV2=NOT TESTED; Wine/yabridge=NOT TESTED\n";
        std::cout << "RESULT PASS (synthetic fixture only; no format or hardware support claim)\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "RESULT FAIL: " << error.what() << '\n';
        return 1;
    }
}
