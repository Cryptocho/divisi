#include <divisi/script.hpp>
#include "runtime_paths.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <limits>
#include <optional>
#include <poll.h>
#include <signal.h>
#include <string>
#include <string_view>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>
#include <utility>
#include <vector>
#include <cctype>

#if defined(__linux__)
#include <sys/syscall.h>
#endif

namespace divisi {
namespace {

using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;

constexpr std::size_t kHardMaxSourceBytes = 16U * 1024U;
constexpr std::size_t kHardMaxContextBytes = 256U * 1024U;
constexpr std::size_t kHardMaxOutputBytes = 64U * 1024U;
constexpr std::size_t kHardMaxOperations = 256U;
constexpr std::chrono::milliseconds kHardMaxWallTime{3000};
constexpr std::uint32_t kHardMaxCpuSeconds = 2U;
constexpr std::size_t kHardMaxMemoryBytes = 192U * 1024U * 1024U;
constexpr std::size_t kMaxDiagnosticBytes = 8U * 1024U;
constexpr std::size_t kMaxJsonDepth = 32U;
constexpr std::size_t kMaxJsonNodes = 10'000U;
constexpr std::string_view kReadyLine = "DIVISI_SCRIPT_SANDBOX_READY_V1";

constexpr std::string_view kPythonHelper = R"PY(import json as _json
import os as _os
import resource as _resource
import sys as _sys
try:
    _resource.setrlimit(_resource.RLIMIT_NPROC, (1, 1))
    _resource.setrlimit(_resource.RLIMIT_NOFILE, (16, 16))
    _resource.setrlimit(_resource.RLIMIT_FSIZE, (0, 0))
except BaseException:
    _sys.exit(70)
try:
    _os.close(3)
except OSError:
    pass
for _fd_name in _os.listdir("/proc/self/fd"):
    try:
        _fd_number = int(_fd_name)
        if _fd_number > 2:
            _os.fstat(_fd_number)
            _sys.exit(70)
    except OSError:
        pass
    except ValueError:
        pass

_sys.stdout.write("DIVISI_SCRIPT_SANDBOX_READY_V1\n")
_sys.stdout.flush()

try:
    _request = _json.load(_sys.stdin)
    if type(_request) is not dict or set(_request) != {"source", "context"}:
        raise ValueError
    _source = _request["source"]
    _context = _request["context"]
    if type(_source) is not str or type(_context) is not dict:
        raise ValueError
    _safe = __builtins__
    if type(_safe) is not dict:
        _safe = _safe.__dict__
    _safe_builtins = {name: _safe[name] for name in (
        "abs", "all", "any", "bool", "dict", "enumerate", "float", "int",
        "len", "list", "max", "min", "range", "reversed", "round", "set",
        "sorted", "str", "sum", "tuple", "zip", "Exception", "ValueError",
        "TypeError", "ZeroDivisionError")}
    _namespace = {"__builtins__": _safe_builtins, "__name__": "__divisi_generator__"}
    exec(compile(_source, "<authorized-generator>", "exec"), _namespace, _namespace)
    _generate = _namespace.get("generate")
    if not callable(_generate):
        _sys.stdout.write('{"ok":false,"failure":"script"}\n')
        _sys.stdout.flush()
        _sys.exit(0)
    _operations = _generate(_context)
    if type(_operations) is not list:
        _sys.stdout.write('{"ok":false,"failure":"proposal"}\n')
        _sys.stdout.flush()
        _sys.exit(0)
    try:
        _encoded = _json.dumps({"ok": True, "operations": _operations},
                               ensure_ascii=False, allow_nan=False, separators=(",", ":"))
        _payload = _encoded.encode("utf-8", "strict")
    except BaseException:
        _sys.stdout.write('{"ok":false,"failure":"proposal"}\n')
        _sys.stdout.flush()
        _sys.exit(0)
    _sys.stdout.buffer.write(_payload + b"\n")
    _sys.stdout.flush()
except BaseException:
    _sys.stdout.write('{"ok":false,"failure":"script"}\n')
    _sys.stdout.flush()
)PY";

struct BindMount {
    std::filesystem::path source;
    std::filesystem::path target;
};

struct SandboxRuntime {
    std::filesystem::path bubblewrap;
    std::filesystem::path pythonBase;
    std::filesystem::path python{"/runtime/venv/bin/python"};
    std::string pyvenvConfig;
    std::vector<BindMount> mounts;
    std::vector<std::filesystem::path> directories;
};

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
    void reset(int fd = -1) noexcept {
        if (fd_ >= 0) close(fd_);
        fd_ = fd;
    }
private:
    int fd_{-1};
};

[[nodiscard]] std::optional<std::string> readVenvConfig(const std::filesystem::path& path) {
    const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return std::nullopt;
    FileDescriptor handle(fd);
    struct stat status {};
    if (fstat(fd, &status) != 0 || !S_ISREG(status.st_mode) || status.st_size < 0 ||
        status.st_size > 4096) return std::nullopt;
    std::string content;
    content.reserve(static_cast<std::size_t>(status.st_size));
    std::array<char, 512> buffer{};
    for (;;) {
        const ssize_t bytes = read(fd, buffer.data(), buffer.size());
        if (bytes == 0) break;
        if (bytes < 0) {
            if (errno == EINTR) continue;
            return std::nullopt;
        }
        const auto count = static_cast<std::size_t>(bytes);
        if (content.size() > 4096U - count) return std::nullopt;
        content.append(buffer.data(), count);
    }
    return content;
}


