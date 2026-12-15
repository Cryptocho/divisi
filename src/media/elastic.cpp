#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <divisi/elastic.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fcntl.h>
#include <limits>
#include <optional>
#include <spawn.h>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

namespace divisi::elastic {
namespace {

constexpr char kRubberBandPath[] = "/usr/bin/rubberband";
constexpr char kPrlimitPath[] = "/usr/bin/prlimit";
constexpr std::uint32_t kMinimumSampleRate = 8'000;
constexpr std::uint32_t kMaximumSampleRate = 384'000;
constexpr std::uint64_t kMaxVersionOutputBytes = 4'096;
constexpr std::uint64_t kWaveHeaderAllowance = 4'096;
constexpr std::uint32_t kMaximumCrossfadeMilliseconds = 1'000;
constexpr std::uint64_t kHardMaxSourceFrames = 20'000'000;
constexpr std::uint64_t kHardMaxTargetFrames = 20'000'000;
constexpr std::uint64_t kHardMaxIntermediateFrames = 40'000'000;
constexpr std::uint32_t kHardMaxKnots = 128;

Error make_error(ErrorCode code, std::string message) {
    return Error{code, std::move(message)};
}

bool checked_add(std::uint64_t left, std::uint64_t right, std::uint64_t& result) {
    if (right > std::numeric_limits<std::uint64_t>::max() - left) return false;
    result = left + right;
    return true;
}

std::optional<std::uint64_t> rounded_scale(std::uint64_t value,
                                           std::uint64_t numerator,
                                           std::uint64_t denominator) {
    if (denominator == 0) return std::nullopt;
    const long double scaled = static_cast<long double>(value) *
                               static_cast<long double>(numerator) /
                               static_cast<long double>(denominator);
    if (!std::isfinite(scaled) || scaled < 0.0L ||
        scaled > static_cast<long double>(std::numeric_limits<std::uint64_t>::max()) - 0.5L) {
        return std::nullopt;
    }
    return static_cast<std::uint64_t>(std::floor(scaled + 0.5L));
}

std::uint32_t read_u32_le(const unsigned char* bytes) {
    return static_cast<std::uint32_t>(bytes[0]) |
           (static_cast<std::uint32_t>(bytes[1]) << 8) |
           (static_cast<std::uint32_t>(bytes[2]) << 16) |
           (static_cast<std::uint32_t>(bytes[3]) << 24);
}

std::uint16_t read_u16_le(const unsigned char* bytes) {
    return static_cast<std::uint16_t>(bytes[0]) |
           (static_cast<std::uint16_t>(bytes[1]) << 8);
}

void write_u32_le(unsigned char* bytes, std::uint32_t value) {
    bytes[0] = static_cast<unsigned char>(value & 0xffU);
    bytes[1] = static_cast<unsigned char>((value >> 8) & 0xffU);
    bytes[2] = static_cast<unsigned char>((value >> 16) & 0xffU);
    bytes[3] = static_cast<unsigned char>((value >> 24) & 0xffU);
}

bool write_all(int fd, const unsigned char* bytes, std::size_t size) {
    std::size_t written = 0;
    while (written < size) {
        const ssize_t count = ::write(fd, bytes + written, size - written);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return false;
        written += static_cast<std::size_t>(count);
    }
    return true;
}

bool read_at(int fd, std::uint64_t offset, unsigned char* bytes, std::size_t size) {
    std::size_t received = 0;
    while (received < size) {
        if (offset > static_cast<std::uint64_t>(std::numeric_limits<off_t>::max()) - received) {
            return false;
        }
        const ssize_t count = ::pread(fd, bytes + received, size - received,
                                      static_cast<off_t>(offset + received));
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return false;
        received += static_cast<std::size_t>(count);
    }
    return true;
}

bool write_input_wave(const std::filesystem::path& path, std::span<const Stereo> source,
                      std::uint64_t sourceIndex, std::uint64_t frames,
                      std::uint32_t sampleRate, float inputScale) {
    const std::uint64_t dataBytes64 = frames * 8ULL;
    if (dataBytes64 > std::numeric_limits<std::uint32_t>::max() - 36ULL) return false;
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    bool success = false;
    do {
        std::array<unsigned char, 44> header{};
        std::memcpy(header.data(), "RIFF", 4);
        write_u32_le(header.data() + 4, static_cast<std::uint32_t>(36ULL + dataBytes64));
        std::memcpy(header.data() + 8, "WAVEfmt ", 8);
        write_u32_le(header.data() + 16, 16);
        header[20] = 3; // IEEE float
        header[21] = 0;
        header[22] = 2;
        header[23] = 0;
        write_u32_le(header.data() + 24, sampleRate);
        write_u32_le(header.data() + 28, sampleRate * 8U);
        header[32] = 8;
        header[33] = 0;
        header[34] = 32;
        header[35] = 0;
        std::memcpy(header.data() + 36, "data", 4);
        write_u32_le(header.data() + 40, static_cast<std::uint32_t>(dataBytes64));
        if (!write_all(fd, header.data(), header.size())) break;
        constexpr std::size_t kChunkFrames = 2'048;
        std::array<unsigned char, kChunkFrames * 8> chunk{};
        std::uint64_t cursor = 0;
        while (cursor < frames) {
            const std::size_t count = static_cast<std::size_t>(
                std::min<std::uint64_t>(frames - cursor, kChunkFrames));
            for (std::size_t i = 0; i < count; ++i) {
                const Stereo sample = source[static_cast<std::size_t>(sourceIndex + cursor + i)];
                const std::uint32_t left = std::bit_cast<std::uint32_t>(sample.l * inputScale);
                const std::uint32_t right = std::bit_cast<std::uint32_t>(sample.r * inputScale);
                write_u32_le(chunk.data() + i * 8, left);
                write_u32_le(chunk.data() + i * 8 + 4, right);
            }
            if (!write_all(fd, chunk.data(), count * 8)) break;
            cursor += count;
        }
        if (cursor != frames) break;
        success = true;
    } while (false);
    const int savedErrno = errno;
    if (::close(fd) != 0) success = false;
    errno = savedErrno;
    return success;
}

struct WaveData {
    std::uint32_t sampleRate{};
    std::vector<Stereo> samples;
};

Result<WaveData> read_float_wave(const std::filesystem::path& path,
                                 std::uint32_t expectedSampleRate,
                                 std::uint64_t maxFrames,
                                 std::uint64_t maxBytes) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
        return std::unexpected(make_error(ErrorCode::io_error,
                                          "Rubber Band output could not be opened"));
    }
    struct FdGuard {
        int fd;
        ~FdGuard() { if (fd >= 0) ::close(fd); }
    } fdGuard{fd};

