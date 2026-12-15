#include "divisi/plugin_host.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <string>
#include <thread>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>

using namespace std::chrono_literals;
using namespace divisi::plugin_host;

namespace {

bool check(bool condition, const char* label) {
    if (!condition) std::cerr << "plugin-host smoke failed: " << label << '\n';
    return condition;
}

bool process_gone(std::int64_t raw_pid) {
    if (raw_pid <= 0) return true;
    const auto pid = static_cast<pid_t>(raw_pid);
    for (int attempt = 0; attempt < 100; ++attempt) {
        if (::kill(pid, 0) != 0 && errno == ESRCH) return true;
        std::this_thread::sleep_for(2ms);
    }
    return false;
}

void pace(std::uint32_t quantum) {
    std::this_thread::sleep_for(std::chrono::duration<double>(
        static_cast<double>(quantum) / 48'000.0));
}

bool copy_executable(const char* source, const char* destination) {
    const int input = ::open(source, O_RDONLY | O_CLOEXEC);
    if (input < 0) return false;
    const int output = ::open(destination, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0700);
    if (output < 0) { ::close(input); return false; }
    std::array<char, 16 * 1024> buffer{};
    bool ok = true;
    for (;;) {
        const ssize_t amount = ::read(input, buffer.data(), buffer.size());
        if (amount == 0) break;
        if (amount < 0) { if (errno == EINTR) continue; ok = false; break; }
        ssize_t written = 0;
        while (written < amount) {
            const ssize_t count = ::write(output, buffer.data() + written,
                static_cast<std::size_t>(amount - written));
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) { ok = false; break; }
            written += count;
        }
        if (!ok) break;
    }
    ::close(input);
    ::close(output);
    return ok && ::chmod(destination, 0700) == 0;
}

int missing_worker_probe() {
    PluginHost host;
    const auto report = host.scan();
    const bool ok = !report.worker_available && !report.scan_succeeded && report.worker_pid == -1 &&
        !report.failures.empty() && report.failures.front().code == ScanFailureCode::worker_missing;
    return ok ? 0 : 1;
}

bool missing_worker_copy_probe(const char* self) {
    std::array<char, 64> template_path{};
    std::strcpy(template_path.data(), "/tmp/divisi-plugin-host-smoke-XXXXXX");
    char* directory = ::mkdtemp(template_path.data());
    if (!directory) return false;
    std::string copied = std::string(directory) + "/host-smoke";
    if (!copy_executable(self, copied.c_str())) {
        ::rmdir(directory);
        return false;
    }
    const pid_t child = ::fork();
    if (child == 0) {
        ::execl(copied.c_str(), copied.c_str(), "--missing-worker-probe", nullptr);
        _exit(127);
    }
    if (child < 0) {
        ::unlink(copied.c_str());
        ::rmdir(directory);
        return false;
    }
    int status = 0;
    while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {}
    ::unlink(copied.c_str());
    ::rmdir(directory);
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

bool impulse_latency(PluginHost& host, const IdentityApproval& approval,
    const Identity& identity, std::uint32_t quantum, std::uint32_t plugin_delay) {
    RuntimeOptions options{};
    options.quantum_frames = quantum;
    options.initial_gain = 1.0F;
    options.initial_delay_frames = plugin_delay;
    options.request_deadline = 500ms;
    auto created = host.create_instance(approval, identity, options);
    if (!check(created.error == Error::ok && created.instance, "create impulse instance")) return false;
    const auto pid = created.instance->worker_pid();
    const std::uint32_t expected_latency = quantum * kPipelineQuanta + plugin_delay;
    if (!check(created.instance->reported_latency_frames() == expected_latency,
            "declared pipeline plus plugin latency")) return false;

    std::array<float, kMaximumQuantumFrames> input_left{};
    std::array<float, kMaximumQuantumFrames> input_right{};
    std::array<float, kMaximumQuantumFrames> output_left{};
    std::array<float, kMaximumQuantumFrames> output_right{};
    std::array<float, kMaximumQuantumFrames * 10> observed_left{};
    std::array<float, kMaximumQuantumFrames * 10> observed_right{};
    for (std::uint32_t block = 0; block < 10; ++block) {
        input_left.fill(0.0F);
        input_right.fill(0.0F);
        if (block == 0) {
            input_left[10] = 1.0F;
            input_right[25] = 0.5F;
        }
        const auto result = created.instance->process(
            {input_left.data(), quantum}, {input_right.data(), quantum},
            {output_left.data(), quantum}, {output_right.data(), quantum});
        if (!check(result.error == Error::ok || result.error == Error::timed_out,
                "fixed-quantum callback result")) return false;
        for (std::uint32_t i = 0; i < quantum; ++i) {
            observed_left[block * quantum + i] = output_left[i];
            observed_right[block * quantum + i] = output_right[i];
        }
        pace(quantum);
    }
    const std::size_t expected_left = expected_latency + 10;
    const std::size_t expected_right = expected_latency + 25;
    const bool aligned = expected_right < observed_left.size() &&
        std::abs(observed_left[expected_left] - 1.0F) < 1.0e-6F &&
        std::abs(observed_right[expected_right] - 0.5F) < 1.0e-6F;
    created.instance.reset();
    return check(aligned, "measured impulse latency equals 2Q plus synthetic delay") &&
        check(process_gone(pid), "impulse worker reaped on RAII destruction");
}

bool run_fault(PluginHost& host, const IdentityApproval& approval, const Identity& identity,
    WorkerFault fault, const char* label) {
    RuntimeOptions options{};
    options.quantum_frames = 64;
    options.test_fault = fault;
    options.fault_after_sequence = 3;
    options.request_deadline = 40ms;
    auto created = host.create_instance(approval, identity, options);
    if (!check(created.error == Error::ok && created.instance, "fault worker starts")) return false;
    const auto pid = created.instance->worker_pid();
    std::array<float, 64> input{};
    std::array<float, 64> left{};
    std::array<float, 64> right{};
    input.fill(0.25F);
    bool finite_output = true;
    Error observed_error = Error::ok;
    for (int block = 0; block < 16; ++block) {
        const auto result = created.instance->process(input, input, left, right);
        observed_error = result.error;
        for (std::size_t i = 0; i < left.size(); ++i)
            finite_output = finite_output && std::isfinite(left[i]) && std::isfinite(right[i]);
        if (fault == WorkerFault::report_dynamic_latency &&
            created.instance->reported_latency_frames() == 64 * kPipelineQuanta + 64) break;
        if (!created.instance->running() && fault != WorkerFault::report_dynamic_latency) break;
        pace(64);
        if (fault == WorkerFault::hang_during_process && block >= 2) break;
    }
    if (fault == WorkerFault::hang_during_process) std::this_thread::sleep_for(80ms);
    if (fault == WorkerFault::non_finite_output) std::this_thread::sleep_for(10ms);
    if (fault != WorkerFault::report_dynamic_latency) {
        const auto settled = created.instance->process(input, input, left, right);
        observed_error = settled.error;
        for (std::size_t i = 0; i < left.size(); ++i)
            finite_output = finite_output && std::isfinite(left[i]) && std::isfinite(right[i]);
    }
    const bool latency_ok = fault != WorkerFault::report_dynamic_latency ||
        created.instance->reported_latency_frames() == 64 * kPipelineQuanta + 64;
    const bool stopped = fault == WorkerFault::report_dynamic_latency || !created.instance->running();
    const bool fault_observed = fault == WorkerFault::report_dynamic_latency ||
        (fault == WorkerFault::crash_during_process && observed_error == Error::worker_crashed) ||
        (fault == WorkerFault::hang_during_process && observed_error == Error::timed_out) ||
        (fault == WorkerFault::non_finite_output && observed_error == Error::non_finite_output);
    created.instance.reset();
    return check(finite_output, "fault output remains finite") &&
        check(latency_ok, "dynamic worker latency report observed") &&
        check(stopped && fault_observed, label) && check(process_gone(pid), "fault worker reaped");
}

} // namespace

int main(int argc, char** argv) {
    if (argc == 2 && std::strcmp(argv[1], "--missing-worker-probe") == 0)
        return missing_worker_probe();

    PluginHost host;
    const Identity synthetic{std::string(kSyntheticIdentity), std::string(kSyntheticVersion),
        std::string(kSyntheticStateSchema)};
    if (!check(host.create_instance({}, synthetic).error == Error::scan_required,
            "no runtime before explicit scan")) return 1;

    const auto crashed_scan = host.scan(ScanFault::crash, 150ms);
    if (!check(!crashed_scan.scan_succeeded && !crashed_scan.failures.empty() &&
            crashed_scan.failures.front().code == ScanFailureCode::worker_crashed,
            "isolated scan crash is structured") ||
        !check(process_gone(crashed_scan.worker_pid), "scan crash child reaped")) return 1;

    const auto hung_scan = host.scan(ScanFault::hang, 40ms);
    if (!check(!hung_scan.scan_succeeded && !hung_scan.failures.empty() &&
            hung_scan.failures.front().code == ScanFailureCode::timed_out,
            "isolated scan deadline") ||
        !check(process_gone(hung_scan.worker_pid), "scan timeout child killed and reaped")) return 1;

    const auto scanned = host.scan(); // Explicit retry; no automatic retry was performed.
    if (!check(scanned.scan_succeeded && scanned.worker_available &&
            scanned.candidate.id == kSyntheticIdentity && scanned.worker_pid > 0,
            "explicit scan retry discovered exact fixture") ||
        !check(process_gone(scanned.worker_pid), "scan process exited and reaped")) return 1;

    Identity project_identity = scanned.candidate;
    project_identity.version = "untrusted-project-version";
    if (!check(!host.grant_scanned_identity(scanned, project_identity).valid(),
            "project identity cannot receive scan grant")) return 1;
    auto rejected = host.create_instance({}, scanned.candidate);
    if (!check(rejected.error == Error::unapproved_identity && rejected.worker_started &&
            rejected.worker_pid > 0 && !rejected.instance,
            "fixed worker rejects project identity without grant") ||
        !check(process_gone(rejected.worker_pid), "rejected identity worker reaped")) return 1;

    const auto approval = host.grant_scanned_identity(scanned, scanned.candidate);
    if (!check(approval.valid(), "explicit exact scan grant")) return 1;
    auto changed_request = host.create_instance(approval, project_identity);
    if (!check(changed_request.error == Error::unapproved_identity && changed_request.worker_started &&
            process_gone(changed_request.worker_pid), "worker rejects changed approved identity")) return 1;

    if (!impulse_latency(host, approval, scanned.candidate, 64, 0) ||
        !impulse_latency(host, approval, scanned.candidate, 128, 0) ||
        !impulse_latency(host, approval, scanned.candidate, 256, 0) ||
        !impulse_latency(host, approval, scanned.candidate, 64, 32)) return 1;

    RuntimeOptions state_options{};
    state_options.quantum_frames = 128;
    state_options.initial_gain = 0.5F;
    state_options.request_deadline = 500ms;
    auto original = host.create_instance(approval, scanned.candidate, state_options);
    if (!check(original.error == Error::ok && original.instance, "state test instance")) return 1;
    std::array<float, 128> input{};
    std::array<float, 128> left{};
    std::array<float, 128> right{};
    input.fill(4.0F);
    const ControlEvent gain_event{64, EventType::set_gain, 1.0F};
    bool event_verified = false;
    for (int block = 0; block < 8; ++block) {
        const auto events = block == 2 ? std::span<const ControlEvent>(&gain_event, 1) :
            std::span<const ControlEvent>{};
        const auto result = original.instance->process(input, input, left, right, events);
        if (block == 4) {
            if (!check(result.wet_output, "control event output was ready")) return 1;
            if (!check(std::abs(left[0] - 2.0F) < 1.0e-6F &&
                    std::abs(left[64] - 4.0F) < 1.0e-6F,
                    "sample-offset gain event applied in worker")) return 1;
            event_verified = true;
        }
        pace(128);
    }
    if (!check(event_verified, "sample-offset event verification executed")) return 1;
    const auto snapshot = original.instance->snapshot();
    if (!check(snapshot.error == Error::ok && std::abs(snapshot.state.gain - 1.0F) < 1.0e-6F,
            "worker state snapshot")) return 1;
    StateSnapshot invalid = snapshot.state;
    invalid.version[0] = 'x';
    if (!check(original.instance->restore(invalid) == Error::state_rejected,
            "state identity/version/checksum rejection")) return 1;

    RuntimeOptions restore_options{};
    restore_options.quantum_frames = 128;
    restore_options.initial_gain = 0.25F;
    restore_options.request_deadline = 500ms;
    auto restored = host.create_instance(approval, scanned.candidate, restore_options);
    if (!check(restored.error == Error::ok && restored.instance &&
            restored.instance->restore(snapshot.state) == Error::ok,
            "state restored in a distinct process")) return 1;
    auto restored_snapshot = restored.instance->snapshot();
    if (!check(restored_snapshot.error == Error::ok &&
            std::abs(restored_snapshot.state.gain - 1.0F) < 1.0e-6F,
            "restored state read-back")) return 1;
    const auto old_pid = original.instance->worker_pid();
    const auto old_epoch = original.instance->epoch();
    if (!check(original.instance->restart() == Error::ok && original.instance->epoch() != old_epoch &&
            original.instance->worker_pid() != old_pid && process_gone(old_pid),
            "explicit restart creates and reaps real worker")) return 1;
    const auto after_restart = original.instance->snapshot();
    if (!check(after_restart.error == Error::ok && std::abs(after_restart.state.gain - 1.0F) < 1.0e-6F,
            "restart restores last available state")) return 1;
    const auto restored_pid = restored.instance->worker_pid();
    const auto restarted_pid = original.instance->worker_pid();
    restored.instance.reset();
    original.instance.reset();
    if (!check(process_gone(restored_pid) && process_gone(restarted_pid), "state workers RAII cleanup")) return 1;

    if (!run_fault(host, approval, scanned.candidate, WorkerFault::crash_during_process,
            "processing crash detected") ||
        !run_fault(host, approval, scanned.candidate, WorkerFault::hang_during_process,
            "processing timeout detected") ||
        !run_fault(host, approval, scanned.candidate, WorkerFault::non_finite_output,
            "non-finite output detected") ||
        !run_fault(host, approval, scanned.candidate, WorkerFault::report_dynamic_latency,
            "dynamic latency path completed")) return 1;

    std::array<char, 4096> self{};
    const ssize_t path_size = ::readlink("/proc/self/exe", self.data(), self.size() - 1);
    if (path_size <= 0 || static_cast<std::size_t>(path_size) >= self.size() - 1) return 1;
    self[static_cast<std::size_t>(path_size)] = '\0';
    if (!check(missing_worker_copy_probe(self.data()), "fixed sibling worker missing is fail-closed")) return 1;
    std::cout << "plugin-host isolated synthetic smoke passed\n";
    return 0;
}