[[nodiscard]] bool rootOwnedAndReadOnly(const std::filesystem::path& path, bool directory) {
    struct stat status {};
    if (stat(path.c_str(), &status) != 0) return false;
    if (directory ? !S_ISDIR(status.st_mode) : !S_ISREG(status.st_mode)) return false;
    return status.st_uid == 0 && (status.st_mode & (S_IWGRP | S_IWOTH)) == 0;
}

[[nodiscard]] bool trustedPathChain(const std::filesystem::path& path) {
    if (path.empty() || path == path.root_path()) return false;
    std::filesystem::path current = path.root_path();
    const auto leaf = std::prev(path.end());
    for (auto it = std::next(path.begin()); it != leaf; ++it) {
        current /= *it;
        if (!rootOwnedAndReadOnly(current, true)) return false;
    }
    return true;
}

[[nodiscard]] std::optional<std::string> pythonVersionDirectory(const std::filesystem::path& path) {
    auto parse = [](std::string_view value) -> bool {
        if (!value.starts_with("python3.")) return false;
        if (value.size() <= 8U) return false;
        return std::all_of(value.begin() + 8, value.end(), [](char ch) {
            return ch >= '0' && ch <= '9';
        });
    };
    for (auto it = path.begin(); it != path.end(); ++it) {
        const std::string component = it->string();
        if (parse(component)) return component;
    }
    const std::string fileName = path.filename().string();
    if (parse(fileName)) return fileName;
    return std::nullopt;
}
struct VenvConfiguration {
    std::filesystem::path home;
    std::string versionInfo;
};

[[nodiscard]] std::string_view trim(std::string_view value) noexcept {
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.front())) != 0)
        value.remove_prefix(1U);
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back())) != 0)
        value.remove_suffix(1U);
    return value;
}

[[nodiscard]] std::optional<VenvConfiguration> parseVenvConfig(std::string_view content) {
    std::string home;
    std::string versionInfo;
    std::string implementation;
    std::string sitePackages;
    std::string uvVersion;
    bool haveHome = false;
    bool haveVersion = false;
    bool haveImplementation = false;
    bool haveSitePackages = false;
    bool haveUvVersion = false;
    while (!content.empty()) {
        const auto newline = content.find('\n');
        const auto line = trim(content.substr(0U, newline));
        content = newline == std::string_view::npos ? std::string_view{} : content.substr(newline + 1U);
        if (line.empty() || line.starts_with('#')) continue;
        const auto separator = line.find('=');
        if (separator == std::string_view::npos) return std::nullopt;
        const auto key = trim(line.substr(0U, separator));
        const auto value = trim(line.substr(separator + 1U));
        if (key == "home") {
            if (haveHome) return std::nullopt;
            home = value;
            haveHome = true;
        } else if (key == "version_info") {
            if (haveVersion) return std::nullopt;
            versionInfo = value;
            haveVersion = true;
        } else if (key == "implementation") {
            if (haveImplementation) return std::nullopt;
            implementation = value;
            haveImplementation = true;
        } else if (key == "include-system-site-packages") {
            if (haveSitePackages) return std::nullopt;
            sitePackages = value;
            haveSitePackages = true;
        } else if (key == "uv") {
            if (haveUvVersion) return std::nullopt;
            uvVersion = value;
            haveUvVersion = true;
        }
    }
    const auto validVersion = [](std::string_view value) {
        return !value.empty() && value.front() != '.' && value.back() != '.' &&
            std::all_of(value.begin(), value.end(), [](char ch) {
                return (ch >= '0' && ch <= '9') || ch == '.';
            }) && value.find("..") == std::string_view::npos;
    };
    if (!haveHome || !haveVersion || !haveImplementation || !haveSitePackages || !haveUvVersion ||
        implementation != "CPython" || sitePackages != "false" ||
        !std::filesystem::path(home).is_absolute() || !validVersion(versionInfo) ||
        !validVersion(uvVersion)) return std::nullopt;
    return VenvConfiguration{std::filesystem::path(home), std::move(versionInfo)};
}


void addDirectoryAndParents(std::vector<std::filesystem::path>& directories,
                            const std::filesystem::path& path) {
    std::filesystem::path current;
    for (const auto& component : path) {
        current /= component;
        if (current == "/") continue;
        if (std::find(directories.begin(), directories.end(), current) == directories.end())
            directories.push_back(current);
    }
}

[[nodiscard]] bool addMount(SandboxRuntime& runtime,
                            const std::filesystem::path& source,
                            const std::filesystem::path& target,
                            bool directory) {
    std::error_code error;
    const auto resolved = std::filesystem::canonical(source, error);
    if (error || !rootOwnedAndReadOnly(resolved, directory) ||
        !trustedPathChain(resolved)) return false;
    for (const auto& mount : runtime.mounts) {
        if (mount.target == target) return mount.source == resolved;
    }
    runtime.mounts.push_back({resolved, target});
    addDirectoryAndParents(runtime.directories, target.parent_path());
    if (directory) addDirectoryAndParents(runtime.directories, target);
    return true;
}