    struct stat metadata {};
    if (::fstat(fd, &metadata) != 0 || !S_ISREG(metadata.st_mode) || metadata.st_size < 44 ||
        static_cast<std::uint64_t>(metadata.st_size) > maxBytes) {
        return std::unexpected(make_error(ErrorCode::resource_limit,
                                          "Rubber Band output file is invalid or exceeds its byte bound"));
    }
    const std::uint64_t fileBytes = static_cast<std::uint64_t>(metadata.st_size);
    std::array<unsigned char, 12> root{};
    if (!read_at(fd, 0, root.data(), root.size()) ||
        std::memcmp(root.data(), "RIFF", 4) != 0 || std::memcmp(root.data() + 8, "WAVE", 4) != 0) {
        return std::unexpected(make_error(ErrorCode::invalid_output,
                                          "Rubber Band did not produce a RIFF/WAVE file"));
    }
    const std::uint64_t riffBytes = static_cast<std::uint64_t>(read_u32_le(root.data() + 4)) + 8ULL;
    if (riffBytes != fileBytes) {
        return std::unexpected(make_error(ErrorCode::invalid_output,
                                          "Rubber Band output has an inconsistent RIFF length"));
    }

    bool haveFormat = false;
    bool haveData = false;
    std::uint64_t dataOffset = 0;
    std::uint64_t dataBytes = 0;
    std::uint64_t cursor = 12;
    while (cursor + 8 <= fileBytes) {
        std::array<unsigned char, 8> chunkHeader{};
        if (!read_at(fd, cursor, chunkHeader.data(), chunkHeader.size())) break;
        const std::uint64_t chunkBytes = read_u32_le(chunkHeader.data() + 4);
        const std::uint64_t body = cursor + 8;
        if (chunkBytes > fileBytes - body) {
            return std::unexpected(make_error(ErrorCode::invalid_output,
                                              "Rubber Band output contains a truncated WAVE chunk"));
        }
        if (std::memcmp(chunkHeader.data(), "fmt ", 4) == 0) {
            if (chunkBytes < 16) {
                return std::unexpected(make_error(ErrorCode::invalid_output,
                                                  "Rubber Band output has a truncated format chunk"));
            }
            std::array<unsigned char, 16> format{};
            if (!read_at(fd, body, format.data(), format.size())) {
                return std::unexpected(make_error(ErrorCode::invalid_output,
                                                  "Rubber Band output format could not be read"));
            }
            const std::uint16_t tag = read_u16_le(format.data());
            const std::uint16_t channels = read_u16_le(format.data() + 2);
            const std::uint32_t sampleRate = read_u32_le(format.data() + 4);
            const std::uint16_t blockAlign = read_u16_le(format.data() + 12);
            const std::uint16_t bits = read_u16_le(format.data() + 14);
            if (tag != 3 || channels != 2 || sampleRate != expectedSampleRate ||
                blockAlign != 8 || bits != 32) {
                return std::unexpected(make_error(ErrorCode::invalid_output,
                                                  "Rubber Band changed the sample format, rate, or channel count"));
            }
            haveFormat = true;
        } else if (std::memcmp(chunkHeader.data(), "data", 4) == 0) {
            if (haveData) {
                return std::unexpected(make_error(ErrorCode::invalid_output,
                                                  "Rubber Band output has multiple audio data chunks"));
            }
            haveData = true;
            dataOffset = body;
            dataBytes = chunkBytes;
        }
        const std::uint64_t paddedChunk = chunkBytes + (chunkBytes & 1ULL);
        if (paddedChunk > fileBytes - body) break;
        cursor = body + paddedChunk;
    }
    if (!haveFormat || !haveData || dataBytes % 8ULL != 0) {
        return std::unexpected(make_error(ErrorCode::invalid_output,
                                          "Rubber Band output is missing valid stereo float samples"));
    }
    const std::uint64_t frames = dataBytes / 8ULL;
    if (frames > maxFrames || frames > std::numeric_limits<std::size_t>::max()) {
        return std::unexpected(make_error(ErrorCode::resource_limit,
                                          "Rubber Band output frame count exceeds the configured bound"));
    }
    WaveData result;
    result.sampleRate = expectedSampleRate;
    result.samples.resize(static_cast<std::size_t>(frames));
    constexpr std::size_t kChunkFrames = 2'048;
    std::array<unsigned char, kChunkFrames * 8> chunk{};
    std::uint64_t readFrames = 0;
    while (readFrames < frames) {
        const std::size_t count = static_cast<std::size_t>(
            std::min<std::uint64_t>(frames - readFrames, kChunkFrames));
        if (!read_at(fd, dataOffset + readFrames * 8ULL, chunk.data(), count * 8)) {
            return std::unexpected(make_error(ErrorCode::invalid_output,
                                              "Rubber Band output audio data is truncated"));
        }
        for (std::size_t i = 0; i < count; ++i) {
            const float left = std::bit_cast<float>(read_u32_le(chunk.data() + i * 8));
            const float right = std::bit_cast<float>(read_u32_le(chunk.data() + i * 8 + 4));
            if (!std::isfinite(left) || !std::isfinite(right)) {
                return std::unexpected(make_error(ErrorCode::invalid_output,
                                                  "Rubber Band output contains non-finite PCM"));
            }
            result.samples[static_cast<std::size_t>(readFrames + i)] = {left, right};
        }
        readFrames += count;
    }
    return result;
}

