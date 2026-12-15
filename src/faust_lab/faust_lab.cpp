#include <divisi/faust_lab.hpp>

#include "internal.hpp"

#include <openssl/evp.h>
#include <nlohmann/json.hpp>

#include <linux/openat2.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <dirent.h>
#include <filesystem>
#include <limits>
#include <memory>
#include <optional>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <span>
#include <string>
#include <string_view>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>
#include <stdexcept>
#include <sys/mman.h>
#include <utility>
#include <vector>

namespace divisi {
namespace {

using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;
constexpr std::string_view kBubblewrapPath = "/usr/bin/bwrap";
constexpr std::size_t kHardMaxSourceBytes = 4096U;
constexpr std::size_t kHardMaxFrames = 960'000U;
constexpr std::size_t kHardMaxWorkerBytes = 32U * 1024U * 1024U;
constexpr std::size_t kHardMaxPacketBytes = 16U * 1024U * 1024U;
constexpr std::size_t kHardMaxParams = 4U;
constexpr std::chrono::milliseconds kHardMaxWallTime{15'000};
constexpr std::chrono::microseconds kHardMaxCpuBudget{1'000'000};
constexpr std::size_t kSandboxMemoryBytes = 512U * 1024U * 1024U;
constexpr std::size_t kStderrCap = 16U * 1024U;

[[nodiscard]] std::optional<FaustLabStatus> stopStatus(
    Clock::time_point deadline, const std::stop_token& stop) noexcept {
    switch (faust_lab_detail::stopReason(stop.stop_requested(), Clock::now() >= deadline)) {
    case faust_lab_detail::FaustLabStopReason::none:
        return std::nullopt;
    case faust_lab_detail::FaustLabStopReason::cancelled:
        return FaustLabStatus::cancelled;
    case faust_lab_detail::FaustLabStopReason::timedOut:
        return FaustLabStatus::timedOut;
    }
    return FaustLabStatus::launchFailed;
}

[[nodiscard]] int pollTimeoutMilliseconds(Clock::time_point deadline) noexcept {
    const auto remaining = deadline - Clock::now();
    if (remaining <= Clock::duration::zero()) return 0;
    const auto rounded = std::chrono::ceil<std::chrono::milliseconds>(remaining);
    return static_cast<int>(std::min<std::int64_t>(rounded.count(), 10));
}

class FileDescriptor {
public:
    FileDescriptor() = default;
    explicit FileDescriptor(int fd) noexcept : fd_(fd) {}
    ~FileDescriptor() { reset(); }
    FileDescriptor(const FileDescriptor&) = delete;
    FileDescriptor& operator=(const FileDescriptor&) = delete;
    FileDescriptor(FileDescriptor&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
    FileDescriptor& operator=(FileDescriptor&& other) noexcept {
        if (this != &other) reset(std::exchange(other.fd_, -1));
        return *this;
    }
    [[nodiscard]] int get() const noexcept { return fd_; }
    [[nodiscard]] explicit operator bool() const noexcept { return fd_ >= 0; }
    void reset(int fd = -1) noexcept { if (fd_ >= 0) (void)close(fd_); fd_ = fd; }
private:
    int fd_{-1};
};

[[nodiscard]] bool setLimit(int resource, rlim_t value) noexcept {
    const rlimit limit{value, value};
#if defined(SYS_prlimit64)
    return syscall(SYS_prlimit64, 0, resource, &limit, nullptr) == 0;
#else
    return setrlimit(resource, &limit) == 0;
#endif
}

[[nodiscard]] bool trustedRegularFile(const std::filesystem::path& path) noexcept {
    try {
        std::error_code error;
        const auto resolved = std::filesystem::canonical(path, error);
        if (error || !resolved.is_absolute()) return false;
        struct stat status{};
        if (stat(resolved.c_str(), &status) != 0 || !S_ISREG(status.st_mode) || status.st_uid != 0 ||
            (status.st_mode & (S_IWGRP | S_IWOTH)) != 0 || access(resolved.c_str(), X_OK) != 0) return false;
        std::filesystem::path current = resolved.root_path();
        const auto last = std::prev(resolved.end());
        for (auto it = std::next(resolved.begin()); it != last; ++it) {
            current /= *it;
            if (stat(current.c_str(), &status) != 0 || !S_ISDIR(status.st_mode) || status.st_uid != 0 ||
                (status.st_mode & (S_IWGRP | S_IWOTH)) != 0) return false;
        }
        return true;
    } catch (...) { return false; }
}

[[nodiscard]] bool trustedSystemFile(const std::filesystem::path& path) noexcept {
    try {
        std::error_code error;
        const auto resolved = std::filesystem::canonical(path, error);
        if (error || !resolved.is_absolute()) return false;
        struct stat status{};
        if (stat(resolved.c_str(), &status) != 0 || !S_ISREG(status.st_mode) ||
            status.st_uid != 0 || (status.st_mode & (S_IWGRP | S_IWOTH)) != 0) return false;
        std::filesystem::path current = resolved.root_path();
        const auto last = std::prev(resolved.end());
        for (auto it = std::next(resolved.begin()); it != last; ++it) {
            current /= *it;
            if (stat(current.c_str(), &status) != 0 || !S_ISDIR(status.st_mode) ||
                status.st_uid != 0 || (status.st_mode & (S_IWGRP | S_IWOTH)) != 0) return false;
        }
        return true;
    } catch (...) { return false; }
}

[[nodiscard]] std::optional<std::uint64_t> currentUidNprocLimit() noexcept;

[[nodiscard]] bool userNamespaceAvailable() noexcept {
#if !defined(CLONE_NEWUSER)
    return false;
#else
    const auto processLimit = currentUidNprocLimit();
    if (!processLimit) return false;
    const pid_t child = fork();
    if (child < 0) return false;
    if (child == 0) {
#if defined(SYS_close_range)
        if (syscall(SYS_close_range, 3U, std::numeric_limits<unsigned int>::max(), 0U) != 0) _exit(1);
#else
        _exit(1);
#endif
        if (!setLimit(RLIMIT_NPROC, static_cast<rlim_t>(*processLimit))) _exit(1);
        _exit(unshare(CLONE_NEWUSER) == 0 ? 0 : 1);
    }
    int status{};
    while (waitpid(child, &status, 0) < 0) if (errno != EINTR) return false;
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
#endif
}

[[nodiscard]] std::optional<std::uint64_t> currentRealUidTaskCount() noexcept {
    try {
        FileDescriptor proc(open("/proc", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
        if (!proc) return std::nullopt;
        const int scanFd = fcntl(proc.get(), F_DUPFD_CLOEXEC, 3);
        if (scanFd < 0) return std::nullopt;
        DIR* rawDirectory = fdopendir(scanFd);
        if (!rawDirectory) {
            (void)close(scanFd);
            return std::nullopt;
        }
        struct DirectoryCloser {
            void operator()(DIR* value) const noexcept {
                if (value != nullptr) (void)closedir(value);
            }
        };
        std::unique_ptr<DIR, DirectoryCloser> directory(rawDirectory);
        constexpr std::size_t kMaxProcesses = 100'000U;
        constexpr std::size_t kMaxStatusBytes = 8192U;
        constexpr std::size_t kMaxTotalBytes = 16U * 1024U * 1024U;
        std::size_t processCount = 0U;
        std::size_t totalBytes = 0U;
        std::uint64_t taskCount = 0U;
        const uid_t targetUid = getuid();
        for (;;) {
            errno = 0;
            const dirent* entry = readdir(directory.get());
            if (entry == nullptr) {
                if (errno != 0) return std::nullopt;
                break;
            }
            const std::string_view name(entry->d_name);
            std::uint64_t processId{};
            const auto parsedId = std::from_chars(name.data(), name.data() + name.size(), processId);
            if (parsedId.ec != std::errc{} || parsedId.ptr != name.data() + name.size() ||
                processId == 0U) continue;
            if (++processCount > kMaxProcesses) return std::nullopt;
            FileDescriptor process(openat(proc.get(), entry->d_name,
                O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
            if (!process) {
                if (errno == ENOENT || errno == ESRCH) continue;
                if (errno == EACCES) {
                    struct stat owner{};
                    if (fstatat(proc.get(), entry->d_name, &owner, 0) == 0 &&
                        faust_lab_detail::inaccessibleProcEntryIsForeign(owner.st_uid, targetUid)) continue;
                }
                return std::nullopt;
            }
            FileDescriptor status(openat(process.get(), "status", O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
            if (!status) {
                if (errno == ENOENT || errno == ESRCH) continue;
                if (errno == EACCES) {
                    struct stat owner{};
                    if (fstatat(proc.get(), entry->d_name, &owner, 0) == 0 &&
                        faust_lab_detail::inaccessibleProcEntryIsForeign(owner.st_uid, targetUid)) continue;
                }
                return std::nullopt;
            }
            std::array<char, kMaxStatusBytes> buffer{};
            std::size_t size = 0U;
            bool processGone = false;
            for (;;) {
                const ssize_t count = read(status.get(), buffer.data() + size, buffer.size() - size);
                if (count == 0) break;
                if (count < 0) {
                    if (errno == EINTR) continue;
                    if (errno == ESRCH || errno == ENOENT) {
                        processGone = true;
                        break;
                    }
                    return std::nullopt;
                }
                const auto bytes = static_cast<std::size_t>(count);
                if (bytes > buffer.size() - size || bytes > kMaxTotalBytes - totalBytes)
                    return std::nullopt;
                size += bytes;
                totalBytes += bytes;
                if (size == buffer.size()) return std::nullopt;
            }
            if (processGone) continue;
            std::string_view statusText(buffer.data(), size);
            std::uint64_t realUid = std::numeric_limits<std::uint64_t>::max();
            std::uint64_t threads = 0U;
            while (!statusText.empty()) {
                const auto newline = statusText.find('\n');
                auto line = statusText.substr(0U, newline);
                statusText = newline == std::string_view::npos
                    ? std::string_view{} : statusText.substr(newline + 1U);
                std::string_view number;
                if (line.starts_with("Uid:")) number = line.substr(4U);
                else if (line.starts_with("Threads:")) number = line.substr(8U);
                else continue;
                while (!number.empty() && (number.front() == ' ' || number.front() == '\t'))
                    number.remove_prefix(1U);
                const auto end = number.find_first_of(" \t");
                number = number.substr(0U, end);
                std::uint64_t value{};
                const auto parsed = std::from_chars(number.data(), number.data() + number.size(), value);
                if (number.empty() || parsed.ec != std::errc{} ||
                    parsed.ptr != number.data() + number.size()) return std::nullopt;
                if (line.starts_with("Uid:")) realUid = value;
                else threads = value;
            }
            if (realUid == std::numeric_limits<std::uint64_t>::max() || threads == 0U)
                return std::nullopt;
            if (realUid == static_cast<std::uint64_t>(targetUid)) {
                if (threads > std::numeric_limits<std::uint64_t>::max() - taskCount)
                    return std::nullopt;
                taskCount += threads;
            }
        }
        return taskCount;
    } catch (...) {
        return std::nullopt;
    }
}

[[nodiscard]] std::optional<std::uint64_t> currentUidNprocLimit() noexcept {
    const auto existingTasks = currentRealUidTaskCount();
    if (!existingTasks) return std::nullopt;
    rlimit inherited{};
    if (getrlimit(RLIMIT_NPROC, &inherited) != 0) return std::nullopt;
    const auto toLimitValue = [](rlim_t value) {
        return value == RLIM_INFINITY ? std::numeric_limits<std::uint64_t>::max()
                                      : static_cast<std::uint64_t>(value);
    };
    return faust_lab_detail::nprocLimitForTaskCount(
        *existingTasks, toLimitValue(inherited.rlim_cur), toLimitValue(inherited.rlim_max));
}

[[nodiscard]] int anonymousFile(const char* name, unsigned int flags = 0U) noexcept {
#if defined(SYS_memfd_create)
    return static_cast<int>(syscall(SYS_memfd_create, name, flags));
#else
    (void)name; (void)flags; errno = ENOSYS; return -1;
#endif
}

[[nodiscard]] bool writeFd(int fd, std::string_view data) noexcept {
    std::size_t offset = 0U;
    while (offset < data.size()) {
        const ssize_t n = write(fd, data.data() + offset, data.size() - offset);
        if (n > 0) offset += static_cast<std::size_t>(n);
        else if (n < 0 && errno == EINTR) continue;
        else return false;
    }
    return lseek(fd, 0, SEEK_SET) == 0;
}

[[nodiscard]] std::optional<FileDescriptor> sourceMemfd(std::string_view data) {
    FileDescriptor fd(anonymousFile("divisi-faust-source", MFD_ALLOW_SEALING | MFD_CLOEXEC));
    if (fd && fd.get() < faust_lab_detail::kFaustLabFirstSourceFd) {
        const int safeFd = faust_lab_detail::duplicateSourceFdForSandbox(fd.get());
        if (safeFd < 0) return std::nullopt;
        fd.reset(safeFd);
    }
    if (!fd || !writeFd(fd.get(), data)) return std::nullopt;
#if defined(F_ADD_SEALS) && defined(F_SEAL_SEAL)
    if (fcntl(fd.get(), F_ADD_SEALS, F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_WRITE | F_SEAL_SEAL) != 0)
        return std::nullopt;
#endif
    return std::optional<FileDescriptor>(std::move(fd));
}

[[nodiscard]] std::optional<FileDescriptor> loadSupervisorSibling() {
    std::array<char, 4096> executablePath{};
    const ssize_t length = readlink("/proc/self/exe", executablePath.data(), executablePath.size() - 1U);
    if (length <= 0 || static_cast<std::size_t>(length) >= executablePath.size() - 1U) return std::nullopt;
    std::filesystem::path executable(std::string(executablePath.data(), static_cast<std::size_t>(length)));
    if (executable.string().ends_with(" (deleted)") || executable.parent_path().empty()) return std::nullopt;
    FileDescriptor root(open("/", O_PATH | O_DIRECTORY | O_CLOEXEC));
    if (!root) return std::nullopt;
    const std::string parentPath = executable.parent_path().relative_path().string();
    open_how how{};
    how.flags = O_PATH | O_DIRECTORY | O_CLOEXEC;
    how.resolve = RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS;
    FileDescriptor parent(static_cast<int>(syscall(SYS_openat2, root.get(), parentPath.c_str(),
                                                    &how, sizeof(how))));
    if (!parent) return std::nullopt;
    struct stat directory{};
    if (fstat(parent.get(), &directory) != 0 || !S_ISDIR(directory.st_mode) ||
        (directory.st_uid != 0 && directory.st_uid != geteuid()) ||
        (directory.st_mode & (S_IWGRP | S_IWOTH)) != 0) return std::nullopt;
    constexpr char kSupervisorName[] = "divisi-faust-supervisor";
    struct stat before{};
    if (fstatat(parent.get(), kSupervisorName, &before, AT_SYMLINK_NOFOLLOW) != 0 ||
        !S_ISREG(before.st_mode) ||
        !faust_lab_detail::trustedSupervisorOwner(before.st_uid, geteuid()) ||
        (before.st_mode & (S_IWGRP | S_IWOTH)) != 0 || (before.st_mode & S_IXUSR) == 0 ||
        before.st_size < 4 || static_cast<std::uint64_t>(before.st_size) > kHardMaxWorkerBytes)
        return std::nullopt;
    FileDescriptor input(openat(parent.get(), kSupervisorName, O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
    if (!input) return std::nullopt;
    struct stat after{};
    if (fstat(input.get(), &after) != 0 || !S_ISREG(after.st_mode) ||
        after.st_dev != before.st_dev || after.st_ino != before.st_ino ||
        after.st_size != before.st_size) return std::nullopt;
    std::string binary;
    binary.reserve(static_cast<std::size_t>(after.st_size));
    std::array<char, 8192> buffer{};
    for (;;) {
        const ssize_t count = read(input.get(), buffer.data(), buffer.size());
        if (count == 0) break;
        if (count < 0) {
            if (errno == EINTR) continue;
            return std::nullopt;
        }
        if (binary.size() > kHardMaxWorkerBytes - static_cast<std::size_t>(count)) return std::nullopt;
        binary.append(buffer.data(), static_cast<std::size_t>(count));
    }
    if (binary.size() != static_cast<std::size_t>(after.st_size) || binary.size() < 4U ||
        static_cast<unsigned char>(binary[0]) != 0x7fU || binary.substr(1U, 3U) != "ELF")
        return std::nullopt;
    return sourceMemfd(binary);
}


struct SandboxReply {
    std::string stdoutBytes;
    std::size_t stderrBytes{};
    int waitStatus{};
    bool reaped{};
    bool ioFailed{};
    bool exceededOutput{};
    FaustLabStatus stopStatus{FaustLabStatus::ok};
};

[[nodiscard]] std::vector<std::string> argumentsFor(int sourceFd) {
    std::vector<std::string> args{
        std::string(kBubblewrapPath), "--die-with-parent", "--unshare-user", "--unshare-pid",
        "--unshare-net", "--unshare-ipc", "--unshare-uts", "--disable-userns",
        "--assert-userns-disabled", "--cap-drop", "ALL", "--ro-bind", "/usr", "/usr"};
    for (const std::string_view lib : {"/lib", "/lib64"}) {
        std::error_code error;
        const auto canonical = std::filesystem::canonical(lib, error);
        if (!error && canonical != "/usr")
            args.insert(args.end(), {"--ro-bind", canonical.string(), std::string(lib)});
    }
    args.insert(args.end(), {"--dir", "/etc", "--ro-bind", "/etc/ld.so.cache", "/etc/ld.so.cache"});
    args.insert(args.end(), {"--dir", "/work", "--size", "33554432", "--tmpfs", "/work",
        "--perms", "0500", "--file", std::to_string(sourceFd), "/work/supervisor",
        "--size", "67108864", "--tmpfs", "/tmp", "--proc", "/proc", "--dev", "/dev",
        "--remount-ro", "/proc", "--remount-ro", "/dev", "--remount-ro", "/",
        "--clearenv", "--setenv", "LANG", "C.UTF-8", "--setenv", "LC_ALL", "C.UTF-8",
        "--chdir", "/", "--", "/work/supervisor"});
    return args;
}

void childExec(const std::vector<char*>& argv, int inputRead, int outputWrite, int errorWrite,
               int sourceFd, std::uint32_t cpuSeconds, std::size_t memoryBytes,
               std::uint64_t processLimit,
               pid_t originalParent) noexcept {
    if (setpgid(0, 0) != 0 || prctl(PR_SET_PDEATHSIG, SIGKILL) != 0 ||
        getppid() != originalParent ||
        !setLimit(RLIMIT_CPU, static_cast<rlim_t>(cpuSeconds)) ||
        !setLimit(RLIMIT_AS, static_cast<rlim_t>(memoryBytes)) ||
        !setLimit(RLIMIT_FSIZE, static_cast<rlim_t>(kHardMaxWorkerBytes)) ||
        !setLimit(RLIMIT_CORE, 0) || !setLimit(RLIMIT_NOFILE, 16) ||
        !setLimit(RLIMIT_NPROC, static_cast<rlim_t>(processLimit)) ||
        !setLimit(RLIMIT_STACK, 16U * 1024U * 1024U)) _exit(126);
    if (dup2(inputRead, STDIN_FILENO) < 0 || dup2(outputWrite, STDOUT_FILENO) < 0 ||
        dup2(errorWrite, STDERR_FILENO) < 0 ||
        sourceFd < faust_lab_detail::kFaustLabFirstSourceFd || dup2(sourceFd, 3) < 0) _exit(126);
#if defined(SYS_close_range)
    if (syscall(SYS_close_range, 4U, std::numeric_limits<unsigned int>::max(), 0U) != 0) _exit(126);
#else
    _exit(126);
#endif
    const std::array<char*, 3> environment{
        const_cast<char*>("LANG=C.UTF-8"), const_cast<char*>("LC_ALL=C.UTF-8"), nullptr};
    execve(argv.front(), const_cast<char* const*>(argv.data()),
           const_cast<char* const*>(environment.data()));
    _exit(127);
}

void killAndReap(pid_t child, bool& reaped, int& status) noexcept {
    if (child <= 0 || reaped) return;
    (void)kill(-child, SIGKILL); (void)kill(child, SIGKILL);
    for (;;) {
        const pid_t waited = waitpid(child, &status, 0);
        if (waited == child) { reaped = true; return; }
        if (waited < 0 && errno == EINTR) continue;
        if (waited < 0 && errno == ECHILD) reaped = true;
        return;
    }
}

struct BubblewrapVersionProbe {
    FaustLabStatus status{FaustLabStatus::launchFailed};
    std::string version;
};

[[nodiscard]] BubblewrapVersionProbe queryBubblewrapVersion(
    std::uint64_t processLimit, Clock::time_point deadline, const std::stop_token& stop) {
    BubblewrapVersionProbe result;
    if (const auto stopped = stopStatus(deadline, stop)) {
        result.status = *stopped;
        return result;
    }
    int pipeFds[2]{-1, -1};
    if (pipe2(pipeFds, O_CLOEXEC) != 0) {
        if (const auto stopped = stopStatus(deadline, stop)) result.status = *stopped;
        return result;
    }
    for (int* fd : {&pipeFds[0], &pipeFds[1]}) {
        if (*fd < 3) {
            const int replacement = fcntl(*fd, F_DUPFD_CLOEXEC, 3);
            if (replacement < 0) {
                for (int value : pipeFds) if (value >= 0) (void)close(value);
                if (const auto stopped = stopStatus(deadline, stop)) result.status = *stopped;
                return result;
            }
            (void)close(*fd);
            *fd = replacement;
        }
    }
    FileDescriptor outputRead(pipeFds[0]), outputWrite(pipeFds[1]);
    if (const auto stopped = stopStatus(deadline, stop)) {
        result.status = *stopped;
        return result;
    }
    const pid_t parent = getpid();
    const pid_t child = fork();
    if (child < 0) {
        if (const auto stopped = stopStatus(deadline, stop)) result.status = *stopped;
        return result;
    }
    if (child == 0) {
        if (setpgid(0, 0) != 0 || prctl(PR_SET_PDEATHSIG, SIGKILL) != 0 ||
            getppid() != parent || !setLimit(RLIMIT_CPU, 1) ||
            !setLimit(RLIMIT_AS, 64U * 1024U * 1024U) ||
            !setLimit(RLIMIT_FSIZE, 0) || !setLimit(RLIMIT_CORE, 0) ||
            !setLimit(RLIMIT_NOFILE, 8) ||
            !setLimit(RLIMIT_NPROC, static_cast<rlim_t>(processLimit)) ||
            !setLimit(RLIMIT_STACK, 8U * 1024U * 1024U)) _exit(126);
        if (dup2(outputWrite.get(), STDOUT_FILENO) < 0) _exit(126);
#if defined(SYS_close_range)
        if (syscall(SYS_close_range, 3U, std::numeric_limits<unsigned int>::max(), 0U) != 0)
            _exit(126);
#else
        _exit(126);
#endif
        const int nullFd = open("/dev/null", O_RDWR | O_CLOEXEC);
        if (nullFd < 0 || dup2(nullFd, STDIN_FILENO) < 0 ||
            dup2(nullFd, STDERR_FILENO) < 0) _exit(126);
        if (nullFd > STDERR_FILENO) (void)close(nullFd);
        const std::array<char*, 3> environment{
            const_cast<char*>("LANG=C"), const_cast<char*>("LC_ALL=C"), nullptr};
        char* const argv[] = {const_cast<char*>(kBubblewrapPath.data()),
                              const_cast<char*>("--version"), nullptr};
        execve(argv[0], argv, const_cast<char* const*>(environment.data()));
        _exit(127);
    }
    (void)setpgid(child, child);
    outputWrite.reset();
    const int flags = fcntl(outputRead.get(), F_GETFL, 0);
    if (flags < 0 || fcntl(outputRead.get(), F_SETFL, flags | O_NONBLOCK) != 0) {
        bool reaped = false;
        int status{};
        killAndReap(child, reaped, status);
        if (const auto stopped = stopStatus(deadline, stop)) result.status = *stopped;
        return result;
    }
    constexpr std::size_t kVersionOutputCap = 128U;
    std::string output;
    output.reserve(kVersionOutputCap);
    bool eof = false;
    bool reaped = false;
    bool failed = false;
    int status{};
    while (!eof || !reaped) {
        if (const auto stopped = stopStatus(deadline, stop)) {
            result.status = *stopped;
            failed = true;
            killAndReap(child, reaped, status);
            break;
        }
        pollfd descriptor{outputRead.get(), POLLIN | POLLHUP, 0};
        const int polled = poll(&descriptor, 1U, pollTimeoutMilliseconds(deadline));
        if (polled < 0 && errno != EINTR) {
            failed = true;
            killAndReap(child, reaped, status);
            break;
        }
        if (descriptor.revents & (POLLIN | POLLHUP | POLLERR)) {
            std::array<char, 64> buffer{};
            for (;;) {
                const ssize_t count = read(outputRead.get(), buffer.data(), buffer.size());
                if (count > 0) {
                    const auto bytes = static_cast<std::size_t>(count);
                    if (bytes > kVersionOutputCap - output.size()) {
                        failed = true;
                        killAndReap(child, reaped, status);
                        break;
                    }
                    output.append(buffer.data(), bytes);
                    continue;
                }
                if (count == 0) {
                    eof = true;
                    outputRead.reset();
                } else if (errno != EAGAIN && errno != EINTR) {
                    failed = true;
                    eof = true;
                    outputRead.reset();
                    killAndReap(child, reaped, status);
                }
                break;
            }
        }
        if (failed) break;
        if (!reaped) {
            const pid_t waited = waitpid(child, &status, WNOHANG);
            if (waited == child) reaped = true;
            else if (waited < 0 && errno == ECHILD) {
                reaped = true;
                failed = true;
            }
            else if (waited < 0 && errno != EINTR) {
                failed = true;
                killAndReap(child, reaped, status);
            }
        }
        if (failed) break;
    }
    if (outputRead) outputRead.reset();
    if (const auto stopped = stopStatus(deadline, stop)) {
        result.status = *stopped;
        return result;
    }
    if (failed || !reaped || !eof || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        result.status = FaustLabStatus::launchFailed;
        return result;
    }
    const auto parsed = faust_lab_detail::bubblewrapVersionFromOutput(output);
    if (!parsed) {
        result.status = FaustLabStatus::missingDependency;
        return result;
    }
    result.status = FaustLabStatus::ok;
    result.version = *parsed;
    return result;
}

[[nodiscard]] SandboxReply runSandbox(int sourceFd,
                                      std::string_view input, std::size_t outputCap,
                                      std::uint32_t cpuSeconds, std::size_t memoryBytes,
                                      std::uint64_t processLimit,
                                      Clock::time_point deadline,
                                      const std::stop_token& stop) {
    SandboxReply reply;
    if (const auto stopped = stopStatus(deadline, stop)) {
        reply.stopStatus = *stopped;
        return reply;
    }
    if (outputCap > kHardMaxPacketBytes) { reply.ioFailed = true; return reply; }
    int inputPipe[2]{-1,-1}, outputPipe[2]{-1,-1}, errorPipe[2]{-1,-1};
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, inputPipe) != 0 ||
        pipe2(outputPipe, O_CLOEXEC) != 0 || pipe2(errorPipe, O_CLOEXEC) != 0) {
        for (int fd : {inputPipe[0],inputPipe[1],outputPipe[0],outputPipe[1],errorPipe[0],errorPipe[1]})
            if (fd >= 0) (void)close(fd);
        reply.ioFailed = true;
        if (const auto stopped = stopStatus(deadline, stop)) reply.stopStatus = *stopped;
        return reply;
    }
    for (int* fd : {&inputPipe[0],&inputPipe[1],&outputPipe[0],&outputPipe[1],&errorPipe[0],&errorPipe[1]}) {
        if (*fd < 3) {
            const int replacement = fcntl(*fd, F_DUPFD_CLOEXEC, 3);
            if (replacement < 0) { reply.ioFailed = true; break; }
            (void)close(*fd); *fd = replacement;
        }
    }
    if (reply.ioFailed) {
        for (int fd : {inputPipe[0],inputPipe[1],outputPipe[0],outputPipe[1],errorPipe[0],errorPipe[1]})
            if (fd >= 0) (void)close(fd);
        if (const auto stopped = stopStatus(deadline, stop)) reply.stopStatus = *stopped;
        return reply;
    }
    FileDescriptor inputRead(inputPipe[0]), inputWrite(inputPipe[1]);
    FileDescriptor outputRead(outputPipe[0]), outputWrite(outputPipe[1]);
    FileDescriptor errorRead(errorPipe[0]), errorWrite(errorPipe[1]);
    auto arguments = argumentsFor(3);
    std::vector<char*> argv;
    argv.reserve(arguments.size() + 1U);
    for (auto& arg : arguments) argv.push_back(arg.data());
    argv.push_back(nullptr);
    if (const auto stopped = stopStatus(deadline, stop)) {
        reply.stopStatus = *stopped;
        return reply;
    }
    const pid_t parent = getpid();
    const pid_t child = fork();
    if (child < 0) {
        reply.ioFailed = true;
        if (const auto stopped = stopStatus(deadline, stop)) reply.stopStatus = *stopped;
        return reply;
    }
    if (child == 0)
        childExec(argv, inputRead.get(), outputWrite.get(), errorWrite.get(), sourceFd,
                  cpuSeconds, memoryBytes, processLimit, parent);
    (void)setpgid(child, child);
    inputRead.reset(); outputWrite.reset(); errorWrite.reset();
    const auto nonBlocking = [](int fd) {
        const int flags = fcntl(fd,F_GETFL,0); return flags >= 0 && fcntl(fd,F_SETFL,flags|O_NONBLOCK) == 0;
    };
    if (!nonBlocking(inputWrite.get()) || !nonBlocking(outputRead.get()) || !nonBlocking(errorRead.get())) {
        reply.ioFailed = true;
        killAndReap(child,reply.reaped,reply.waitStatus);
        if (const auto stopped = stopStatus(deadline, stop)) reply.stopStatus = *stopped;
        return reply;
    }
    std::size_t inputOffset=0U; bool outputEof=false,errorEof=false;
    while (!reply.reaped || !outputEof || !errorEof) {
        if (const auto stopped = stopStatus(deadline, stop)) {
            reply.stopStatus = *stopped;
            killAndReap(child,reply.reaped,reply.waitStatus);
        }
        if (reply.stopStatus != FaustLabStatus::ok || reply.reaped || inputOffset==input.size()) inputWrite.reset();
        std::array<pollfd,3> fds{}; nfds_t count=0;
        if (inputWrite) fds[count++]={inputWrite.get(),POLLOUT,0};
        if (!outputEof) fds[count++]={outputRead.get(),POLLIN|POLLHUP,0};
        if (!errorEof) fds[count++]={errorRead.get(),POLLIN|POLLHUP,0};
        if (count) {
            const int pollResult=poll(fds.data(),count,pollTimeoutMilliseconds(deadline));
            if (pollResult<0 && errno!=EINTR) { reply.ioFailed=true; killAndReap(child,reply.reaped,reply.waitStatus); }
            for (nfds_t index=0; index<count; ++index) {
                if (!fds[index].revents) continue;
                const int fd=fds[index].fd; const short events=fds[index].revents;
                if (inputWrite && fd==inputWrite.get()) {
                    if (events&(POLLOUT|POLLHUP|POLLERR)) {
                        const std::size_t remain=input.size()-inputOffset;
                        const ssize_t n=send(fd,input.data()+inputOffset,remain,MSG_NOSIGNAL);
                        if (n>0) inputOffset+=static_cast<std::size_t>(n);
                        else if (n<0 && errno!=EAGAIN && errno!=EINTR) inputWrite.reset();
                    }
                    continue;
                }
                const bool isOutput=(fd==outputRead.get());
                std::array<char,8192> buffer{};
                for (;;) {
                    const ssize_t n=read(fd,buffer.data(),buffer.size());
                    if (n>0) {
                        if (isOutput) {
                            const std::size_t bytes=static_cast<std::size_t>(n);
                            if (reply.stdoutBytes.size()>outputCap || bytes>outputCap-reply.stdoutBytes.size()) {
                                reply.exceededOutput=true; reply.stopStatus=FaustLabStatus::resourceLimit;
                                killAndReap(child,reply.reaped,reply.waitStatus); break;
                            }
                            reply.stdoutBytes.append(buffer.data(),bytes);
                        } else {
                            reply.stderrBytes += static_cast<std::size_t>(n);
                            if (reply.stderrBytes>kStderrCap) {
                                reply.stopStatus=FaustLabStatus::resourceLimit;
                                killAndReap(child,reply.reaped,reply.waitStatus); break;
                            }
                        }
                        continue;
                    }
                    if (n==0) {
                        if (isOutput) { outputEof=true; outputRead.reset(); }
                        else { errorEof=true; errorRead.reset(); }
                    } else if (errno!=EAGAIN && errno!=EINTR) {
                        reply.ioFailed=true;
                        if (isOutput) { outputEof=true; outputRead.reset(); }
                        else { errorEof=true; errorRead.reset(); }
                    }
                    break;
                }
            }
        } else {
            (void)poll(nullptr,0U,pollTimeoutMilliseconds(deadline));
        }
        if (!reply.reaped) {
            const pid_t waited=waitpid(child,&reply.waitStatus,WNOHANG);
            if (waited==child) reply.reaped=true;
            else if (waited<0 && errno==ECHILD) { reply.reaped=true; reply.ioFailed=true; }
            else if (waited<0 && errno!=EINTR) { reply.ioFailed=true; killAndReap(child,reply.reaped,reply.waitStatus); }
        }
    }
    if (reply.stopStatus == FaustLabStatus::ok) {
        if (const auto stopped = stopStatus(deadline, stop)) reply.stopStatus = *stopped;
    }
    inputWrite.reset();
    return reply;
}

struct Token { enum class Kind : std::uint8_t { identifier, number, string, punctuation } kind; std::string text; double number{}; };
struct ParameterSource { std::string id; double initial{}, minimum{}, maximum{}, step{}; };
struct ParsedSource { std::vector<ParameterSource> params; std::size_t inputsPerOutput{}; bool unknownSymbol{}; };

class SourceParser {
public:
    explicit SourceParser(std::string_view source) : source_(source) { tokenize(); }
    [[nodiscard]] std::optional<ParsedSource> parse() {
        if (!valid_ || tokens_.empty()) return std::nullopt;
        while (at_ < tokens_.size() && !peek("process")) {
            if (tokens_[at_].kind != Token::Kind::identifier || at_ + 1U >= tokens_.size() ||
                tokens_[at_ + 1U].text != "=") return std::nullopt;
            const std::string id = tokens_[at_++].text;
            ++at_;
            if (id == "process" || id == "hslider" || !isIdentifier(id) ||
                findParam(id) != nullptr || params_.size() >= kHardMaxParams) return std::nullopt;
            if (!take("hslider") || !take("(") || at_ >= tokens_.size() ||
                tokens_[at_].kind != Token::Kind::string) return std::nullopt;
            const std::string label = tokens_[at_++].text;
            if (label != id || !take(",")) return std::nullopt;
            double initial{}, minimum{}, maximum{}, step{};
            if (!signedNumber(initial) || !take(",") || !signedNumber(minimum) || !take(",") ||
                !signedNumber(maximum) || !take(",") || !signedNumber(step) || !take(")") || !take(";"))
                return std::nullopt;
            if (!std::isfinite(initial) || !std::isfinite(minimum) || !std::isfinite(maximum) ||
                !std::isfinite(step) || minimum >= maximum || initial < minimum || initial > maximum ||
                step <= 0 || std::abs(minimum) > 16 || std::abs(maximum) > 16 || step > 32 ||
                maximum - minimum > 32) return std::nullopt;
            params_.push_back({id, initial, minimum, maximum, step});
        }
        Value left{}, right{};
        if (params_.empty() || !take("process") || !take("=") || !expression(left, 0U) ||
            !take(",") || !expression(right, 0U) || !take(";") || at_ != tokens_.size() ||
            left.signals == 0U || left.signals > 2U || left.signals != right.signals ||
            nodeCount_ > 64U) return std::nullopt;
        return ParsedSource{std::move(params_), left.signals, unknownSymbol_};
    }
private:
    struct Value { std::size_t signals{}; bool hasSignal{}; };
    [[nodiscard]] const ParameterSource* findParam(std::string_view id) const {
        const auto found = std::find_if(params_.begin(), params_.end(),
            [id](const auto& p) { return p.id == id; });
        return found == params_.end() ? nullptr : &*found;
    }
    [[nodiscard]] static bool isIdentifier(std::string_view text) {
        if (text.empty() || !((text[0] >= 'A' && text[0] <= 'Z') ||
            (text[0] >= 'a' && text[0] <= 'z') || text[0] == '_')) return false;
        return std::all_of(text.begin() + 1, text.end(), [](char c) {
            return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                   (c >= '0' && c <= '9') || c == '_';
        });
    }
    void tokenize() {
        std::size_t i = 0U;
        while (i < source_.size()) {
            const unsigned char c = static_cast<unsigned char>(source_[i]);
            if (c == 0U || c >= 0x80U) { valid_ = false; return; }
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') { ++i; continue; }
            if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_') {
                const std::size_t start = i++;
                while (i < source_.size()) {
                    const char d = source_[i];
                    if (!((d >= 'A' && d <= 'Z') || (d >= 'a' && d <= 'z') ||
                          (d >= '0' && d <= '9') || d == '_')) break;
                    ++i;
                }
                if (i - start > 32U) { valid_ = false; return; }
                tokens_.push_back({Token::Kind::identifier, std::string(source_.substr(start, i - start)), 0.0});
                continue;
            }
            if (c >= '0' && c <= '9') {
                const std::size_t start = i++;
                bool dot = false;
                while (i < source_.size()) {
                    const char d = source_[i];
                    if (d >= '0' && d <= '9') { ++i; continue; }
                    if (d == '.' && !dot) { dot = true; ++i; continue; }
                    break;
                }
                const std::string text(source_.substr(start, i - start));
                double value{};
                const auto parsed = std::from_chars(text.data(), text.data() + text.size(),
                                                    value, std::chars_format::fixed);
                if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() ||
                    !std::isfinite(value) || std::abs(value) > 16.0) { valid_ = false; return; }
                tokens_.push_back({Token::Kind::number, text, value});
                continue;
            }
            if (c == '"') {
                const std::size_t start = ++i;
                while (i < source_.size() && source_[i] != '"') {
                    const unsigned char d = static_cast<unsigned char>(source_[i]);
                    if (!((d >= 'A' && d <= 'Z') || (d >= 'a' && d <= 'z') ||
                          (d >= '0' && d <= '9') || d == '_' || d == '-' || d == '.') ||
                        i - start >= 64U) { valid_ = false; return; }
                    ++i;
                }
                if (i >= source_.size() || i == start) { valid_ = false; return; }
                tokens_.push_back({Token::Kind::string, std::string(source_.substr(start, i - start)), 0.0});
                ++i;
                continue;
            }
            if (std::string_view("=(),;*+-").find(static_cast<char>(c)) == std::string_view::npos) {
                valid_ = false; return;
            }
            tokens_.push_back({Token::Kind::punctuation, std::string(1, static_cast<char>(c)), 0.0});
            ++i;
        }
    }
    [[nodiscard]] bool peek(std::string_view text) const { return at_ < tokens_.size() && tokens_[at_].text == text; }
    bool take(std::string_view text) { if (!peek(text)) return false; ++at_; return true; }
    bool signedNumber(double& value) {
        bool negative = false;
        if (take("-")) negative = true;
        else (void)take("+");
        if (at_ >= tokens_.size() || tokens_[at_].kind != Token::Kind::number) return false;
        value = tokens_[at_++].number * (negative ? -1.0 : 1.0);
        return std::isfinite(value);
    }
    bool expression(Value& value, std::size_t depth) {
        if (depth > 16U || !term(value, depth + 1U)) return false;
        while (peek("+") || peek("-")) {
            ++at_;
            Value rhs{};
            if (++nodeCount_ > 64U || !term(rhs, depth + 1U)) return false;
            value.signals += rhs.signals;
            value.hasSignal = value.hasSignal || rhs.hasSignal;
            if (value.signals > 2U) return false;
        }
        return true;
    }
    bool term(Value& value, std::size_t depth) {
        if (depth > 16U || !factor(value, depth + 1U)) return false;
        while (take("*")) {
            Value rhs{};
            if (++nodeCount_ > 64U || !factor(rhs, depth + 1U) ||
                (value.hasSignal && rhs.hasSignal)) return false;
            value.signals += rhs.signals;
            value.hasSignal = value.hasSignal || rhs.hasSignal;
            if (value.signals > 2U) return false;
        }
        return true;
    }
    bool factor(Value& value, std::size_t depth) {
        if (depth > 16U || at_ >= tokens_.size() || ++nodeCount_ > 64U) return false;
        if (take("(")) return expression(value, depth + 1U) && take(")");
        if (take("-") || take("+")) return factor(value, depth + 1U);
        const Token& token = tokens_[at_];
        if (token.kind == Token::Kind::number) { ++at_; value = {}; return true; }
        if (token.kind != Token::Kind::identifier) return false;
        const std::string id = token.text;
        ++at_;
        if (id == "_") { value = {1U, true}; return true; }
        if (findParam(id) != nullptr) { value = {}; return true; }
        if (id.starts_with("missing_")) {
            unknownSymbol_ = true; // Safe identifier, intentionally rejected by Faust semantics.
            value = {};
            return true;
        }
        return false;
    }
    std::string_view source_;
    std::vector<Token> tokens_;
    std::vector<ParameterSource> params_;
    std::size_t at_{}, nodeCount_{};
    bool valid_{true}, unknownSymbol_{};
};

[[nodiscard]] std::optional<ParsedSource> parseSource(std::string_view source) {
    return SourceParser(source).parse();
}

[[nodiscard]] std::string sha256(std::string_view bytes) {
    std::array<unsigned char,EVP_MAX_MD_SIZE> digest{}; unsigned int size{};
    if (EVP_Digest(bytes.data(),bytes.size(),digest.data(),&size,EVP_sha256(),nullptr)!=1||size!=32U) return {};
    constexpr char hex[]="0123456789abcdef"; std::string result; result.reserve(64U);
    for (unsigned int i=0;i<size;++i) {result.push_back(hex[digest[i]>>4U]);result.push_back(hex[digest[i]&0x0fU]);}
    return result;
}

[[nodiscard]] bool validParamId(std::string_view id) {
    if (id.empty()||id.size()>64U||!((id.front()>='A'&&id.front()<='Z')||(id.front()>='a'&&id.front()<='z')||id.front()=='_')) return false;
    return std::all_of(id.begin()+1,id.end(),[](char c){return (c>='A'&&c<='Z')||(c>='a'&&c<='z')||(c>='0'&&c<='9')||c=='_'||c=='-'||c=='.';});
}
[[nodiscard]] bool validHash(std::string_view value) {
    return value.size()==64U&&std::all_of(value.begin(),value.end(),[](char c){return (c>='0'&&c<='9')||(c>='a'&&c<='f');});
}
[[nodiscard]] bool validPresetValue(const FaustLabPreset& preset) {
    if (preset.formatVersion!=1U||!validHash(preset.sourceSha256)||preset.parameters.empty()||preset.parameters.size()>kHardMaxParams) return false;
    std::vector<std::string_view> ids;
    for (const auto& param:preset.parameters) {
        if (!validParamId(param.id)||!std::isfinite(param.value)||
            std::find(ids.begin(),ids.end(),param.id)!=ids.end()) return false;
        ids.push_back(param.id);
    }
    return true;
}
[[nodiscard]] std::string message(FaustLabStatus status) {
    switch(status) {
    case FaustLabStatus::ok:return "离线 Faust 沙盒处理完成。";
    case FaustLabStatus::notAuthorized:return "未明确授权离线 Faust 实验；未启动编译器。";
    case FaustLabStatus::invalidSource:return "Faust 源码不符合受限立体声算术子集。";
    case FaustLabStatus::invalidAudio:return "输入音频或采样参数无效。";
    case FaustLabStatus::invalidPreset:return "Faust 参数预设无效。";
    case FaustLabStatus::stateMismatch:return "Faust 预设与源码或参数状态不匹配。";
    case FaustLabStatus::missingDependency:return "缺少受信任的 Faust、C++ 编译器或 bubblewrap 依赖。";
    case FaustLabStatus::isolationUnavailable:return "bubblewrap 用户命名空间隔离不可用；未执行 Faust 源码。";
    case FaustLabStatus::compileFailed:return "Faust 源码编译失败；未运行 DSP。";
    case FaustLabStatus::launchFailed:return "无法安全启动 Faust 隔离工作进程。";
    case FaustLabStatus::timedOut:return "Faust 离线任务超过时间上限。";
    case FaustLabStatus::cancelled:return "Faust 离线任务已取消。";
    case FaustLabStatus::resourceLimit:return "Faust 离线任务超过资源或输出上限。";
    case FaustLabStatus::nonFiniteOutput:return "DSP 输出包含非有限音频样本。";
    case FaustLabStatus::cpuBudgetExceeded:return "DSP 处理超过 CPU 时间预算。";
    }
    return "Faust 离线任务失败。";
}
[[nodiscard]] FaustLabResult failure(FaustLabStatus status) { FaustLabResult result; result.status=status; result.message=message(status); return result; }

void appendInteger(std::string& data, std::uint64_t value, std::size_t bytes) {
    for (std::size_t i=0;i<bytes;++i) data.push_back(static_cast<char>(value>>(i*8U)));
}
void appendDouble(std::string& data, double value) { appendInteger(data,std::bit_cast<std::uint64_t>(value),8U); }
void appendFloat(std::string& data, float value) { appendInteger(data,std::bit_cast<std::uint32_t>(value),4U); }
class PacketReader {
public:
    explicit PacketReader(std::string_view data):data_(data){}
    bool bytes(void* out,std::size_t count) { if(count>data_.size()-at_)return false;std::memcpy(out,data_.data()+at_,count);at_+=count;return true; }
    bool integer(std::uint64_t& out,std::size_t count) { if(count>8U||count>data_.size()-at_)return false;out=0;for(std::size_t i=0;i<count;++i)out|=std::uint64_t(static_cast<unsigned char>(data_[at_++]))<<(8U*i);return true; }
    bool real(double& out) {std::uint64_t bits{};if(!integer(bits,8U))return false;out=std::bit_cast<double>(bits);return true;}
    bool sample(float& out) {std::uint64_t bits{};if(!integer(bits,4U))return false;out=std::bit_cast<float>(static_cast<std::uint32_t>(bits));return true;}
    [[nodiscard]] std::size_t remaining()const{return data_.size()-at_;}
private:std::string_view data_;std::size_t at_{};
};

[[nodiscard]] bool sameDescription(const FaustParameterDescription& actual,const ParameterSource& expected) {
    const auto close=[](double a,double b){return std::abs(a-b)<=1e-5*std::max({1.0,std::abs(a),std::abs(b)});};
    return actual.id==expected.id&&close(actual.defaultValue,expected.initial)&&close(actual.minimum,expected.minimum)&&
        close(actual.maximum,expected.maximum)&&close(actual.step,expected.step);
}

[[nodiscard]] FaustLabResult runImpl(const FaustLabRequest& request, const std::stop_token& stop) {
    if (!request.explicitlyAuthorized) return failure(FaustLabStatus::notAuthorized);
    if (stop.stop_requested()) return failure(FaustLabStatus::cancelled);
    if (request.source.empty() ||
        request.source.size() > std::min(request.limits.maxSourceBytes, kHardMaxSourceBytes))
        return failure(FaustLabStatus::invalidSource);
    const auto parsed = parseSource(request.source);
    if (!parsed) return failure(FaustLabStatus::invalidSource);
    if (request.sampleRate < 8000U || request.sampleRate > 192000U || request.input.empty() ||
        request.input.size() > std::min(request.limits.maxFrames, kHardMaxFrames))
        return failure(FaustLabStatus::invalidAudio);
    for (const auto& sample : request.input) {
        if (!std::isfinite(sample.left) || !std::isfinite(sample.right) ||
            std::abs(sample.left) > 16.0F || std::abs(sample.right) > 16.0F)
            return failure(FaustLabStatus::invalidAudio);
    }
    const std::string hash = sha256(request.source);
    if (hash.empty()) return failure(FaustLabStatus::launchFailed);
    std::vector<double> controlValues(parsed->params.size());
    for (std::size_t i = 0; i < parsed->params.size(); ++i) {
        const auto initial = canonicalFaustLabValue(parsed->params[i].initial);
        if (!initial) return failure(FaustLabStatus::invalidSource);
        controlValues[i] = *initial;
    }
    if (request.preset) {
        if (!validPresetValue(*request.preset)) return failure(FaustLabStatus::invalidPreset);
        if (request.preset->sourceSha256 != hash ||
            request.preset->parameters.size() != parsed->params.size())
            return failure(FaustLabStatus::stateMismatch);
        for (std::size_t i = 0; i < parsed->params.size(); ++i) {
            const auto found = std::find_if(request.preset->parameters.begin(), request.preset->parameters.end(),
                [&](const auto& p) { return p.id == parsed->params[i].id; });
            const auto minimum = canonicalFaustLabValue(parsed->params[i].minimum);
            const auto maximum = canonicalFaustLabValue(parsed->params[i].maximum);
            const auto value = found == request.preset->parameters.end()
                ? std::optional<double>{} : canonicalFaustLabValue(found->value);
            if (!minimum || !maximum || !value || *value < *minimum || *value > *maximum)
                return failure(FaustLabStatus::stateMismatch);
            controlValues[i] = *value;
        }
        if (!request.controls.empty()) return failure(FaustLabStatus::invalidPreset);
    } else {
        std::vector<std::string_view> seen;
        for (const auto& control : request.controls) {
            const auto found = std::find_if(parsed->params.begin(), parsed->params.end(),
                [&](const auto& p) { return p.id == control.id; });
            if (found == parsed->params.end() ||
                std::find(seen.begin(), seen.end(), control.id) != seen.end())
                return failure(FaustLabStatus::invalidPreset);
            const auto minimum = canonicalFaustLabValue(found->minimum);
            const auto maximum = canonicalFaustLabValue(found->maximum);
            const auto value = canonicalFaustLabValue(control.value);
            if (!minimum || !maximum || !value || *value < *minimum || *value > *maximum)
                return failure(FaustLabStatus::invalidPreset);
            seen.push_back(control.id);
            controlValues[static_cast<std::size_t>(found - parsed->params.begin())] = *value;
        }
    }
    const auto wallTime = std::min(request.limits.wallTime, kHardMaxWallTime);
    const auto cpuBudget = std::min(request.limits.cpuBudget, kHardMaxCpuBudget);
    if (wallTime.count() <= 0 || cpuBudget.count() <= 0) return failure(FaustLabStatus::invalidAudio);
    const auto deadline = Clock::now() + wallTime;
    if (const auto stopped = stopStatus(deadline, stop)) return failure(*stopped);
    const auto processLimit = currentUidNprocLimit();
    if (!processLimit) {
        if (const auto stopped = stopStatus(deadline, stop)) return failure(*stopped);
        return failure(FaustLabStatus::resourceLimit);
    }
    const auto dependencies = inspectFaustLabDependencies();
    if (!dependencies.faustCompiler || !dependencies.cxxCompiler || !dependencies.bubblewrap ||
        !trustedSystemFile("/etc/ld.so.cache")) {
        if (const auto stopped = stopStatus(deadline, stop)) return failure(*stopped);
        return failure(FaustLabStatus::missingDependency);
    }
    if (!dependencies.userNamespaces) {
        if (const auto stopped = stopStatus(deadline, stop)) return failure(*stopped);
        return failure(FaustLabStatus::isolationUnavailable);
    }
    const auto versionProbe = queryBubblewrapVersion(*processLimit, deadline, stop);
    if (versionProbe.status != FaustLabStatus::ok) return failure(versionProbe.status);
    auto supervisor = loadSupervisorSibling();
    if (!supervisor) {
        if (const auto stopped = stopStatus(deadline, stop)) return failure(*stopped);
        return failure(FaustLabStatus::missingDependency);
    }

    const std::size_t audioBytes = request.input.size() * 2U * sizeof(float);
    std::string inputPacket;
    inputPacket.reserve(32U + request.source.size() + parsed->params.size() * 8U + audioBytes);
    inputPacket.append("DLFS", 4U);
    appendInteger(inputPacket, 1U, 4U);
    appendInteger(inputPacket, request.source.size(), 4U);
    inputPacket.append(request.source);
    appendInteger(inputPacket, request.sampleRate, 4U);
    appendInteger(inputPacket, request.input.size(), 4U);
    appendInteger(inputPacket, parsed->params.size(), 4U);
    appendInteger(inputPacket, static_cast<std::uint64_t>(cpuBudget.count()) * 1000U, 8U);
    for (std::size_t i = 0; i < controlValues.size(); ++i) {
        const auto& id = parsed->params[i].id;
        appendInteger(inputPacket, id.size(), 4U);
        inputPacket.append(id);
        appendDouble(inputPacket, controlValues[i]);
    }
    for (const auto& sample : request.input) {
        appendFloat(inputPacket, sample.left);
        appendFloat(inputPacket, sample.right);
    }
    if (inputPacket.size() > kHardMaxPacketBytes) {
        if (const auto stopped = stopStatus(deadline, stop)) return failure(*stopped);
        return failure(FaustLabStatus::resourceLimit);
    }
    const std::size_t outputCap = std::min(kHardMaxPacketBytes,
        audioBytes + 2048U + parsed->params.size() * 256U);
    auto worker = runSandbox(supervisor->get(), inputPacket, outputCap, 12U,
                             kSandboxMemoryBytes, *processLimit, deadline, stop);
    if (worker.stopStatus != FaustLabStatus::ok) return failure(worker.stopStatus);
    if (worker.ioFailed || !worker.reaped || !WIFEXITED(worker.waitStatus) ||
        WEXITSTATUS(worker.waitStatus) != 0) return failure(FaustLabStatus::launchFailed);

    PacketReader envelope(worker.stdoutBytes);
    char magic[4]{};
    std::uint64_t version{}, stageStatus{}, versionLength{}, payloadLength{};
    if (!envelope.bytes(magic, 4) || std::memcmp(magic, "DLFR", 4) != 0 ||
        !envelope.integer(version, 4U) || version != 1U ||
        !envelope.integer(stageStatus, 4U) || stageStatus > 3U ||
        !envelope.integer(versionLength, 4U) || versionLength > 64U ||
        versionLength > envelope.remaining()) return failure(FaustLabStatus::launchFailed);
    std::string faustVersion(static_cast<std::size_t>(versionLength), '\0');
    if (!envelope.bytes(faustVersion.data(), faustVersion.size()) ||
        !envelope.integer(payloadLength, 4U) || payloadLength > kHardMaxPacketBytes ||
        payloadLength != envelope.remaining()) return failure(FaustLabStatus::launchFailed);
    if (stageStatus == 1U || stageStatus == 2U) return failure(FaustLabStatus::compileFailed);
    if (stageStatus != 0U) return failure(FaustLabStatus::launchFailed);
    if (!faust_lab_detail::validFaustVersionToken(faustVersion))
        return failure(FaustLabStatus::launchFailed);
    std::string payload(static_cast<std::size_t>(payloadLength), '\0');
    if (!envelope.bytes(payload.data(), payload.size())) return failure(FaustLabStatus::launchFailed);

    PacketReader packet(payload);
    std::uint64_t workerVersion{}, cpuNs{}, paramCount{}, frameCount{}, cxxVersionLength{};
    if (!packet.bytes(magic, 4) || std::memcmp(magic, "DLFO", 4) != 0 ||
        !packet.integer(workerVersion, 4U) || workerVersion != 1U ||
        !packet.integer(cpuNs, 8U) || !packet.integer(paramCount, 4U) ||
        !packet.integer(frameCount, 4U) || !packet.integer(cxxVersionLength, 4U) ||
        paramCount != parsed->params.size() || frameCount != request.input.size() ||
        cxxVersionLength == 0U || cxxVersionLength > 256U || cxxVersionLength > packet.remaining())
        return failure(FaustLabStatus::launchFailed);
    std::string cxxVersion(static_cast<std::size_t>(cxxVersionLength), '\0');
    std::uint64_t workerStatusCode{}, reserved{};
    if (!packet.bytes(cxxVersion.data(), cxxVersion.size()) ||
        !packet.integer(workerStatusCode, 4U) || !packet.integer(reserved, 4U) || reserved != 0U)
        return failure(FaustLabStatus::launchFailed);
    if (workerStatusCode == 1U) return failure(FaustLabStatus::cpuBudgetExceeded);
    if (workerStatusCode == 2U) return failure(FaustLabStatus::nonFiniteOutput);
    if (workerStatusCode != 0U) return failure(FaustLabStatus::launchFailed);

    FaustLabResult result;
    result.status = FaustLabStatus::ok;
    result.message = message(result.status);
    result.sourceSha256 = hash;
    result.faustVersion = std::move(faustVersion);
    result.cxxVersion = std::move(cxxVersion);
    result.bubblewrapVersion = versionProbe.version;
    result.cpuTime = std::chrono::microseconds(cpuNs / 1000U);
    result.cpuBudget = cpuBudget;
    result.parameters.reserve(parsed->params.size());
    for (std::size_t i = 0; i < parsed->params.size(); ++i) {
        std::uint64_t idLength{};
        if (!packet.integer(idLength, 4U) || idLength == 0U || idLength > 64U ||
            idLength > packet.remaining()) return failure(FaustLabStatus::launchFailed);
        std::string id(static_cast<std::size_t>(idLength), '\0');
        double initial{}, minimum{}, maximum{}, step{}, value{};
        if (!packet.bytes(id.data(), id.size()) || !packet.real(initial) || !packet.real(minimum) ||
            !packet.real(maximum) || !packet.real(step) || !packet.real(value))
            return failure(FaustLabStatus::launchFailed);
        FaustParameterDescription description{std::move(id), initial, minimum, maximum, step, value};
        const auto expected = std::find_if(parsed->params.begin(), parsed->params.end(),
            [&](const auto& param) { return param.id == description.id; });
        const bool duplicate = std::any_of(result.parameters.begin(), result.parameters.end(),
            [&](const auto& param) { return param.id == description.id; });
        if (expected == parsed->params.end() || duplicate ||
            !sameDescription(description, *expected) || !std::isfinite(value) ||
            value < minimum || value > maximum) return failure(FaustLabStatus::stateMismatch);
        result.parameters.push_back(std::move(description));
    }
    result.output.resize(request.input.size());
    for (auto& sample : result.output) {
        if (!packet.sample(sample.left) || !packet.sample(sample.right))
            return failure(FaustLabStatus::launchFailed);
        if (!std::isfinite(sample.left) || !std::isfinite(sample.right))
            return failure(FaustLabStatus::nonFiniteOutput);
    }
    if (packet.remaining() != 0U) return failure(FaustLabStatus::launchFailed);
    FaustLabPreset preset;
    preset.sourceSha256 = hash;
    for (const auto& param : result.parameters) preset.parameters.push_back({param.id, param.value});
    result.preset = std::move(preset);
    return result;
}

} // namespace

std::optional<double> canonicalFaustLabValue(double value) noexcept {
    if (!std::isfinite(value)) return std::nullopt;
    const float rounded = static_cast<float>(value);
    if (!std::isfinite(rounded)) return std::nullopt;
    return static_cast<double>(rounded);
}

FaustLabDependencyStatus inspectFaustLabDependencies(std::string_view faustPath,
                                                       std::string_view cxxPath,
                                                       std::string_view bubblewrapPath) noexcept {
    FaustLabDependencyStatus status;
    try {
        status.faustCompiler = trustedRegularFile(std::filesystem::path(faustPath));
        status.cxxCompiler = trustedRegularFile(std::filesystem::path(cxxPath));
        status.bubblewrap = trustedRegularFile(std::filesystem::path(bubblewrapPath));
        status.userNamespaces = userNamespaceAvailable();
    } catch (...) {
        return {};
    }
    return status;
}

FaustLabResult runFaustLab(const FaustLabRequest& request,std::stop_token stop) {
    try { return runImpl(request,stop); }
    catch (...) { return failure(FaustLabStatus::launchFailed); }
}

std::string serializeFaustLabPreset(const FaustLabPreset& preset) {
    if(!validPresetValue(preset))throw std::invalid_argument("invalid Faust lab preset");
    Json parameters=Json::array();
    for(const auto& param:preset.parameters)parameters.push_back(Json{{"id",param.id},{"value",param.value}});
    return Json{{"formatVersion",preset.formatVersion},{"sourceSha256",preset.sourceSha256},{"parameters",std::move(parameters)}}.dump(-1,' ',false,Json::error_handler_t::strict);
}

std::optional<FaustLabPreset> deserializeFaustLabPreset(std::string_view json) {
    if(json.empty()||json.size()>8192U)return std::nullopt;
    try {
        const Json value=Json::parse(json.begin(),json.end(),nullptr,true,false);
        if (!value.is_object() || value.size() != 3U || !value.contains("formatVersion") ||
            !value.contains("sourceSha256") || !value.contains("parameters") ||
            !value["sourceSha256"].is_string() || !value["parameters"].is_array())
            return std::nullopt;
        const auto& formatVersion = value["formatVersion"];
        const bool validVersion = (formatVersion.is_number_unsigned() &&
            formatVersion.get<std::uint64_t>() == 1U) ||
            (formatVersion.is_number_integer() && formatVersion.get<std::int64_t>() == 1);
        if (!validVersion) return std::nullopt;
        FaustLabPreset preset;
        preset.formatVersion = 1U;
        preset.sourceSha256 = value["sourceSha256"].get<std::string>();
        if(value["parameters"].size()>kHardMaxParams)return std::nullopt;
        for(const auto& param:value["parameters"]){
            if(!param.is_object()||param.size()!=2U||!param.contains("id")||!param.contains("value")||!param["id"].is_string()||!param["value"].is_number())return std::nullopt;
            const double number=param["value"].get<double>();if(!std::isfinite(number))return std::nullopt;
            preset.parameters.push_back({param["id"].get<std::string>(),number});
        }
        if(!validPresetValue(preset))return std::nullopt;
        return preset;
    } catch (...) { return std::nullopt; }
}

} // namespace divisi