[[nodiscard]] std::optional<SandboxRuntime> findSandboxRuntime() {
#if !defined(DIVISI_SCRIPT_PYTHON)
    (void)&rootOwnedAndReadOnly;
    (void)&trustedPathChain;
    (void)&pythonVersionDirectory;
    (void)&readVenvConfig;
    (void)&parseVenvConfig;
    (void)&addMount;
    return std::nullopt;
#else
    SandboxRuntime runtime;
    std::error_code error;
    runtime.bubblewrap = std::filesystem::canonical("/usr/bin/bwrap", error);
    if (error || !rootOwnedAndReadOnly(runtime.bubblewrap, false) ||
        !trustedPathChain(runtime.bubblewrap)) return std::nullopt;

    const auto locations = divisi::runtime::locate();
    if (!locations) return std::nullopt;
    const std::filesystem::path configuredPython = locations->python;
    if (!configuredPython.is_absolute() || configuredPython.parent_path().filename() != "bin")
        return std::nullopt;
    const auto venvRoot = configuredPython.parent_path().parent_path();
    struct stat venvRootStatus {};
    struct stat venvBinStatus {};
    if (lstat(venvRoot.c_str(), &venvRootStatus) != 0 || !S_ISDIR(venvRootStatus.st_mode) ||
        lstat(configuredPython.parent_path().c_str(), &venvBinStatus) != 0 ||
        !S_ISDIR(venvBinStatus.st_mode)) return std::nullopt;

    const auto configText = readVenvConfig(venvRoot / "pyvenv.cfg");
    if (!configText) return std::nullopt;
    const auto config = parseVenvConfig(*configText);
    if (!config) return std::nullopt;

    runtime.pythonBase = std::filesystem::canonical(configuredPython, error);
    if (error || !rootOwnedAndReadOnly(runtime.pythonBase, false) ||
        !trustedPathChain(runtime.pythonBase) ||
        runtime.pythonBase.string().find("/usr/") != 0U) return std::nullopt;
    const auto baseHome = std::filesystem::canonical(config->home, error);
    if (error || !rootOwnedAndReadOnly(baseHome, true) || !trustedPathChain(baseHome))
        return std::nullopt;
    const auto version = pythonVersionDirectory(runtime.pythonBase);
    if (!version) return std::nullopt;

    const std::string majorMinor = version->substr(6U);
    if (!config->versionInfo.starts_with(majorMinor) ||
        (config->versionInfo.size() > majorMinor.size() &&
         config->versionInfo[majorMinor.size()] != '.')) return std::nullopt;
    if (!std::all_of(config->versionInfo.begin(), config->versionInfo.end(), [](char ch) {
            return (ch >= '0' && ch <= '9') || ch == '.';
        })) return std::nullopt;

    bool baseMatchesHome = false;
    for (const auto& candidate : {baseHome / "python", baseHome / "python3", baseHome / *version}) {
        const auto resolved = std::filesystem::canonical(candidate, error);
        if (!error && resolved == runtime.pythonBase) {
            baseMatchesHome = true;
            break;
        }
        error.clear();
    }
    if (!baseMatchesHome) return std::nullopt;

    std::filesystem::path stdlib;
    for (const auto& prefix : {std::filesystem::path("/usr"), std::filesystem::path("/usr/local")}) {
        const auto candidate = prefix / "lib" / *version;
        if (rootOwnedAndReadOnly(candidate, true) &&
            trustedPathChain(candidate) &&
            std::filesystem::exists(candidate / "encodings" / "__init__.py") &&
            std::filesystem::exists(candidate / "json" / "__init__.py") &&
            std::filesystem::exists(candidate / "lib-dynload")) {
            stdlib = candidate;
            break;
        }
    }
    if (stdlib.empty()) return std::nullopt;
    for (const auto& file : {stdlib / "encodings" / "__init__.py", stdlib / "encodings" / "utf_8.py",
                             stdlib / "json" / "__init__.py", stdlib / "json" / "decoder.py",
                             stdlib / "json" / "encoder.py", stdlib / "json" / "scanner.py",
                             stdlib / "os.py"}) {
        if (!rootOwnedAndReadOnly(file, false) || !trustedPathChain(file)) return std::nullopt;
    }
    bool resourceModuleTrusted = false;
    for (std::filesystem::directory_iterator it(stdlib / "lib-dynload", error), end;
         !error && it != end; it.increment(error)) {
        const std::string name = it->path().filename().string();
        if (!name.starts_with("resource.") || !name.ends_with(".so")) continue;
        const auto module = std::filesystem::canonical(it->path(), error);
        if (!error && rootOwnedAndReadOnly(module, false) && trustedPathChain(module)) {
            resourceModuleTrusted = true;
            break;
        }
        error.clear();
    }
    if (!resourceModuleTrusted) return std::nullopt;

    runtime.pyvenvConfig = "home = /runtime/base/bin\n"
                           "implementation = CPython\n"
                           "version_info = " + config->versionInfo + "\n"
                           "include-system-site-packages = false\n";
    const auto baseDir = std::filesystem::path("/runtime/base/bin");
    const auto stdlibTarget = std::filesystem::path("/runtime/base/lib") / *version;
    if (!addMount(runtime, runtime.pythonBase, baseDir / *version, false) ||
        !addMount(runtime, runtime.pythonBase, baseDir / "python", false) ||
        !addMount(runtime, runtime.pythonBase, runtime.python, false) ||
        !addMount(runtime, stdlib, stdlibTarget, true)) return std::nullopt;

    const std::array<std::filesystem::path, 9> libraryCandidates{
        "/lib", "/lib64", "/usr/lib64", "/lib/x86_64-linux-gnu",
        "/usr/lib/x86_64-linux-gnu", "/lib/aarch64-linux-gnu",
        "/usr/lib/aarch64-linux-gnu", "/lib/arm-linux-gnueabihf",
        "/usr/lib/arm-linux-gnueabihf"};
    std::size_t libraryMountCount = 0U;
    for (const auto& candidate : libraryCandidates) {
        if (!std::filesystem::exists(candidate)) continue;
        const auto resolved = std::filesystem::canonical(candidate, error);
        if (error) {
            error.clear();
            continue;
        }
        if (candidate == "/lib" && resolved == "/usr/lib") continue;
        if (addMount(runtime, resolved, candidate, true)) ++libraryMountCount;
    }
    if (libraryMountCount == 0U) return std::nullopt;

    std::sort(runtime.directories.begin(), runtime.directories.end(), [](const auto& left, const auto& right) {
        const auto leftDepth = std::distance(left.begin(), left.end());
        const auto rightDepth = std::distance(right.begin(), right.end());
        return leftDepth == rightDepth ? left.string() < right.string() : leftDepth < rightDepth;
    });
    runtime.directories.erase(std::unique(runtime.directories.begin(), runtime.directories.end()),
                              runtime.directories.end());
    return runtime;
#endif
}