struct ScratchDirectory {
    std::filesystem::path path;
    ScratchDirectory() = default;
    ScratchDirectory(const ScratchDirectory&) = delete;
    ScratchDirectory& operator=(const ScratchDirectory&) = delete;
    ScratchDirectory(ScratchDirectory&& other) noexcept
        : path(std::exchange(other.path, std::filesystem::path{})) {}
    ~ScratchDirectory() {
        if (!path.empty()) {
            std::error_code ignored;
            std::filesystem::remove_all(path, ignored);
        }
    }
};

Result<ScratchDirectory> make_scratch_directory() {
    struct stat tempMetadata {};
    if (::stat("/tmp", &tempMetadata) != 0 || !S_ISDIR(tempMetadata.st_mode) ||
        (tempMetadata.st_mode & S_ISVTX) == 0) {
        return std::unexpected(make_error(ErrorCode::io_error,
                                          "secure sticky /tmp is unavailable for private stretch scratch"));
    }
    std::string pattern = "/tmp/divisi-elastic-XXXXXX";
    char* directory = ::mkdtemp(pattern.data());
    if (directory == nullptr) {
        return std::unexpected(make_error(ErrorCode::io_error,
                                          "could not create private stretch scratch directory"));
    }
    struct stat metadata {};
    if (::lstat(directory, &metadata) != 0 || !S_ISDIR(metadata.st_mode) ||
        metadata.st_uid != ::geteuid() || (metadata.st_mode & 0777) != 0700) {
        std::error_code ignored;
        std::filesystem::remove_all(directory, ignored);
        return std::unexpected(make_error(ErrorCode::io_error,
                                          "private stretch scratch directory failed ownership checks"));
    }
    ScratchDirectory result;
    result.path = directory;
    return result;
}

bool trusted_system_executable(const char* path) {
    struct stat directoryMetadata {};
    struct stat executableMetadata {};
    if (::lstat("/usr/bin", &directoryMetadata) != 0 || !S_ISDIR(directoryMetadata.st_mode) ||
        directoryMetadata.st_uid != 0 || (directoryMetadata.st_mode & 0022) != 0 ||
        ::lstat(path, &executableMetadata) != 0 ||
        !S_ISREG(executableMetadata.st_mode) ||
        (executableMetadata.st_uid != 0 && executableMetadata.st_uid != ::geteuid()) ||
        (executableMetadata.st_mode & 0022) != 0 || ::access(path, X_OK) != 0) {
        return false;
    }
    const int fd = ::open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return false;
    std::array<unsigned char, 4> magic{};
    const bool isElf = read_at(fd, 0, magic.data(), magic.size()) &&
                       magic[0] == 0x7fU && magic[1] == 'E' &&
                       magic[2] == 'L' && magic[3] == 'F';
    ::close(fd);
    return isElf;
}

bool trusted_rubberband_available() {
    return trusted_system_executable(kRubberBandPath) &&
           trusted_system_executable(kPrlimitPath);
}

struct ChildOutcome {
    enum class State { success, spawn_error, failed, cancelled, deadline, output_limit, io_error } state{State::failed};
    int exitStatus{};
    int errorNumber{};
};