[[nodiscard]] bool safeJsonTree(const Json& root, bool rejectPathFields, std::size_t maxDepth,
                                std::size_t maxNodes, std::size_t maxBytes) {
    struct Node {
        const Json* value;
        std::size_t depth;
    };
    try {
        std::vector<Node> pending{{&root, 0U}};
        std::size_t nodes = 0U;
        std::size_t bytes = 0U;
        const auto accountBytes = [&bytes, maxBytes](std::size_t count) {
            if (count > maxBytes - bytes) return false;
            bytes += count;
            return true;
        };
        while (!pending.empty()) {
            const Node node = pending.back();
            pending.pop_back();
            if (++nodes > maxNodes || node.depth > maxDepth) return false;
            const Json& value = *node.value;
            if (value.is_discarded() || value.is_binary()) return false;
            if (value.is_number_float() && !std::isfinite(value.get<double>())) return false;
            if (value.is_string()) {
                const auto& text = value.get_ref<const std::string&>();
                if (!accountBytes(text.size())) return false;
            } else if (value.is_array()) {
                for (const auto& child : value) pending.push_back({&child, node.depth + 1U});
            } else if (value.is_object()) {
                for (auto it = value.begin(); it != value.end(); ++it) {
                    if (!accountBytes(it.key().size())) return false;
                    if (rejectPathFields) {
                        std::string normalized;
                        normalized.reserve(it.key().size());
                        for (const unsigned char ch : it.key()) {
                            if (ch == '_' || ch == '-' || ch == '.') continue;
                            normalized.push_back(ch >= 'A' && ch <= 'Z'
                                ? static_cast<char>(ch - 'A' + 'a') : static_cast<char>(ch));
                        }
                        if (normalized == "path" || normalized.ends_with("path") ||
                            normalized == "directory" || normalized == "dirname" ||
                            normalized == "filename" || normalized == "uri") return false;
                    }
                    pending.push_back({&it.value(), node.depth + 1U});
                }
            } else if (!(value.is_null() || value.is_boolean() || value.is_number_integer() ||
                         value.is_number_unsigned() || value.is_number_float())) {
                return false;
            }
        }
        return true;
    } catch (...) {
        return false;
    }
}

[[nodiscard]] ScriptResult failure(ScriptError error, std::string message) {
    return ScriptResult{error, std::move(message), nullptr};
}

[[nodiscard]] bool setLimit(int resource, rlim_t soft, rlim_t hard) noexcept {
    const struct rlimit limit{soft, hard};
#if defined(__linux__) && defined(SYS_prlimit64)
    return syscall(SYS_prlimit64, 0, resource, &limit, nullptr) == 0;
#else
    return setrlimit(resource, &limit) == 0;
#endif
}

[[noreturn]] void childExec(const std::vector<std::string>& arguments,
                            const std::vector<char*>& argv,
                            const std::array<char*, 3>& environment,
                            int inputRead, int inputWrite,
                            int outputRead, int outputWrite,
                            int errorRead, int errorWrite,
                            int configFd,
                            std::uint32_t cpuSeconds,
                            std::size_t memoryBytes,
                            pid_t originalParent) noexcept {
    (void)arguments;
    if (setpgid(0, 0) != 0 || prctl(PR_SET_PDEATHSIG, SIGKILL) != 0) _exit(126);
    // Bootstrap can only write synthetic pyvenv.cfg (<=1 KiB) inside bubblewrap's throwaway root.
    if (getppid() != originalParent ||
        !setLimit(RLIMIT_CPU, static_cast<rlim_t>(cpuSeconds), static_cast<rlim_t>(cpuSeconds + 1U)) ||
        !setLimit(RLIMIT_AS, static_cast<rlim_t>(memoryBytes), static_cast<rlim_t>(memoryBytes)) ||
        !setLimit(RLIMIT_FSIZE, 1024, 1024) ||
        !setLimit(RLIMIT_CORE, 0, 0) ||
        !setLimit(RLIMIT_NOFILE, 16, 16) ||
        !setLimit(RLIMIT_STACK, 8U * 1024U * 1024U, 8U * 1024U * 1024U)) _exit(126);
    if (dup2(inputRead, STDIN_FILENO) < 0 || dup2(outputWrite, STDOUT_FILENO) < 0 ||
        dup2(errorWrite, STDERR_FILENO) < 0) _exit(126);
    (void)inputWrite;
    (void)outputRead;
    (void)errorRead;
#if defined(__linux__) && defined(SYS_close_range)
    const int fdFlags = fcntl(configFd, F_GETFD);
    if (fdFlags < 0 || fcntl(configFd, F_SETFD, fdFlags & ~FD_CLOEXEC) < 0) _exit(126);
    if (configFd > 3 &&
        syscall(SYS_close_range, 3U, static_cast<unsigned int>(configFd - 1), 0U) != 0) _exit(126);
    if (syscall(SYS_close_range, static_cast<unsigned int>(configFd + 1),
                std::numeric_limits<unsigned int>::max(), 0U) != 0) _exit(126);
#else
    _exit(126);
#endif
    if (configFd != 3) {
        if (dup2(configFd, 3) < 0) _exit(126);
        (void)close(configFd);
    }
    (void)umask(0077);
    execve(argv.front(), const_cast<char* const*>(argv.data()), const_cast<char* const*>(environment.data()));
    _exit(127);
}

void terminateAndReap(pid_t child, bool& reaped, int& status) noexcept {
    if (child <= 0 || reaped) return;
    (void)kill(-child, SIGKILL);
    (void)kill(child, SIGKILL);
    for (;;) {
        const pid_t waited = waitpid(child, &status, 0);
        if (waited == child) {
            reaped = true;
            return;
        }
        if (waited < 0 && errno == EINTR) continue;
        if (waited < 0 && errno == ECHILD) reaped = true;
        return;
    }
}

struct ChildOutput {
    std::string stdoutText;
    std::size_t stderrBytes{};
    int waitStatus{};
    bool reaped{false};
    ScriptError stopReason{ScriptError::none};
    bool ioFailed{false};
};