void terminate_and_reap(pid_t pid, bool& reaped) noexcept {
    if (pid <= 0 || reaped) return;
    (void)::kill(-pid, SIGTERM);
    (void)::kill(pid, SIGTERM);
    for (int attempt = 0; attempt < 10; ++attempt) {
        int status = 0;
        const pid_t waited = ::waitpid(pid, &status, WNOHANG);
        if (waited == pid || (waited < 0 && errno == ECHILD)) {
            reaped = true;
            return;
        }
        if (waited < 0 && errno != EINTR) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    (void)::kill(-pid, SIGKILL);
    (void)::kill(pid, SIGKILL);
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    reaped = true;
}

ChildOutcome run_child(const std::vector<std::string>& arguments,
                       const std::filesystem::path& scratch,
                       const std::optional<std::filesystem::path>& capturedOutput,
                       const std::optional<std::filesystem::path>& monitoredOutput,
                       std::uint64_t maxFileBytes,
                       std::chrono::steady_clock::time_point deadline,
                       std::stop_token stop) {
    std::vector<std::string> boundedArguments;
    boundedArguments.reserve(arguments.size() + 3);
    boundedArguments.emplace_back(kPrlimitPath);
    const std::string fileSizeLimit = "--fsize=" + std::to_string(maxFileBytes) +
                                      ":" + std::to_string(maxFileBytes);
    boundedArguments.push_back(fileSizeLimit);
    boundedArguments.emplace_back("--");
    boundedArguments.insert(boundedArguments.end(), arguments.begin(), arguments.end());

    posix_spawn_file_actions_t fileActions;
    const int fileActionsError = ::posix_spawn_file_actions_init(&fileActions);
    if (fileActionsError != 0) {
        return {ChildOutcome::State::io_error, 0, fileActionsError};
    }
    struct FileActionsGuard {
        posix_spawn_file_actions_t* actions;
        ~FileActionsGuard() { (void)::posix_spawn_file_actions_destroy(actions); }
    } actionsGuard{&fileActions};
    posix_spawnattr_t attributes;
    const int attributesError = ::posix_spawnattr_init(&attributes);
    if (attributesError != 0) {
        return {ChildOutcome::State::io_error, 0, attributesError};
    }
    struct AttributesGuard {
        posix_spawnattr_t* attributes;
        ~AttributesGuard() { (void)::posix_spawnattr_destroy(attributes); }
    } attributesGuard{&attributes};

    int setupError = ::posix_spawn_file_actions_addopen(&fileActions, STDIN_FILENO,
                                                         "/dev/null", O_RDONLY, 0);
    if (setupError == 0) {
        const char* outputPath = capturedOutput ? capturedOutput->c_str() : "/dev/null";
        const int outputFlags = capturedOutput ? (O_WRONLY | O_CREAT | O_EXCL) : O_WRONLY;
        setupError = ::posix_spawn_file_actions_addopen(&fileActions, STDOUT_FILENO,
                                                         outputPath, outputFlags, 0600);
    }
    if (setupError == 0) setupError = ::posix_spawn_file_actions_adddup2(&fileActions, STDOUT_FILENO, STDERR_FILENO);
#if defined(__GLIBC__) && defined(__GLIBC_PREREQ) && __GLIBC_PREREQ(2, 29)
    if (setupError == 0) setupError = ::posix_spawn_file_actions_addchdir_np(&fileActions, scratch.c_str());
#else
    setupError = ENOTSUP;
#endif
#if defined(__GLIBC__) && defined(__GLIBC_PREREQ) && __GLIBC_PREREQ(2, 34)
    if (setupError == 0) setupError = ::posix_spawn_file_actions_addclosefrom_np(&fileActions, 3);
#else
    setupError = ENOTSUP;
#endif
    if (setupError != 0) return {ChildOutcome::State::io_error, 0, setupError};

    sigset_t emptyMask;
    sigemptyset(&emptyMask);
    sigset_t defaultSignals;
    sigemptyset(&defaultSignals);
    sigaddset(&defaultSignals, SIGINT);
    sigaddset(&defaultSignals, SIGTERM);
    sigaddset(&defaultSignals, SIGPIPE);
    sigaddset(&defaultSignals, SIGCHLD);
    setupError = ::posix_spawnattr_setsigmask(&attributes, &emptyMask);
    if (setupError == 0) setupError = ::posix_spawnattr_setsigdefault(&attributes, &defaultSignals);
    if (setupError == 0) setupError = ::posix_spawnattr_setpgroup(&attributes, 0);
    if (setupError == 0) {
        setupError = ::posix_spawnattr_setflags(&attributes,
            POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETPGROUP);
    }
    if (setupError != 0) return {ChildOutcome::State::io_error, 0, setupError};

    std::vector<char*> argv;
    argv.reserve(boundedArguments.size() + 1);
    for (const std::string& argument : boundedArguments) {
        argv.push_back(const_cast<char*>(argument.c_str()));
    }
    argv.push_back(nullptr);
    const std::string home = "HOME=" + scratch.string();
    const std::string temporary = "TMPDIR=" + scratch.string();
    std::array<char*, 6> environment{
        const_cast<char*>("PATH=/usr/bin:/bin"), const_cast<char*>("LANG=C"),
        const_cast<char*>("LC_ALL=C"), const_cast<char*>(home.c_str()),
        const_cast<char*>(temporary.c_str()), nullptr};

    pid_t pid = -1;
    const int spawnError = ::posix_spawn(&pid, kPrlimitPath, &fileActions,
                                         &attributes, argv.data(), environment.data());
    if (spawnError != 0) {
        return {spawnError == ENOENT ? ChildOutcome::State::spawn_error
                                     : ChildOutcome::State::io_error,
                0, spawnError};
    }
    bool reaped = false;
    struct ChildGuard {
        pid_t pid;
        bool* reaped;
        ~ChildGuard() { terminate_and_reap(pid, *reaped); }
    } childGuard{pid, &reaped};

    for (;;) {
        if (stop.stop_requested()) {
            terminate_and_reap(pid, reaped);
            return {ChildOutcome::State::cancelled, 0, 0};
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            terminate_and_reap(pid, reaped);
            return {ChildOutcome::State::deadline, 0, 0};
        }
        int status = 0;
        const pid_t waited = ::waitpid(pid, &status, WNOHANG);
        if (waited == pid) {
            reaped = true;
            if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
                return {ChildOutcome::State::success, 0, 0};
            }
            return {ChildOutcome::State::failed,
                    WIFEXITED(status) ? WEXITSTATUS(status) : 128 + (WIFSIGNALED(status) ? WTERMSIG(status) : 0), 0};
        }
        if (waited < 0 && errno != EINTR) {
            const int savedErrno = errno;
            terminate_and_reap(pid, reaped);
            return {ChildOutcome::State::io_error, 0, savedErrno};
        }
        if (monitoredOutput) {
            struct stat outputMetadata {};
            if (::stat(monitoredOutput->c_str(), &outputMetadata) == 0 &&
                outputMetadata.st_size >= 0 &&
                static_cast<std::uint64_t>(outputMetadata.st_size) > maxFileBytes) {
                terminate_and_reap(pid, reaped);
                return {ChildOutcome::State::output_limit, 0, 0};
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

Result<void> process_error(const ChildOutcome& outcome, std::string_view step) {
    switch (outcome.state) {
    case ChildOutcome::State::success: return {};
    case ChildOutcome::State::spawn_error:
        return std::unexpected(make_error(ErrorCode::unavailable,
            "trusted /usr/bin/prlimit bounded launcher disappeared before " + std::string(step)));
    case ChildOutcome::State::cancelled:
        return std::unexpected(make_error(ErrorCode::cancelled,
            "stretch cancelled during " + std::string(step)));
    case ChildOutcome::State::deadline:
        return std::unexpected(make_error(ErrorCode::deadline_exceeded,
            "stretch deadline exceeded during " + std::string(step)));
    case ChildOutcome::State::output_limit:
        return std::unexpected(make_error(ErrorCode::resource_limit,
            "Rubber Band exceeded its bounded output file during " + std::string(step)));
    case ChildOutcome::State::io_error:
        return std::unexpected(make_error(ErrorCode::io_error,
            "could not safely run Rubber Band during " + std::string(step) +
            ": " + std::strerror(outcome.errorNumber)));
    case ChildOutcome::State::failed:
        return std::unexpected(make_error(ErrorCode::process_failed,
            "Rubber Band failed during " + std::string(step) +
            " (exit status " + std::to_string(outcome.exitStatus) + ")"));
    }
    return std::unexpected(make_error(ErrorCode::process_failed, "unknown Rubber Band failure"));
}

Result<std::string> processor_version(const std::filesystem::path& scratch,
                                      std::chrono::steady_clock::time_point deadline,
                                      std::stop_token stop) {
    const std::filesystem::path captured = scratch / "version.txt";
    const ChildOutcome outcome = run_child({std::string(kRubberBandPath), "--version"},
        scratch, captured, captured, kMaxVersionOutputBytes, deadline, stop);
    auto checked = process_error(outcome, "version query");
    if (!checked) return std::unexpected(checked.error());
    const int fd = ::open(captured.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
        return std::unexpected(make_error(ErrorCode::invalid_output,
                                          "Rubber Band version output is missing"));
    }
    struct stat metadata {};
    std::array<char, kMaxVersionOutputBytes + 1> bytes{};
    const bool validMetadata = ::fstat(fd, &metadata) == 0 && S_ISREG(metadata.st_mode) &&
                               metadata.st_size >= 0 &&
                               static_cast<std::uint64_t>(metadata.st_size) <= kMaxVersionOutputBytes;
    ssize_t count = -1;
    if (validMetadata) {
        std::size_t received = 0;
        const std::size_t expected = static_cast<std::size_t>(metadata.st_size);
        while (received < expected) {
            const ssize_t amount = ::read(fd, bytes.data() + received, expected - received);
            if (amount < 0 && errno == EINTR) continue;
            if (amount <= 0) break;
            received += static_cast<std::size_t>(amount);
        }
        if (received == expected) count = static_cast<ssize_t>(received);
    }
    const int savedErrno = errno;
    ::close(fd);
    errno = savedErrno;
    if (count <= 0 || count > static_cast<ssize_t>(kMaxVersionOutputBytes)) {
        return std::unexpected(make_error(ErrorCode::invalid_output,
                                          "Rubber Band version output is empty or too large"));
    }
    std::string version(bytes.data(), static_cast<std::size_t>(count));
    while (!version.empty() && (version.back() == '\n' || version.back() == '\r' ||
                                version.back() == ' ' || version.back() == '\t')) {
        version.pop_back();
    }
    if (version.empty() || version.find('\0') != std::string::npos) {
        return std::unexpected(make_error(ErrorCode::invalid_output,
                                          "Rubber Band returned invalid version metadata"));
    }
    return version;
}

struct SegmentPlan {
    std::uint64_t sourceStart{};
    std::uint64_t sourceEnd{};
    std::uint64_t targetStart{};
    std::uint64_t targetEnd{};
    std::uint64_t expandedSourceStart{};
    std::uint64_t expandedSourceEnd{};
    std::uint64_t expandedOutputFrames{};
    std::uint64_t maxOutputFrames{};
    std::uint64_t coreOffset{};
    double ratio{};
    std::vector<Stereo> processed;
};

std::string ratio_argument(double ratio) {
    std::array<char, 64> buffer{};
    const auto converted = std::to_chars(buffer.data(), buffer.data() + buffer.size(),
                                         ratio, std::chars_format::general,
                                         std::numeric_limits<double>::max_digits10);
    if (converted.ec != std::errc{}) return {};
    return "-t" + std::string(buffer.data(), converted.ptr);
}

} // namespace

Result<StretchResult> stretch_stereo(std::span<const Stereo> source,
                                     std::uint32_t sampleRate,
                                     const StretchRequest& request,
                                     const Options& options,
                                     std::stop_token stop) {
    try {
        if (stop.stop_requested()) {
            return std::unexpected(make_error(ErrorCode::cancelled, "stretch cancelled before starting"));
        }
        const auto maxFrameCoordinate = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
        if (sampleRate < kMinimumSampleRate || sampleRate > kMaximumSampleRate ||
            request.sourceEndFrame <= request.sourceStartFrame ||
            request.targetEndFrame <= request.targetStartFrame ||
            request.sourceEndFrame > maxFrameCoordinate || request.targetEndFrame > maxFrameCoordinate ||
            request.sourceEndFrame - request.sourceStartFrame != source.size() ||
            source.empty()) {
            return std::unexpected(make_error(ErrorCode::invalid_argument,
                                              "invalid sample rate, empty PCM, or inconsistent absolute frame endpoints"));
        }
        if (source.size() > options.maxSourceFrames ||
            request.targetEndFrame - request.targetStartFrame > options.maxTargetFrames ||
            options.maxSourceFrames == 0 || options.maxSourceFrames > kHardMaxSourceFrames ||
            options.maxTargetFrames == 0 || options.maxTargetFrames > kHardMaxTargetFrames ||
            options.maxIntermediateFrames == 0 ||
            options.maxIntermediateFrames > kHardMaxIntermediateFrames ||
            options.maxKnots == 0 || options.maxKnots > kHardMaxKnots ||
            request.knots.size() > options.maxKnots || options.timeout.count() <= 0 ||
            options.timeout > std::chrono::hours(1) ||
            options.crossfadeMilliseconds > kMaximumCrossfadeMilliseconds) {
            return std::unexpected(make_error(ErrorCode::resource_limit,
                                              "stretch request exceeds configured frame, knot, or deadline bounds"));
        }
        double peak = 0.0;
        for (const Stereo& sample : source) {
            if (!std::isfinite(sample.l) || !std::isfinite(sample.r)) {
                return std::unexpected(make_error(ErrorCode::invalid_argument,
                                                  "source PCM contains NaN or infinity"));
            }
            peak = std::max(peak, std::abs(static_cast<double>(sample.l)));
            peak = std::max(peak, std::abs(static_cast<double>(sample.r)));
        }

        std::vector<FrameKnot> knots;
        knots.reserve(request.knots.size() + 2);
        knots.push_back({request.sourceStartFrame, request.targetStartFrame});
        std::uint64_t previousSource = request.sourceStartFrame;
        std::uint64_t previousTarget = request.targetStartFrame;
        for (const FrameKnot& knot : request.knots) {
            if (knot.sourceFrame <= previousSource || knot.sourceFrame >= request.sourceEndFrame ||
                knot.targetFrame <= previousTarget || knot.targetFrame >= request.targetEndFrame) {
                return std::unexpected(make_error(ErrorCode::invalid_argument,
                                                  "stretch knots must be strictly increasing and inside both endpoints"));
            }
            const std::uint64_t sourceLength = knot.sourceFrame - previousSource;
            const std::uint64_t targetLength = knot.targetFrame - previousTarget;
            const long double ratio = static_cast<long double>(targetLength) /
                                      static_cast<long double>(sourceLength);
            if (ratio < 0.5L || ratio > 2.0L) {
                return std::unexpected(make_error(ErrorCode::invalid_argument,
                                                  "each piecewise stretch ratio must be within [0.5, 2.0]"));
            }
            knots.push_back(knot);
            previousSource = knot.sourceFrame;
            previousTarget = knot.targetFrame;
        }
        knots.push_back({request.sourceEndFrame, request.targetEndFrame});
        for (std::size_t i = 1; i < knots.size(); ++i) {
            const std::uint64_t sourceLength = knots[i].sourceFrame - knots[i - 1].sourceFrame;
            const std::uint64_t targetLength = knots[i].targetFrame - knots[i - 1].targetFrame;
            const long double ratio = static_cast<long double>(targetLength) /
                                      static_cast<long double>(sourceLength);
            if (ratio < 0.5L || ratio > 2.0L) {
                return std::unexpected(make_error(ErrorCode::invalid_argument,
                                                  "each piecewise stretch ratio must be within [0.5, 2.0]"));
            }
        }

        const std::uint64_t targetFrames = request.targetEndFrame - request.targetStartFrame;
        StretchResult result;
        result.targetStartFrame = request.targetStartFrame;
        result.targetEndFrame = request.targetEndFrame;
        result.recipe.schemaVersion = 1;
        result.recipe.sampleRate = sampleRate;
        result.recipe.sourceStartFrame = request.sourceStartFrame;
        result.recipe.sourceEndFrame = request.sourceEndFrame;
        result.recipe.targetStartFrame = request.targetStartFrame;
        result.recipe.targetEndFrame = request.targetEndFrame;
        result.recipe.knots = knots;
        result.recipe.crossfadeFrames = request.knots.empty() ? 0U :
            static_cast<std::uint32_t>((static_cast<std::uint64_t>(sampleRate) *
                                        options.crossfadeMilliseconds + 500ULL) / 1'000ULL);

        bool identity = request.sourceEndFrame - request.sourceStartFrame == targetFrames;
        if (identity) {
            for (std::size_t i = 1; i < knots.size(); ++i) {
                if (knots[i].sourceFrame - knots[i - 1].sourceFrame !=
                    knots[i].targetFrame - knots[i - 1].targetFrame) {
                    identity = false;
                    break;
                }
            }
        }
        if (identity) {
            result.samples.assign(source.begin(), source.end());
            result.recipe.identity = true;
            result.recipe.crossfadeFrames = 0;
            result.recipe.processorVersion = "not-invoked (identity bypass)";
            return result;
        }
        result.recipe.identity = false;
        const std::uint64_t defaultContext = std::max<std::uint64_t>(1, sampleRate / 2U);
        const std::uint64_t context = options.contextFrames == 0 ? defaultContext : options.contextFrames;
        result.recipe.contextFrames = request.knots.empty() ? 0 : context;
        std::uint64_t fadeFrames = result.recipe.crossfadeFrames;
        if (context > options.maxIntermediateFrames ||
            context > std::numeric_limits<std::uint64_t>::max() / 2ULL) {
            return std::unexpected(make_error(ErrorCode::resource_limit,
                                              "configured knot context exceeds the intermediate frame bound"));
        }
        std::vector<SegmentPlan> segments;
        segments.reserve(knots.size() - 1);
        std::uint64_t plannedIntermediateFrames = 0;
        const std::uint64_t maxProcessFrames = options.maxIntermediateFrames;
        const std::uint64_t outputAllowance = std::max<std::uint64_t>(4'096, sampleRate / 20U);
        for (std::size_t i = 1; i < knots.size(); ++i) {
            const FrameKnot& begin = knots[i - 1];
            const FrameKnot& end = knots[i];
            SegmentPlan plan;
            plan.sourceStart = begin.sourceFrame;
            plan.sourceEnd = end.sourceFrame;
            plan.targetStart = begin.targetFrame;
            plan.targetEnd = end.targetFrame;
            const std::uint64_t leftContext = std::min(context, plan.sourceStart - request.sourceStartFrame);
            const std::uint64_t rightContext = std::min(context, request.sourceEndFrame - plan.sourceEnd);
            plan.expandedSourceStart = plan.sourceStart - leftContext;
            plan.expandedSourceEnd = plan.sourceEnd + rightContext;
            const std::uint64_t sourceLength = plan.sourceEnd - plan.sourceStart;
            const std::uint64_t targetLength = plan.targetEnd - plan.targetStart;
            plan.ratio = static_cast<double>(targetLength) / static_cast<double>(sourceLength);
            const std::uint64_t expandedInputFrames = plan.expandedSourceEnd - plan.expandedSourceStart;
            const auto expandedOutput = rounded_scale(expandedInputFrames, targetLength, sourceLength);
            const auto coreOffset = rounded_scale(leftContext, targetLength, sourceLength);
            std::uint64_t maxOutputFrames = 0;
            const bool outputBoundValid = expandedOutput &&
                checked_add(*expandedOutput, outputAllowance, maxOutputFrames);
            if (!expandedOutput || !coreOffset || !outputBoundValid ||
                *expandedOutput > maxProcessFrames || maxOutputFrames > maxProcessFrames ||
                *coreOffset > *expandedOutput ||
                !checked_add(plannedIntermediateFrames, maxOutputFrames, plannedIntermediateFrames) ||
                plannedIntermediateFrames > options.maxIntermediateFrames) {
                return std::unexpected(make_error(ErrorCode::resource_limit,
                                                  "context-expanded segment outputs exceed the intermediate frame bound"));
            }
            plan.expandedOutputFrames = *expandedOutput;
            plan.maxOutputFrames = maxOutputFrames;
            plan.coreOffset = *coreOffset;
            fadeFrames = std::min(fadeFrames, targetLength / std::uint64_t{2});
            segments.push_back(std::move(plan));
        }
        if (targetFrames > std::numeric_limits<std::size_t>::max()) {
            return std::unexpected(make_error(ErrorCode::resource_limit,
                                              "target output cannot be represented in memory"));
        }
        // Clip the requested fade half-width to the exact target segment lengths
        // and to the context that the planned crops can actually provide.
        for (std::size_t i = 1; i < segments.size(); ++i) {
            const SegmentPlan& left = segments[i - 1];
            const SegmentPlan& right = segments[i];
            std::uint64_t leftCoreEnd = 0;
            if (!checked_add(left.coreOffset, left.targetEnd - left.targetStart, leftCoreEnd)) {
                return std::unexpected(make_error(ErrorCode::resource_limit,
                                                  "context-expanded segment endpoint overflowed"));
            }
            const std::uint64_t leftSupport = left.expandedOutputFrames > leftCoreEnd
                ? left.expandedOutputFrames - leftCoreEnd : 0;
            fadeFrames = std::min(fadeFrames, std::min(leftSupport, right.coreOffset));
        }
        result.recipe.crossfadeFrames = static_cast<std::uint32_t>(fadeFrames);

        if (!trusted_rubberband_available()) {
            return std::unexpected(make_error(ErrorCode::unavailable,
                "pitch-preserving stretch requires trusted /usr/bin/rubberband and /usr/bin/prlimit"));
        }

        const auto deadline = std::chrono::steady_clock::now() + options.timeout;
        auto scratchResult = make_scratch_directory();
        if (!scratchResult) return std::unexpected(scratchResult.error());
        ScratchDirectory scratch = std::move(*scratchResult);
        auto versionResult = processor_version(scratch.path, deadline, stop);
        if (!versionResult) return std::unexpected(versionResult.error());
        result.recipe.processorVersion = *versionResult;

        const float inputScale = peak > 0.8 ? static_cast<float>(0.8 / peak) : 1.0F;
        const float outputRestore = 1.0F / inputScale;
        result.samples.resize(static_cast<std::size_t>(targetFrames));
        for (std::size_t i = 0; i < segments.size(); ++i) {
            if (stop.stop_requested()) {
                return std::unexpected(make_error(ErrorCode::cancelled,
                                                  "stretch cancelled between segment renders"));
            }
            SegmentPlan& plan = segments[i];
            const std::filesystem::path inputPath = scratch.path / ("segment-" + std::to_string(i) + ".wav");
            const std::filesystem::path outputPath = scratch.path / ("render-" + std::to_string(i) + ".wav");
            const std::uint64_t sourceIndex = plan.expandedSourceStart - request.sourceStartFrame;
            const std::uint64_t expandedInputFrames = plan.expandedSourceEnd - plan.expandedSourceStart;
            if (!write_input_wave(inputPath, source, sourceIndex, expandedInputFrames,
                                  sampleRate, inputScale)) {
                return std::unexpected(make_error(ErrorCode::io_error,
                                                  "could not write bounded float32 stretch input"));
            }
            const std::string ratio = ratio_argument(plan.ratio);
            if (ratio.empty()) {
                return std::unexpected(make_error(ErrorCode::invalid_argument,
                                                  "could not format stretch ratio"));
            }
            const std::uint64_t processBoundFrames = plan.maxOutputFrames;
            if (processBoundFrames > (std::numeric_limits<std::uint64_t>::max() - kWaveHeaderAllowance) / 8ULL) {
                return std::unexpected(make_error(ErrorCode::resource_limit,
                                                  "intermediate output byte limit overflowed"));
            }
            const std::uint64_t maxOutputBytes = processBoundFrames * 8ULL + kWaveHeaderAllowance;
            const ChildOutcome outcome = run_child(
                {std::string(kRubberBandPath), "-3", "--no-threads", ratio, "--quiet",
                 inputPath.string(), outputPath.string()},
                scratch.path, std::nullopt, outputPath, maxOutputBytes, deadline, stop);
            auto childChecked = process_error(outcome, "segment render");
            if (!childChecked) return std::unexpected(childChecked.error());
            auto waveResult = read_float_wave(outputPath, sampleRate, processBoundFrames,
                                              maxOutputBytes);
            if (!waveResult) return std::unexpected(waveResult.error());
            plan.processed = std::move(waveResult->samples);
            const std::uint64_t segmentTargetFrames = plan.targetEnd - plan.targetStart;
            std::uint64_t coreEnd = 0;
            if (!checked_add(plan.coreOffset, segmentTargetFrames, coreEnd) ||
                coreEnd > plan.processed.size()) {
                return std::unexpected(make_error(ErrorCode::invalid_output,
                    "Rubber Band produced too few frames for the exact segment crop; no padding was applied"));
            }
            for (std::uint64_t frame = 0; frame < segmentTargetFrames; ++frame) {
                Stereo sample = plan.processed[static_cast<std::size_t>(plan.coreOffset + frame)];
                sample.l *= outputRestore;
                sample.r *= outputRestore;
                if (!std::isfinite(sample.l) || !std::isfinite(sample.r)) {
                    return std::unexpected(make_error(ErrorCode::invalid_output,
                                                      "restored stretch PCM exceeded float headroom"));
                }
                const std::uint64_t outputIndex = plan.targetStart - request.targetStartFrame + frame;
                result.samples[static_cast<std::size_t>(outputIndex)] = sample;
            }
            std::error_code ignored;
            std::filesystem::remove(inputPath, ignored);
            std::filesystem::remove(outputPath, ignored);
        }

        // Rubber Band may return less context than the estimate; use only the
        // support present in the verified output buffers.
        for (std::size_t i = 1; i < segments.size(); ++i) {
            const SegmentPlan& left = segments[i - 1];
            const SegmentPlan& right = segments[i];
            const std::uint64_t leftCoreEnd =
                left.coreOffset + (left.targetEnd - left.targetStart);
            const std::uint64_t leftSupport = left.processed.size() > leftCoreEnd
                ? static_cast<std::uint64_t>(left.processed.size()) - leftCoreEnd : 0;
            fadeFrames = std::min(fadeFrames, std::min(leftSupport, right.coreOffset));
        }
        result.recipe.crossfadeFrames = static_cast<std::uint32_t>(fadeFrames);
        if (fadeFrames != 0) {
            for (std::size_t i = 1; i < segments.size(); ++i) {
                const std::uint64_t boundary = segments[i].targetStart;
                const std::uint64_t fadeStart = boundary - fadeFrames;
                const std::uint64_t fadeCount = fadeFrames * 2ULL;
                const SegmentPlan& left = segments[i - 1];
                const SegmentPlan& right = segments[i];
                for (std::uint64_t offset = 0; offset < fadeCount; ++offset) {
                    const std::uint64_t targetFrame = fadeStart + offset;
                    const std::int64_t leftLocal = static_cast<std::int64_t>(targetFrame) -
                                                   static_cast<std::int64_t>(left.targetStart);
                    const std::int64_t rightLocal = static_cast<std::int64_t>(targetFrame) -
                                                    static_cast<std::int64_t>(right.targetStart);
                    const std::int64_t leftIndex = static_cast<std::int64_t>(left.coreOffset) + leftLocal;
                    const std::int64_t rightIndex = static_cast<std::int64_t>(right.coreOffset) + rightLocal;
                    if (leftIndex < 0 || rightIndex < 0 ||
                        static_cast<std::uint64_t>(leftIndex) >= left.processed.size() ||
                        static_cast<std::uint64_t>(rightIndex) >= right.processed.size()) {
                        return std::unexpected(make_error(ErrorCode::invalid_output,
                                                          "Rubber Band did not provide the requested exact crossfade context"));
                    }
                    const double blend = (static_cast<double>(offset) + 0.5) /
                                         static_cast<double>(fadeCount);
                    const Stereo a = left.processed[static_cast<std::size_t>(leftIndex)];
                    const Stereo b = right.processed[static_cast<std::size_t>(rightIndex)];
                    Stereo mixed{static_cast<float>((static_cast<double>(a.l) * (1.0 - blend) +
                                                     static_cast<double>(b.l) * blend) * outputRestore),
                                 static_cast<float>((static_cast<double>(a.r) * (1.0 - blend) +
                                                     static_cast<double>(b.r) * blend) * outputRestore)};
                    if (!std::isfinite(mixed.l) || !std::isfinite(mixed.r)) {
                        return std::unexpected(make_error(ErrorCode::invalid_output,
                                                          "crossfade produced non-finite restored PCM"));
                    }
                    result.samples[static_cast<std::size_t>(targetFrame - request.targetStartFrame)] = mixed;
                }
            }
        }
        return result;
    } catch (const std::bad_alloc&) {
        return std::unexpected(make_error(ErrorCode::resource_limit,
                                          "bounded stretch allocation failed"));
    } catch (const std::filesystem::filesystem_error&) {
        return std::unexpected(make_error(ErrorCode::io_error,
                                          "filesystem failure while processing stretch scratch"));
    } catch (...) {
        return std::unexpected(make_error(ErrorCode::io_error,
                                          "unexpected failure while processing offline stretch"));
    }
}

} // namespace divisi::elastic