[[nodiscard]] ChildOutput runChild(const SandboxRuntime& runtime,
                                   const std::string& input,
                                   std::size_t maxOutputBytes,
                                   std::uint32_t cpuSeconds,
                                   std::size_t memoryBytes,
                                   std::chrono::milliseconds wallTime,
                                   const std::stop_token& stop) {
    ChildOutput result;
    constexpr std::size_t readySize = kReadyLine.size() + 2U;
    const std::size_t stdoutCap = maxOutputBytes + readySize;
    result.stdoutText.reserve(stdoutCap);
    int inputPipe[2]{-1, -1};
    int outputPipe[2]{-1, -1};
    int errorPipe[2]{-1, -1};
    int configPipe[2]{-1, -1};
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, inputPipe) != 0 ||
        pipe2(outputPipe, O_CLOEXEC) != 0 || pipe2(errorPipe, O_CLOEXEC) != 0 ||
        pipe2(configPipe, O_CLOEXEC) != 0) {
        for (const int fd : {inputPipe[0], inputPipe[1], outputPipe[0], outputPipe[1],
                             errorPipe[0], errorPipe[1], configPipe[0], configPipe[1]})
            if (fd >= 0) close(fd);
        result.ioFailed = true;
        return result;
    }
    std::size_t configOffset = 0U;
    while (configOffset < runtime.pyvenvConfig.size()) {
        const ssize_t bytes = write(configPipe[1], runtime.pyvenvConfig.data() + configOffset,
                                    runtime.pyvenvConfig.size() - configOffset);
        if (bytes > 0) configOffset += static_cast<std::size_t>(bytes);
        else if (bytes < 0 && errno == EINTR) continue;
        else {
            for (const int fd : {inputPipe[0], inputPipe[1], outputPipe[0], outputPipe[1],
                                 errorPipe[0], errorPipe[1], configPipe[0], configPipe[1]})
                if (fd >= 0) close(fd);
            result.ioFailed = true;
            return result;
        }
    }
    close(configPipe[1]);
    configPipe[1] = -1;

    for (int* fd : {&inputPipe[0], &inputPipe[1], &outputPipe[0], &outputPipe[1],
                     &errorPipe[0], &errorPipe[1], &configPipe[0]}) {
        if (*fd >= 0 && *fd < 3) {
            const int replacement = fcntl(*fd, F_DUPFD_CLOEXEC, 3);
            if (replacement < 0) {
                for (const int opened : {inputPipe[0], inputPipe[1], outputPipe[0], outputPipe[1],
                                         errorPipe[0], errorPipe[1], configPipe[0]})
                    if (opened >= 0) close(opened);
                result.ioFailed = true;
                return result;
            }
            close(*fd);
            *fd = replacement;
        }
    }
    FileDescriptor inputRead(inputPipe[0]);
    FileDescriptor inputWrite(inputPipe[1]);
    FileDescriptor outputRead(outputPipe[0]);
    FileDescriptor outputWrite(outputPipe[1]);
    FileDescriptor errorRead(errorPipe[0]);
    FileDescriptor errorWrite(errorPipe[1]);
    FileDescriptor configRead(configPipe[0]);

    std::vector<std::string> arguments{
        runtime.bubblewrap.string(), "--die-with-parent", "--unshare-user", "--unshare-pid",
        "--unshare-net", "--unshare-ipc", "--unshare-uts", "--disable-userns",
        "--assert-userns-disabled", "--cap-drop", "ALL"};
    for (const auto& directory : runtime.directories) {
        arguments.emplace_back("--dir");
        arguments.push_back(directory.string());
    }
    for (const auto& mount : runtime.mounts) {
        arguments.emplace_back("--ro-bind");
        arguments.push_back(mount.source.string());
        arguments.push_back(mount.target.string());
    }
    arguments.emplace_back("--file");
    arguments.push_back("3");
    arguments.emplace_back("/runtime/venv/pyvenv.cfg");
    arguments.insert(arguments.end(), {"--proc", "/proc", "--dev", "/dev",
        "--remount-ro", "/proc", "--remount-ro", "/dev", "--remount-ro", "/",
        "--clearenv", "--setenv", "LANG", "C.UTF-8", "--setenv", "LC_ALL", "C.UTF-8",
        "--chdir", "/", "--", runtime.python.string(), "-I", "-S", "-B", "-X", "utf8",
        "-c", std::string(kPythonHelper)});
    std::vector<char*> argv;
    argv.reserve(arguments.size() + 1U);
    for (auto& argument : arguments) argv.push_back(argument.data());
    argv.push_back(nullptr);
    std::array<char*, 3> environment{
        const_cast<char*>("LANG=C.UTF-8"), const_cast<char*>("LC_ALL=C.UTF-8"), nullptr};

    const pid_t originalParent = getpid();
    const pid_t child = fork();
    if (child < 0) {
        result.ioFailed = true;
        return result;
    }
    if (child == 0) {
        childExec(arguments, argv, environment,
                  inputRead.get(), inputWrite.get(), outputRead.get(), outputWrite.get(),
                  errorRead.get(), errorWrite.get(), configRead.get(), cpuSeconds, memoryBytes,
                  originalParent);
    }
    (void)setpgid(child, child);
    inputRead.reset();
    outputWrite.reset();
    errorWrite.reset();

    const auto makeNonBlocking = [](int fd) {
        const int flags = fcntl(fd, F_GETFL, 0);
        return flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
    };
    if (!makeNonBlocking(inputWrite.get()) || !makeNonBlocking(outputRead.get()) ||
        !makeNonBlocking(errorRead.get())) {
        result.ioFailed = true;
        terminateAndReap(child, result.reaped, result.waitStatus);
        return result;
    }

    const auto start = Clock::now();
    const auto deadline = start + wallTime;
    std::size_t inputOffset = 0U;
    bool exceededOutput = false;
    bool exceededStderr = false;
    while (!result.reaped || outputRead || errorRead) {
        if (stop.stop_requested()) {
            result.stopReason = ScriptError::cancelled;
            terminateAndReap(child, result.reaped, result.waitStatus);
        } else if (Clock::now() >= deadline) {
            result.stopReason = ScriptError::timedOut;
            terminateAndReap(child, result.reaped, result.waitStatus);
        }
        if (result.stopReason != ScriptError::none) {
            inputWrite.reset();
        }
        if (result.reaped && inputWrite) inputWrite.reset();

        std::array<pollfd, 3> descriptors{};
        nfds_t count = 0U;
        if (inputWrite) descriptors[count++] = {inputWrite.get(), POLLOUT, 0};
        if (outputRead) descriptors[count++] = {outputRead.get(), POLLIN | POLLHUP, 0};
        if (errorRead) descriptors[count++] = {errorRead.get(), POLLIN | POLLHUP, 0};
        if (count > 0U) {
            const int pollResult = poll(descriptors.data(), count, 25);
            if (pollResult < 0 && errno != EINTR) {
                result.ioFailed = true;
                terminateAndReap(child, result.reaped, result.waitStatus);
            }
            for (nfds_t index = 0U; index < count; ++index) {
                const short events = descriptors[index].revents;
                if (events == 0) continue;
                const int fd = descriptors[index].fd;
                if (inputWrite && fd == inputWrite.get()) {
                    if ((events & (POLLOUT | POLLHUP | POLLERR)) != 0) {
                        const ssize_t written = send(fd, input.data() + inputOffset,
                                                     input.size() - inputOffset, MSG_NOSIGNAL);
                        if (written > 0) inputOffset += static_cast<std::size_t>(written);
                        else if (written < 0 && errno != EAGAIN && errno != EINTR) inputWrite.reset();
                        if (inputOffset == input.size()) inputWrite.reset();
                    }
                    continue;
                }
                const bool isStdout = outputRead && fd == outputRead.get();
                const int targetFd = isStdout ? outputRead.get() : errorRead.get();
                if (fd != targetFd) continue;
                std::array<char, 4096> buffer{};
                for (;;) {
                    const ssize_t bytes = read(fd, buffer.data(), buffer.size());
                    if (bytes > 0) {
                        if (isStdout) {
                            const auto countBytes = static_cast<std::size_t>(bytes);
                            if (result.stdoutText.size() > stdoutCap - std::min(stdoutCap, countBytes)) {
                                exceededOutput = true;
                            } else {
                                result.stdoutText.append(buffer.data(), countBytes);
                                if (result.stdoutText.size() > stdoutCap) exceededOutput = true;
                            }
                        } else {
                            result.stderrBytes += static_cast<std::size_t>(bytes);
                            if (result.stderrBytes > kMaxDiagnosticBytes) exceededStderr = true;
                        }
                        if (exceededOutput || exceededStderr) {
                            result.stopReason = ScriptError::resourceLimit;
                            terminateAndReap(child, result.reaped, result.waitStatus);
                            inputWrite.reset();
                            break;
                        }
                        continue;
                    }
                    if (bytes == 0) {
                        if (isStdout) outputRead.reset();
                        else errorRead.reset();
                    } else if (errno != EAGAIN && errno != EINTR) {
                        result.ioFailed = true;
                        if (isStdout) outputRead.reset();
                        else errorRead.reset();
                    }
                    break;
                }
            }
        }
        else {
            (void)poll(nullptr, 0U, 25);
        }
        if (!result.reaped) {
            const pid_t waited = waitpid(child, &result.waitStatus, WNOHANG);
            if (waited == child) result.reaped = true;
            else if (waited < 0 && errno == ECHILD) result.reaped = true;
            else if (waited < 0 && errno != EINTR) {
                result.ioFailed = true;
                terminateAndReap(child, result.reaped, result.waitStatus);
            }
        }
    }
    inputWrite.reset();
    return result;
}

[[nodiscard]] std::optional<std::size_t> jsonLineDepth(std::string_view text) {
    bool inString = false;
    bool escaped = false;
    std::size_t depth = 0U;
    for (const char ch : text) {
        if (inString) {
            if (escaped) escaped = false;
            else if (ch == '\\') escaped = true;
            else if (ch == '"') inString = false;
            continue;
        }
        if (ch == '"') inString = true;
        else if (ch == '{' || ch == '[') {
            if (++depth > kMaxJsonDepth) return std::nullopt;
        } else if (ch == '}' || ch == ']') {
            if (depth == 0U) return std::nullopt;
            --depth;
        }
    }
    if (inString || escaped || depth != 0U) return std::nullopt;
    return depth;
}

[[nodiscard]] std::string_view messageFor(ScriptError error) noexcept {
    switch (error) {
    case ScriptError::none: return "脚本提案已生成，等待命令层重新校验。";
    case ScriptError::notAuthorized: return "尚未获得明确的脚本执行授权。";
    case ScriptError::invalidRequest: return "脚本请求无效或超过输入限制。";
    case ScriptError::isolationUnavailable: return "隔离运行环境不可用；脚本未执行。";
    case ScriptError::cancelled: return "脚本提案已取消。";
    case ScriptError::timedOut: return "脚本提案超出时间限制。";
    case ScriptError::resourceLimit: return "脚本提案超过资源限制。";
    case ScriptError::scriptFailed: return "脚本生成失败；未产生提案。";
    case ScriptError::invalidProposal: return "脚本未返回有效的命令操作数组。";
    case ScriptError::launchFailed: return "无法启动隔离运行环境。";
    }
    return "脚本提案失败。";
}

[[nodiscard]] ScriptResult resultFor(ScriptError error) {
    return failure(error, std::string(messageFor(error)));
}

} // namespace

bool scriptSandboxConfigured() noexcept {
    try {
        return findSandboxRuntime().has_value();
    } catch (...) {
        return false;
    }
}

ScriptResult proposeScriptOperations(std::string_view source,
                                     bool explicitlyAuthorized,
                                     const nlohmann::json& context,
                                     std::stop_token stop, // NOLINT(performance-unnecessary-value-param)
                                     ScriptLimits limits) {
    if (!explicitlyAuthorized) return resultFor(ScriptError::notAuthorized);
    if (stop.stop_requested()) return resultFor(ScriptError::cancelled);

    limits.maxSourceBytes = std::min(limits.maxSourceBytes, kHardMaxSourceBytes);
    limits.maxContextBytes = std::min(limits.maxContextBytes, kHardMaxContextBytes);
    limits.maxOutputBytes = std::min(limits.maxOutputBytes, kHardMaxOutputBytes);
    limits.maxOperations = std::min(limits.maxOperations, kHardMaxOperations);
    limits.wallTime = std::min(limits.wallTime, kHardMaxWallTime);
    limits.cpuSeconds = std::min(limits.cpuSeconds, kHardMaxCpuSeconds);
    limits.memoryBytes = std::min(limits.memoryBytes, kHardMaxMemoryBytes);
    if (limits.maxSourceBytes == 0U || limits.maxContextBytes == 0U ||
        limits.maxOutputBytes == 0U || limits.maxOperations == 0U ||
        limits.wallTime.count() <= 0 || limits.cpuSeconds == 0U || limits.memoryBytes < 32U * 1024U * 1024U ||
        source.empty() || source.size() > limits.maxSourceBytes || !context.is_object() ||
        !safeJsonTree(context, true, kMaxJsonDepth, kMaxJsonNodes, limits.maxContextBytes))
        return resultFor(ScriptError::invalidRequest);

    std::string serializedContext;
    std::string input;
    try {
        serializedContext = context.dump(-1, ' ', false, Json::error_handler_t::strict);
        if (serializedContext.size() > limits.maxContextBytes) return resultFor(ScriptError::invalidRequest);
        Json request{{"source", source}, {"context", context}};
        input = request.dump(-1, ' ', false, Json::error_handler_t::strict);
        input.push_back('\n');
    } catch (...) {
        return resultFor(ScriptError::invalidRequest);
    }

    std::optional<SandboxRuntime> runtime;
    try {
        runtime = findSandboxRuntime();
    } catch (...) {
        return resultFor(ScriptError::isolationUnavailable);
    }
    if (!runtime) return resultFor(ScriptError::isolationUnavailable);

    ChildOutput child;
    try {
        child = runChild(*runtime, input, limits.maxOutputBytes, limits.cpuSeconds,
                         limits.memoryBytes, limits.wallTime, stop);
    } catch (...) {
        return resultFor(ScriptError::launchFailed);
    }
    if (child.stopReason != ScriptError::none) return resultFor(child.stopReason);
    if (child.ioFailed) return resultFor(ScriptError::launchFailed);
    if (!child.reaped) return resultFor(ScriptError::launchFailed);
    if (WIFSIGNALED(child.waitStatus) && WTERMSIG(child.waitStatus) == SIGXCPU)
        return resultFor(ScriptError::resourceLimit);
    if (child.stdoutText.size() > limits.maxOutputBytes + kReadyLine.size() + 2U)
        return resultFor(ScriptError::resourceLimit);

    const auto readyEnd = child.stdoutText.find('\n');
    if (readyEnd == std::string::npos || child.stdoutText.substr(0U, readyEnd) != kReadyLine)
        return resultFor(ScriptError::isolationUnavailable);
    if (!WIFEXITED(child.waitStatus) || WEXITSTATUS(child.waitStatus) != 0)
        return resultFor(ScriptError::resourceLimit);

    std::string_view payload(child.stdoutText.data() + readyEnd + 1U,
                             child.stdoutText.size() - readyEnd - 1U);
    if (!payload.empty() && payload.back() == '\n') payload.remove_suffix(1U);
    if (payload.empty() || payload.find('\n') != std::string_view::npos ||
        payload.size() > limits.maxOutputBytes || !jsonLineDepth(payload))
        return resultFor(ScriptError::invalidProposal);

    Json envelope;
    try {
        envelope = Json::parse(payload.begin(), payload.end(), nullptr, true, false);
    } catch (...) {
        return resultFor(ScriptError::invalidProposal);
    }
    if (!envelope.is_object() || !envelope.contains("ok") || !envelope["ok"].is_boolean())
        return resultFor(ScriptError::invalidProposal);
    if (!envelope["ok"].get<bool>()) {
        if (!envelope.contains("failure") || !envelope["failure"].is_string())
            return resultFor(ScriptError::invalidProposal);
        const std::string failureCode = envelope["failure"].get<std::string>();
        return resultFor(failureCode == "proposal" ? ScriptError::invalidProposal : ScriptError::scriptFailed);
    }
    if (envelope.size() != 2U || !envelope.contains("operations") || !envelope["operations"].is_array())
        return resultFor(ScriptError::invalidProposal);
    Json operations = std::move(envelope["operations"]);
    if (operations.size() > limits.maxOperations ||
        !safeJsonTree(operations, true, kMaxJsonDepth, kMaxJsonNodes, limits.maxOutputBytes))
        return resultFor(ScriptError::invalidProposal);
    for (const auto& operation : operations) {
        if (!operation.is_object() || !operation.contains("op") || !operation["op"].is_string())
            return resultFor(ScriptError::invalidProposal);
        const auto& name = operation["op"].get_ref<const std::string&>();
        if (name.empty() || name.size() > 128U) return resultFor(ScriptError::invalidProposal);
    }
    return ScriptResult{ScriptError::none, std::string(messageFor(ScriptError::none)), std::move(operations)};
}

} // namespace divisi
