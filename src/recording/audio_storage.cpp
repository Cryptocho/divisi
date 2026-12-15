#include "audio_storage.hpp"

#include <nlohmann/json.hpp>
#include <openssl/evp.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <dirent.h>
#include <fcntl.h>
#include <filesystem>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace divisi::recording {
namespace {

using Json = nlohmann::json;
bool is_nonnegative_integer(const Json& value) {
    if (value.is_number_unsigned()) return true;
    return value.type() == Json::value_t::number_integer &&
           value.get<std::int64_t>() >= 0;
}
constexpr std::string_view kManifestName = "manifest.json";
constexpr std::string_view kSegmentDescriptorName = "segment.json";
constexpr std::string_view kStoreName = "recordings";
constexpr std::string_view kFormat = "divisi.audio-take";
constexpr std::uint32_t kFormatVersion = 1;
constexpr std::uint64_t kMaximumTakeFrames = 50'000'000;
constexpr std::uint32_t kMaximumTracks = 64;
constexpr std::uint32_t kMaximumBlockFrames = 65'536;
constexpr std::uint32_t kMaximumSegmentFrames = 3'840'000;
constexpr std::uint32_t kMaximumSegments = 4'096;
constexpr std::uint32_t kMaximumRunsPerSegment = 4'096;
constexpr std::uint32_t kMaximumMaterialFiles = 65'536;
constexpr std::uint64_t kMaximumTakeBytes = 16ULL * 1024 * 1024 * 1024;
constexpr std::uint64_t kMaximumManifestBytes = 4 * 1024 * 1024;
constexpr std::uint64_t kMaximumSegmentDescriptorBytes = 2 * 1024 * 1024;
constexpr std::uint64_t kWavHeaderBytes = 44;
constexpr std::uint64_t kStereoFloatFrameBytes = 8;
constexpr std::uint64_t kMaximumWavDataBytes = std::numeric_limits<std::uint32_t>::max() - 36ULL;

class Fd final {
public:
    Fd() noexcept = default;
    explicit Fd(int value) noexcept : value_(value) {}
    ~Fd() { reset(); }
    Fd(Fd&& other) noexcept : value_(std::exchange(other.value_, -1)) {}
    Fd& operator=(Fd&& other) noexcept {
        if (this != &other) reset(std::exchange(other.value_, -1));
        return *this;
    }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    [[nodiscard]] int get() const noexcept { return value_; }
    [[nodiscard]] explicit operator bool() const noexcept { return value_ >= 0; }
    int release() noexcept { return std::exchange(value_, -1); }
    void reset(int value = -1) noexcept {
        if (value_ >= 0) {
            int result;
            do { result = ::close(value_); } while (result < 0 && errno == EINTR);
        }
        value_ = value;
    }
private:
    int value_{-1};
};

[[noreturn]] void fail(std::string_view what) {
    throw std::runtime_error(std::string(what));
}

void require(bool condition, std::string_view what) {
    if (!condition) fail(what);
}

bool add_overflows(std::uint64_t a, std::uint64_t b) noexcept {
    return b > std::numeric_limits<std::uint64_t>::max() - a;
}

std::uint64_t checked_add(std::uint64_t a, std::uint64_t b, std::string_view message) {
    if (add_overflows(a, b)) fail(message);
    return a + b;
}

bool safe_text(std::string_view value, std::size_t maximum, bool allowEmpty = true) noexcept {
    if ((!allowEmpty && value.empty()) || value.size() > maximum) return false;
    for (const unsigned char c : value) {
        if (c == 0 || c < 0x20 || c == 0x7f) return false;
    }
    return true;
}

bool valid_take_id(std::string_view id) noexcept {
    if (id.size() != 36) return false;
    for (std::size_t i = 0; i < id.size(); ++i) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (id[i] != '-') return false;
        } else if (!((id[i] >= '0' && id[i] <= '9') || (id[i] >= 'a' && id[i] <= 'f'))) {
            return false;
        }
    }
    return true;
}

bool valid_route(const AudioTakeRoute& route) noexcept {
    return safe_text(route.trackId, 128, false);
}

void validate_request(const AudioTakeRequest& request) {
    require(valid_take_id(request.takeId), "take ID must be a lowercase UUID");
    require(safe_text(request.projectId, 256, false), "invalid project identity");
    require(safe_text(request.sessionIdentity, 512), "invalid session identity");
    require(safe_text(request.branch, 256, false), "invalid branch identity");
    require(safe_text(request.expectedHead, 256, false), "invalid expected head");
    require(safe_text(request.sourceSerial, 512), "invalid source identity");
    require(request.startFrame < request.endFrame, "take range must be non-empty");
    require(request.endFrame - request.startFrame <= kMaximumTakeFrames,
            "take range exceeds the bounded recording limit");
    require(request.sampleRate >= 8'000 && request.sampleRate <= 384'000,
            "unsupported recording sample rate");
    require(request.sourceChannels >= 1 && request.sourceChannels <= 64,
            "unsupported source channel count");
    require(request.maximumFramesPerBlock >= 1 &&
                request.maximumFramesPerBlock <= kMaximumBlockFrames,
            "invalid maximum input block size");
    require(request.ringSlots >= 2 && request.ringSlots <= 4096,
            "invalid bounded ring capacity");
    require(request.maximumGapRecords >= 1 && request.maximumGapRecords <= 65'536,
            "invalid maximum gap count");
    require(!request.routes.empty() && request.routes.size() <= kMaximumTracks,
            "take must contain one to sixty-four routes");
    const std::uint64_t maximumWavFrames = kMaximumWavDataBytes / kStereoFloatFrameBytes;
    require(request.endFrame - request.startFrame <= maximumWavFrames,
            "take exceeds the WAV asset size limit");
    const auto segmentFrames = std::min<std::uint64_t>(kMaximumSegmentFrames,
                                                        static_cast<std::uint64_t>(request.sampleRate) * 10);
    const auto groups = (request.endFrame - request.startFrame + segmentFrames - 1) / segmentFrames;
    require(groups * request.routes.size() <= kMaximumMaterialFiles,
            "take would create too many bounded route assets");
    require((request.endFrame - request.startFrame) * kStereoFloatFrameBytes * request.routes.size()
                <= kMaximumTakeBytes,
            "take exceeds the aggregate disk storage limit");
    std::set<std::string, std::less<>> ids;
    for (const auto& route : request.routes) {
        require(valid_route(route), "invalid audio route identity");
        require(ids.insert(route.trackId).second, "duplicate target track in audio take");
        require(route.inputLeftChannel < request.sourceChannels,
                "left input channel is outside the selected source");
        if (route.inputRightChannel) {
            require(*route.inputRightChannel < request.sourceChannels,
                    "right input channel is outside the selected source");
        }
    }
}

void validate_project_path(const std::filesystem::path& path) {
    require(path.is_absolute(), "project directory must be an absolute selected path");
    for (const auto& component : path) {
        const std::string part = component.string();
        require(part != ".." && part != ".", "project path contains traversal");
    }
}

void ensure_directory_stat(int fd, bool privateDirectory) {
    struct stat st {};
    require(::fstat(fd, &st) == 0 && S_ISDIR(st.st_mode),
            "selected storage entry is not a directory");
    require(st.st_uid == ::geteuid(), "private take directory has a different owner");
    if (privateDirectory) {
        require((st.st_mode & 0077) == 0, "private take directory permissions are too broad");
    }
}

void ensure_regular_stat(int fd) {
    struct stat st {};
    require(::fstat(fd, &st) == 0 && S_ISREG(st.st_mode),
            "take entry is not a regular file");
    require(st.st_uid == ::geteuid(), "take file has a different owner");
    require((st.st_mode & 0077) == 0, "take file permissions are too broad");
    require(st.st_nlink == 1, "take file has an unexpected hard link");
}

Fd open_project_directory(const std::filesystem::path& path) {
    validate_project_path(path);
    Fd current(::open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    require(static_cast<bool>(current), "cannot open filesystem root safely");
    for (const auto& component : path.relative_path()) {
        const std::string name = component.string();
        if (name.empty()) continue;
        require(name != "." && name != ".." && name.find('/') == std::string::npos,
                "project path contains an unsafe component");
        const int next = ::openat(current.get(), name.c_str(),
                                  O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        require(next >= 0, "project path contains a missing or symbolic-link component");
        current.reset(next);
    }
    ensure_directory_stat(current.get(), false);
    return current;
}

Fd open_recordings_directory(int projectFd, bool create) {
    if (create) {
        if (::mkdirat(projectFd, kStoreName.data(), 0700) != 0 && errno != EEXIST) {
            fail("cannot create private recordings directory");
        }
    }
    const int fd = ::openat(projectFd, kStoreName.data(),
                            O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
        if (!create && errno == ENOENT) return {};
        fail("cannot open private recordings directory safely");
    }
    Fd result(fd);


    struct stat st {};
    require(::fstat(result.get(), &st) == 0, "cannot inspect private recordings directory");
    if ((st.st_mode & 0077) != 0) {
        require(st.st_uid == ::geteuid() && create && ::fchmod(result.get(), 0700) == 0,
                "recordings directory is not private");
    }
    ensure_directory_stat(result.get(), true);
    if (create) require(::fsync(projectFd) == 0, "cannot persist recordings directory");
    return result;
}

Fd open_take_directory(int recordingsFd, std::string_view takeId, bool create) {
    require(valid_take_id(takeId), "take ID must be a lowercase UUID");
    const std::string name(takeId);
    if (create) {
        if (::mkdirat(recordingsFd, name.c_str(), 0700) != 0) {
            fail(errno == EEXIST ? "take ID already exists" : "cannot create private take directory");
        }
        require(::fsync(recordingsFd) == 0, "cannot persist private take directory");
    }
    const int fd = ::openat(recordingsFd, name.c_str(),
                            O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    require(fd >= 0, "cannot open take directory safely");
    Fd result(fd);
    ensure_directory_stat(result.get(), true);
    return result;
}

Fd open_directory_at(int parentFd, std::string_view name) {
    require(!name.empty() && name.find('/') == std::string_view::npos && name != "." && name != "..",
            "unsafe directory entry name");
    const std::string owned(name);
    const int fd = ::openat(parentFd, owned.c_str(),
                            O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    require(fd >= 0, "cannot safely open take segment directory");
    Fd result(fd);
    ensure_directory_stat(result.get(), true);
    return result;
}

Fd open_file_at(int parentFd, std::string_view name, int flags, mode_t mode = 0600) {
    require(!name.empty() && name.find('/') == std::string_view::npos && name != "." && name != "..",
            "unsafe take filename");
    const std::string owned(name);
    const int fd = ::openat(parentFd, owned.c_str(),
                            flags | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, mode);
    require(fd >= 0, "cannot safely open take file");
    Fd result(fd);
    ensure_regular_stat(result.get());
    return result;
}

void write_all(int fd, const void* buffer, std::size_t length) {
    const auto* bytes = static_cast<const std::byte*>(buffer);
    std::size_t offset = 0;
    while (offset < length) {
        const ssize_t count = ::write(fd, bytes + offset, length - offset);
        if (count < 0 && errno == EINTR) continue;
        require(count > 0, "short write in private take storage");
        offset += static_cast<std::size_t>(count);
    }
}

void pwrite_all(int fd, const void* buffer, std::size_t length, off_t start) {
    const auto* bytes = static_cast<const std::byte*>(buffer);
    std::size_t offset = 0;
    while (offset < length) {
        const ssize_t count = ::pwrite(fd, bytes + offset, length - offset,
                                       start + static_cast<off_t>(offset));
        if (count < 0 && errno == EINTR) continue;
        require(count > 0, "short metadata write in private take storage");
        offset += static_cast<std::size_t>(count);
    }
}

void pread_all(int fd, void* buffer, std::size_t length, off_t start) {
    auto* bytes = static_cast<std::byte*>(buffer);
    std::size_t offset = 0;
    while (offset < length) {
        const ssize_t count = ::pread(fd, bytes + offset, length - offset,
                                      start + static_cast<off_t>(offset));
        if (count < 0 && errno == EINTR) continue;
        require(count > 0, "truncated private take file");
        offset += static_cast<std::size_t>(count);
    }
}

std::uint64_t file_size(int fd, std::uint64_t maximum) {
    struct stat st {};
    require(::fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size >= 0,
            "cannot inspect private take file");
    require(static_cast<std::uint64_t>(st.st_size) <= maximum,
            "private take file exceeds its configured bound");
    return static_cast<std::uint64_t>(st.st_size);
}

std::string read_text_file(int parentFd, std::string_view name, std::uint64_t maximum) {
    Fd fd = open_file_at(parentFd, name, O_RDONLY);
    const std::uint64_t length = file_size(fd.get(), maximum);
    std::string text(static_cast<std::size_t>(length), '\0');
    if (!text.empty()) pread_all(fd.get(), text.data(), text.size(), 0);
    return text;
}

std::vector<std::string> list_names(int directoryFd) {
    const int duplicated = ::openat(directoryFd, ".",
                                    O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    require(duplicated >= 0, "cannot enumerate private take directory");
    DIR* raw = ::fdopendir(duplicated);
    if (!raw) {
        ::close(duplicated);
        fail("cannot enumerate private take directory");
    }
    std::vector<std::string> names;
    errno = 0;
    while (dirent* entry = ::readdir(raw)) {
        const std::string_view name(entry->d_name);
        if (name != "." && name != "..") names.emplace_back(name);
        errno = 0;
    }
    const int readError = errno;
    ::closedir(raw);
    require(readError == 0, "cannot finish enumerating private take directory");
    std::sort(names.begin(), names.end());
    return names;
}

void require_private_regular_at(int dirFd, std::string_view name) {
    struct stat st {};
    const std::string owned(name);
    require(::fstatat(dirFd, owned.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(st.st_mode),
            "unexpected non-file in private take directory");
    require(st.st_uid == ::geteuid() && (st.st_mode & 0077) == 0 && st.st_nlink == 1,
            "unsafe private take file metadata");
}

void require_absent_at(int directoryFd, std::string_view name) {
    struct stat st {};
    const std::string owned(name);
    if (::fstatat(directoryFd, owned.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0) {
        fail("unexpected existing private take entry");
    }
    require(errno == ENOENT, "cannot inspect private take publication target");
}

void replace_file_atomically(int directoryFd, std::string_view destination,
                             std::string_view contents) {
    const std::string target(destination);
    const std::string temporary = target + ".tmp";
    struct stat existing {};
    if (::fstatat(directoryFd, temporary.c_str(), &existing, AT_SYMLINK_NOFOLLOW) == 0) {
        require_private_regular_at(directoryFd, temporary);
        require(::unlinkat(directoryFd, temporary.c_str(), 0) == 0,
                "cannot clear stale private metadata temporary");
    } else {
        require(errno == ENOENT, "cannot inspect private metadata temporary");
    }
    Fd output = open_file_at(directoryFd, temporary,
                             O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (!contents.empty()) write_all(output.get(), contents.data(), contents.size());
    require(::fsync(output.get()) == 0, "cannot persist private take metadata");
    output.reset();
    if (::fstatat(directoryFd, target.c_str(), &existing, AT_SYMLINK_NOFOLLOW) == 0) {
        require_private_regular_at(directoryFd, target);
    } else {
        require(errno == ENOENT, "cannot inspect private take metadata");
    }
    require(::renameat(directoryFd, temporary.c_str(), directoryFd, target.c_str()) == 0,
            "cannot atomically publish private take metadata");
    require(::fsync(directoryFd) == 0, "cannot persist private take metadata directory");
}

void put_u16(std::array<std::byte, kWavHeaderBytes>& header, std::size_t at, std::uint16_t value) {
    header[at] = std::byte(value & 0xffU);
    header[at + 1] = std::byte((value >> 8) & 0xffU);
}
void put_u32(std::array<std::byte, kWavHeaderBytes>& header, std::size_t at, std::uint32_t value) {
    for (unsigned i = 0; i != 4; ++i) header[at + i] = std::byte((value >> (8U * i)) & 0xffU);
}
std::uint16_t get_u16(const std::array<std::byte, kWavHeaderBytes>& header, std::size_t at) {
    return std::to_integer<std::uint16_t>(header[at]) |
           static_cast<std::uint16_t>(std::to_integer<std::uint16_t>(header[at + 1]) << 8U);
}
std::uint32_t get_u32(const std::array<std::byte, kWavHeaderBytes>& header, std::size_t at) {
    std::uint32_t result = 0;
    for (unsigned i = 0; i != 4; ++i) {
        result |= std::to_integer<std::uint32_t>(header[at + i]) << (8U * i);
    }
    return result;
}

std::array<std::byte, kWavHeaderBytes> wav_header(std::uint32_t sampleRate,
                                                  std::uint64_t frames) {
    const std::uint64_t dataBytes = frames * kStereoFloatFrameBytes;
    require(dataBytes <= kMaximumWavDataBytes, "segment exceeds WAV format bounds");
    std::array<std::byte, kWavHeaderBytes> header{};
    auto put_four = [&header](std::size_t at, std::string_view value) {
        for (std::size_t i = 0; i < value.size(); ++i) {
            header[at + i] = std::byte{static_cast<unsigned char>(value[i])};
        }
    };
    put_four(0, "RIFF");
    put_u32(header, 4, static_cast<std::uint32_t>(36 + dataBytes));
    put_four(8, "WAVE");
    put_four(12, "fmt ");
    put_u32(header, 16, 16);
    put_u16(header, 20, 3); // IEEE float
    put_u16(header, 22, 2); // stereo
    put_u32(header, 24, sampleRate);
    put_u32(header, 28, sampleRate * 8U);
    put_u16(header, 32, 8);
    put_u16(header, 34, 32);
    put_four(36, "data");
    put_u32(header, 40, static_cast<std::uint32_t>(dataBytes));
    return header;
}

void patch_wav_header(int fd, std::uint32_t sampleRate, std::uint64_t frames) {
    const auto header = wav_header(sampleRate, frames);
    pwrite_all(fd, header.data(), header.size(), 0);
    const std::uint64_t expected = kWavHeaderBytes + frames * kStereoFloatFrameBytes;
    require(::ftruncate(fd, static_cast<off_t>(expected)) == 0,
            "cannot trim interrupted audio segment");
    require(::fsync(fd) == 0, "cannot sync audio segment");
}

struct WavInfo final {
    std::uint64_t frames{};
    std::uint64_t payloadBytes{};
    std::uint64_t trailingBytes{};
};

WavInfo inspect_wav(int fd, std::uint32_t expectedRate, bool allowUnpatchedHeader) {
    const std::uint64_t size = file_size(fd, kWavHeaderBytes + kMaximumWavDataBytes);
    require(size >= kWavHeaderBytes, "incomplete audio segment header");
    std::array<std::byte, kWavHeaderBytes> header{};
    pread_all(fd, header.data(), header.size(), 0);
    const auto fourcc = [&header](std::size_t at, std::string_view expected) {
        return std::memcmp(header.data() + at, expected.data(), expected.size()) == 0;
    };
    require(fourcc(0, "RIFF") && fourcc(8, "WAVE") && fourcc(12, "fmt ") &&
                fourcc(36, "data"), "invalid WAV segment header");
    require(get_u32(header, 16) == 16 && get_u16(header, 20) == 3 &&
                get_u16(header, 22) == 2 && get_u32(header, 24) == expectedRate &&
                get_u32(header, 28) == expectedRate * 8U && get_u16(header, 32) == 8 &&
                get_u16(header, 34) == 32, "WAV segment configuration mismatch");
    const std::uint64_t payload = size - kWavHeaderBytes;
    const std::uint64_t dataField = get_u32(header, 40);
    if (allowUnpatchedHeader) {
        const auto riffSize = get_u32(header, 4);
        require((dataField == 0 && riffSize == 36) ||
                    (dataField == payload && riffSize == payload + 36),
                "pending WAV header has inconsistent sizes");
    } else {
        require(dataField == payload && get_u32(header, 4) == payload + 36,
                "completed WAV header has an inconsistent size");
    }
    require(payload <= kMaximumWavDataBytes, "WAV payload exceeds format bounds");
    return {payload / kStereoFloatFrameBytes, payload,
            payload % kStereoFloatFrameBytes};
}
void validate_wav_samples(int fd, std::uint64_t frames) {
    constexpr std::size_t chunkBytes = 64 * 1024;
    std::array<std::byte, chunkBytes> buffer{};
    const std::uint64_t totalBytes = frames * kStereoFloatFrameBytes;
    std::uint64_t offset = kWavHeaderBytes;
    while (offset < kWavHeaderBytes + totalBytes) {
        const auto count = static_cast<std::size_t>(
            std::min<std::uint64_t>(buffer.size(), kWavHeaderBytes + totalBytes - offset));
        pread_all(fd, buffer.data(), count, static_cast<off_t>(offset));
        require(count % sizeof(float) == 0, "misaligned float audio payload");
        for (std::size_t at = 0; at < count; at += sizeof(float)) {
            std::uint32_t bits = 0;
            for (unsigned byte = 0; byte != 4; ++byte) {
                bits |= std::to_integer<std::uint32_t>(buffer[at + byte]) << (8U * byte);
            }
            require(std::isfinite(std::bit_cast<float>(bits)),
                    "non-finite float in private audio segment");
        }
        offset += count;
    }
}

std::string hex_digest(std::span<const unsigned char> bytes) {
    constexpr char digits[] = "0123456789abcdef";
    std::string result(bytes.size() * 2, '0');
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        result[i * 2] = digits[bytes[i] >> 4];
        result[i * 2 + 1] = digits[bytes[i] & 0x0f];
    }
    return result;
}

std::string sha256_file(int fd, std::uint64_t size) {
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    require(context != nullptr && EVP_DigestInit_ex(context.get(), EVP_sha256(), nullptr) == 1,
            "cannot initialize take SHA-256");
    std::array<unsigned char, 64 * 1024> buffer{};
    std::uint64_t offset = 0;
    while (offset < size) {
        const std::size_t wanted = static_cast<std::size_t>(
            std::min<std::uint64_t>(buffer.size(), size - offset));
        ssize_t count;
        do { count = ::pread(fd, buffer.data(), wanted, static_cast<off_t>(offset)); }
        while (count < 0 && errno == EINTR);
        require(count > 0, "cannot read take file for hash verification");
        require(EVP_DigestUpdate(context.get(), buffer.data(), static_cast<std::size_t>(count)) == 1,
                "cannot update take SHA-256");
        offset += static_cast<std::uint64_t>(count);
    }
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned int length = 0;
    require(EVP_DigestFinal_ex(context.get(), digest.data(), &length) == 1 && length == 32,
            "cannot finish take SHA-256");
    return hex_digest(std::span<const unsigned char>(digest.data(), length));
}

std::string segment_directory_name(std::uint32_t index, bool pending) {
    std::array<char, 32> buffer{};
    const auto result = std::to_chars(buffer.data(), buffer.data() + buffer.size(), index);
    require(result.ec == std::errc{}, "cannot format segment identifier");
    const std::string digits(buffer.data(), result.ptr);
    const std::string padded = std::string(8 - std::min<std::size_t>(digits.size(), 8), '0') + digits;
    return (pending ? ".pending-" : "segment-") + padded;
}

std::string run_file_name(std::uint32_t trackIndex, std::uint32_t runIndex, bool part) {
    std::array<char, 64> buffer{};
    const int length = std::snprintf(buffer.data(), buffer.size(), "track-%04u-run-%04u.wav%s",
                                      trackIndex, runIndex, part ? ".part" : "");
    require(length > 0 && static_cast<std::size_t>(length) < buffer.size(),
            "cannot format audio segment filename");
    return std::string(buffer.data(), static_cast<std::size_t>(length));
}

std::string state_to_string(AudioTakeState state) {
    switch (state) {
    case AudioTakeState::idle: return "idle";
    case AudioTakeState::recording: return "recording";
    case AudioTakeState::stopping: return "stopping";
    case AudioTakeState::interrupted: return "interrupted";
    case AudioTakeState::finalized: return "finalized";
    case AudioTakeState::failed: return "failed";
    }
    fail("invalid audio take state");
}

AudioTakeState state_from_string(const Json& value) {
    require(value.is_string(), "invalid audio take state");
    const auto state = value.get<std::string>();
    if (state == "idle") return AudioTakeState::idle;
    if (state == "recording") return AudioTakeState::recording;
    if (state == "stopping") return AudioTakeState::stopping;
    if (state == "interrupted") return AudioTakeState::interrupted;
    if (state == "finalized") return AudioTakeState::finalized;
    if (state == "failed") return AudioTakeState::failed;
    fail("unknown audio take state");
}

Json route_to_json(const AudioTakeRoute& route) {
    return Json{{"trackId", route.trackId}, {"left", route.inputLeftChannel},
                {"right", route.inputRightChannel ? Json(*route.inputRightChannel) : Json(nullptr)}};
}

AudioTakeRoute route_from_json(const Json& value) {
    require(value.is_object() && value.contains("trackId") && value["trackId"].is_string() &&
                value.contains("left") && is_nonnegative_integer(value["left"]) &&
                value.contains("right"), "invalid route metadata in take manifest");
    AudioTakeRoute route;
    route.trackId = value["trackId"].get<std::string>();
    const auto left = value["left"].get<std::uint64_t>();
    require(left <= std::numeric_limits<std::uint8_t>::max(), "invalid route channel index");
    route.inputLeftChannel = static_cast<std::uint8_t>(left);
    if (!value["right"].is_null()) {
        require(is_nonnegative_integer(value["right"]), "invalid right route channel");
        const auto right = value["right"].get<std::uint64_t>();
        require(right <= std::numeric_limits<std::uint8_t>::max(), "invalid route channel index");
        route.inputRightChannel = static_cast<std::uint8_t>(right);
    }
    require(valid_route(route), "invalid route identity in take manifest");
    return route;
}

Json gap_to_json(const AudioTakeGap& gap) {
    return Json{{"start", gap.startFrame}, {"end", gap.endFrame},
                {"routeMask", gap.routeMask}, {"reason", static_cast<std::uint32_t>(gap.reason)},
                {"exact", gap.exact}};
}

AudioTakeGap gap_from_json(const Json& value, std::size_t routeCount,
                           std::uint64_t rangeStart, std::uint64_t rangeEnd) {
    require(value.is_object() && value.contains("start") && is_nonnegative_integer(value["start"]) &&
                value.contains("end") && is_nonnegative_integer(value["end"]) &&
                value.contains("routeMask") && is_nonnegative_integer(value["routeMask"]) &&
                value.contains("reason") && is_nonnegative_integer(value["reason"]) &&
                value.contains("exact") && value["exact"].is_boolean(), "invalid gap metadata");
    AudioTakeGap gap;
    gap.startFrame = value["start"].get<std::uint64_t>();
    gap.endFrame = value["end"].get<std::uint64_t>();
    gap.routeMask = value["routeMask"].get<std::uint64_t>();
    const auto reason = value["reason"].get<std::uint64_t>();
    require(reason <= static_cast<std::uint64_t>(AudioTakeGapReason::interrupted),
            "unknown gap reason");
    gap.reason = static_cast<AudioTakeGapReason>(reason);
    gap.exact = value["exact"].get<bool>();
    const std::uint64_t validMask = routeCount == 64 ? std::numeric_limits<std::uint64_t>::max()
                                                       : ((std::uint64_t{1} << routeCount) - 1);
    require(gap.startFrame < gap.endFrame && gap.startFrame >= rangeStart && gap.endFrame <= rangeEnd &&
                gap.routeMask != 0 && (gap.routeMask & ~validMask) == 0,
            "gap metadata is outside its request");
    return gap;
}

struct RunInfo final {
    std::uint32_t trackIndex{};
    std::uint32_t runIndex{};
    std::uint64_t startFrame{};
    std::uint64_t frames{};
    std::uint32_t sourceClockId{};
    std::uint64_t sourceStartFrame{};
    std::uint64_t sizeBytes{};
    std::string sha256;
    bool complete{};
    bool pending{};
};

struct SegmentInfo final {
    std::uint32_t index{};
    std::uint64_t startFrame{};
    std::uint64_t endFrame{};
    std::vector<RunInfo> runs;
};

struct Manifest final {
    AudioTakeRequest request;
    std::uint64_t rootDevice{};
    std::uint64_t rootInode{};
    AudioTakeState state{AudioTakeState::recording};
    AudioTakeReason reason{AudioTakeReason::none};
    std::uint32_t clockId{};
    bool hasClockId{};
    std::uint64_t capturedFrames{};
    std::uint64_t droppedFrames{};
    std::uint64_t lastTimelineEnd{};
    std::uint32_t nextSegment{1};
    std::vector<AudioTakeGap> gaps;
    std::vector<SegmentInfo> segments;
    std::optional<std::uint32_t> pendingSegment;
    AudioTakeRange actualRange{};
    bool unknownResidual{};
    std::optional<std::uint64_t> residualFromFrame;
    std::string message;
};

Json run_to_json(const RunInfo& run) {
    return Json{{"trackIndex", run.trackIndex}, {"runIndex", run.runIndex},
                {"startFrame", run.startFrame}, {"frames", run.frames},
                {"sourceClockId", run.sourceClockId}, {"sourceStartFrame", run.sourceStartFrame},
                {"sizeBytes", run.sizeBytes}, {"sha256", run.sha256},
                {"complete", run.complete}, {"pending", run.pending}};
}

RunInfo run_from_json(const Json& value, const Manifest& manifest, bool allowPending) {
    require(value.is_object() && value.size() == 10, "invalid run metadata");
    auto unsigned_field = [&value](std::string_view name) {
        const std::string key(name);
        require(value.contains(key) && is_nonnegative_integer(value[key]),
                "invalid run metadata field");
        return value[key].get<std::uint64_t>();
    };
    RunInfo run;
    const auto trackIndex = unsigned_field("trackIndex");
    const auto runIndex = unsigned_field("runIndex");
    const auto clockId = unsigned_field("sourceClockId");
    require(trackIndex < manifest.request.routes.size() && runIndex < kMaximumRunsPerSegment &&
                clockId <= std::numeric_limits<std::uint32_t>::max(), "run identifier outside bounds");
    run.trackIndex = static_cast<std::uint32_t>(trackIndex);
    run.runIndex = static_cast<std::uint32_t>(runIndex);
    run.startFrame = unsigned_field("startFrame");
    run.frames = unsigned_field("frames");
    run.sourceClockId = static_cast<std::uint32_t>(clockId);
    run.sourceStartFrame = unsigned_field("sourceStartFrame");
    run.sizeBytes = unsigned_field("sizeBytes");
    require(value.contains("sha256") && value["sha256"].is_string(), "invalid run hash");
    run.sha256 = value["sha256"].get<std::string>();
    require(value.contains("complete") && value["complete"].is_boolean() &&
                value.contains("pending") && value["pending"].is_boolean(), "invalid run status");
    run.complete = value["complete"].get<bool>();
    run.pending = value["pending"].get<bool>();
    require(run.startFrame >= manifest.request.startFrame &&
                run.startFrame <= manifest.request.endFrame &&
                run.frames <= manifest.request.endFrame - run.startFrame,
            "run range is outside take bounds");
    if (run.complete) {
        require(run.frames > 0 && run.sizeBytes == kWavHeaderBytes + run.frames * kStereoFloatFrameBytes &&
                    run.sha256.size() == 64, "invalid completed run sizes");
        for (char c : run.sha256) {
            require((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'), "invalid SHA-256 text");
        }
    } else {
        require(allowPending && run.pending && run.sha256.empty(), "incomplete run outside pending group");
    }
    return run;
}

Json segment_to_json(const SegmentInfo& segment) {
    Json runs = Json::array();
    for (const auto& run : segment.runs) runs.push_back(run_to_json(run));
    return Json{{"index", segment.index}, {"startFrame", segment.startFrame},
                {"endFrame", segment.endFrame}, {"runs", std::move(runs)}};
}

SegmentInfo segment_from_json(const Json& value, const Manifest& manifest, bool allowPending) {
    require(value.is_object() && value.size() == 4 &&
                value.contains("index") && is_nonnegative_integer(value["index"]) &&
                value.contains("startFrame") && is_nonnegative_integer(value["startFrame"]) &&
                value.contains("endFrame") && is_nonnegative_integer(value["endFrame"]) &&
                value.contains("runs") && value["runs"].is_array(), "invalid segment metadata");
    SegmentInfo segment;
    const auto index = value["index"].get<std::uint64_t>();
    require(index > 0 && index <= kMaximumSegments, "segment index outside bounds");
    segment.index = static_cast<std::uint32_t>(index);
    segment.startFrame = value["startFrame"].get<std::uint64_t>();
    segment.endFrame = value["endFrame"].get<std::uint64_t>();
    require(segment.startFrame >= manifest.request.startFrame &&
                segment.startFrame <= segment.endFrame && segment.endFrame <= manifest.request.endFrame,
            "segment range is outside take bounds");
    require(value["runs"].size() <= kMaximumRunsPerSegment,
            "segment has too many route runs");
    for (const auto& runValue : value["runs"]) {
        auto run = run_from_json(runValue, manifest, allowPending);
        require(run.startFrame + run.frames <= manifest.request.endFrame,
                "run exceeds take range");
        require(run.startFrame >= segment.startFrame,
                "route run begins before its segment");
        segment.runs.push_back(std::move(run));
    }
    return segment;
}

Json manifest_to_json(const Manifest& manifest) {
    Json routes = Json::array();
    for (const auto& route : manifest.request.routes) routes.push_back(route_to_json(route));
    Json gaps = Json::array();
    for (const auto& gap : manifest.gaps) gaps.push_back(gap_to_json(gap));
    Json segments = Json::array();
    for (const auto& segment : manifest.segments) segments.push_back(segment_to_json(segment));
    return Json{
        {"format", std::string(kFormat)}, {"version", kFormatVersion},
        {"takeId", manifest.request.takeId}, {"projectId", manifest.request.projectId},
        {"sessionIdentity", manifest.request.sessionIdentity}, {"sessionEpoch", manifest.request.sessionEpoch},
        {"branch", manifest.request.branch}, {"expectedHead", manifest.request.expectedHead},
        {"mode", static_cast<std::uint32_t>(manifest.request.mode)},
        {"routes", std::move(routes)},
        {"startFrame", manifest.request.startFrame}, {"endFrame", manifest.request.endFrame},
        {"sampleRate", manifest.request.sampleRate}, {"sourceChannels", manifest.request.sourceChannels},
        {"expectedClockId", manifest.request.expectedClockId ? Json(*manifest.request.expectedClockId) : Json(nullptr)},
        {"placementDelayFrames", manifest.request.placementDelayFrames},
        {"maximumFramesPerBlock", manifest.request.maximumFramesPerBlock},
        {"ringSlots", manifest.request.ringSlots}, {"maximumGapRecords", manifest.request.maximumGapRecords},
        {"segmentFrames", std::min<std::uint64_t>(kMaximumSegmentFrames,
                static_cast<std::uint64_t>(manifest.request.sampleRate) * 10)},
        {"rootDevice", manifest.rootDevice}, {"rootInode", manifest.rootInode},
        {"state", state_to_string(manifest.state)},
        {"reason", static_cast<std::uint32_t>(manifest.reason)},
        {"clockId", manifest.clockId}, {"hasClockId", manifest.hasClockId},
        {"capturedFrames", manifest.capturedFrames}, {"droppedFrames", manifest.droppedFrames},
        {"lastTimelineEnd", manifest.lastTimelineEnd},
        {"nextSegment", manifest.nextSegment}, {"gaps", std::move(gaps)},
        {"segments", std::move(segments)},
        {"pendingSegment", manifest.pendingSegment ? Json(*manifest.pendingSegment) : Json(nullptr)},
        {"actualStartFrame", manifest.actualRange.startFrame},
        {"actualEndFrame", manifest.actualRange.endFrame},
        {"unknownResidual", manifest.unknownResidual},
        {"residualFromFrame", manifest.residualFromFrame ? Json(*manifest.residualFromFrame) : Json(nullptr)},
        {"message", manifest.message}
    };
}

Manifest manifest_from_json(const Json& value, std::string_view expectedProjectId,
                            std::string_view expectedTakeId,
                            std::uint64_t rootDevice, std::uint64_t rootInode) {
    static const std::set<std::string, std::less<>> manifestFields{
        "format", "version", "takeId", "projectId", "sessionIdentity", "sessionEpoch",
        "branch", "expectedHead", "mode", "routes", "startFrame", "endFrame", "sampleRate",
        "sourceChannels", "expectedClockId", "placementDelayFrames", "maximumFramesPerBlock",
        "ringSlots", "maximumGapRecords", "segmentFrames", "rootDevice", "rootInode", "state",
        "reason", "clockId", "hasClockId", "capturedFrames", "droppedFrames", "lastTimelineEnd",
        "nextSegment", "gaps", "segments", "pendingSegment", "actualStartFrame", "actualEndFrame",
        "unknownResidual", "residualFromFrame", "message"};
    require(value.is_object() && value.size() == manifestFields.size(),
            "take manifest contains missing or unknown fields");
    for (const auto& [key, item] : value.items()) {
        (void)item;
        require(manifestFields.contains(key), "take manifest contains an unknown field");
    }
    require(value.contains("format") && value["format"].is_string() &&
                value["format"].get<std::string>() == kFormat && value.contains("version") &&
                is_nonnegative_integer(value["version"]) &&
                value["version"].get<std::uint64_t>() == kFormatVersion,
            "unsupported take manifest format");
    auto string_field = [&value](std::string_view name, std::size_t maxLength, bool allowEmpty = true) {
        const std::string key(name);
        require(value.contains(key) && value[key].is_string(), "invalid take manifest string field");
        auto result = value[key].get<std::string>();
        require(safe_text(result, maxLength, allowEmpty), "invalid take manifest string value");
        return result;
    };
    auto uint_field = [&value](std::string_view name) {
        const std::string key(name);
        require(value.contains(key) && is_nonnegative_integer(value[key]),
                "invalid take manifest integer field");
        return value[key].get<std::uint64_t>();
    };
    auto uint32_field = [&uint_field](std::string_view name) {
        const auto number = uint_field(name);
        require(number <= std::numeric_limits<std::uint32_t>::max(),
                "take manifest integer exceeds its field bound");
        return static_cast<std::uint32_t>(number);
    };
    Manifest manifest;
    manifest.request.takeId = string_field("takeId", 36, false);
    manifest.request.projectId = string_field("projectId", 256, false);
    manifest.request.sessionIdentity = string_field("sessionIdentity", 512);
    manifest.request.branch = string_field("branch", 256, false);
    manifest.request.expectedHead = string_field("expectedHead", 256, false);
    require(valid_take_id(manifest.request.takeId) && manifest.request.takeId == expectedTakeId,
            "take directory and manifest identity differ");
    require(manifest.request.projectId == expectedProjectId, "take belongs to a different project");
    manifest.request.sessionEpoch = uint_field("sessionEpoch");
    const auto mode = uint_field("mode");
    require(mode <= static_cast<std::uint32_t>(AudioTakeMode::punch), "invalid take mode");
    manifest.request.mode = static_cast<AudioTakeMode>(mode);
    require(value.contains("routes") && value["routes"].is_array() &&
                !value["routes"].empty() && value["routes"].size() <= kMaximumTracks,
            "invalid take route list");
    for (const auto& route : value["routes"]) manifest.request.routes.push_back(route_from_json(route));
    manifest.request.startFrame = uint_field("startFrame");
    manifest.request.endFrame = uint_field("endFrame");
    manifest.request.sampleRate = uint32_field("sampleRate");
    manifest.request.sourceChannels = uint32_field("sourceChannels");
    require(value.contains("expectedClockId"), "missing expected clock metadata");
    if (!value["expectedClockId"].is_null()) {
        require(is_nonnegative_integer(value["expectedClockId"]), "invalid expected clock metadata");
        const auto id = value["expectedClockId"].get<std::uint64_t>();
        require(id <= std::numeric_limits<std::uint32_t>::max(), "invalid expected clock ID");
        manifest.request.expectedClockId = static_cast<std::uint32_t>(id);
    }
    manifest.request.placementDelayFrames = uint_field("placementDelayFrames");
    manifest.request.maximumFramesPerBlock = uint32_field("maximumFramesPerBlock");
    manifest.request.ringSlots = uint32_field("ringSlots");
    manifest.request.maximumGapRecords = uint32_field("maximumGapRecords");
    validate_request(manifest.request);
    require(uint_field("segmentFrames") == std::min<std::uint64_t>(kMaximumSegmentFrames,
                static_cast<std::uint64_t>(manifest.request.sampleRate) * 10),
            "invalid take segment size");
    manifest.rootDevice = uint_field("rootDevice");
    manifest.rootInode = uint_field("rootInode");
    require(manifest.rootDevice == rootDevice && manifest.rootInode == rootInode,
            "take belongs to a different project directory instance");
    require(value.contains("state"), "missing take state");
    manifest.state = state_from_string(value["state"]);
    const auto reason = uint_field("reason");
    require(reason <= static_cast<std::uint32_t>(AudioTakeReason::invalidInput), "invalid take reason");
    manifest.reason = static_cast<AudioTakeReason>(reason);
    const auto clockId = uint_field("clockId");
    require(clockId <= std::numeric_limits<std::uint32_t>::max() &&
                value.contains("hasClockId") && value["hasClockId"].is_boolean(),
            "invalid take clock metadata");
    manifest.clockId = static_cast<std::uint32_t>(clockId);
    manifest.hasClockId = value["hasClockId"].get<bool>();
    manifest.capturedFrames = uint_field("capturedFrames");
    manifest.droppedFrames = uint_field("droppedFrames");
    manifest.lastTimelineEnd = uint_field("lastTimelineEnd");
    require(manifest.lastTimelineEnd >= manifest.request.startFrame &&
                manifest.lastTimelineEnd <= manifest.request.endFrame,
            "take timeline checkpoint is outside the request");
    require(manifest.capturedFrames <= manifest.request.endFrame - manifest.request.startFrame &&
                manifest.droppedFrames <= manifest.request.endFrame - manifest.request.startFrame,
            "take frame counters exceed the armed range");
    const auto nextSegment = uint_field("nextSegment");
    require(nextSegment > 0 && nextSegment <= kMaximumSegments + 1, "invalid next segment index");
    manifest.nextSegment = static_cast<std::uint32_t>(nextSegment);
    require(value.contains("gaps") && value["gaps"].is_array() &&
                value["gaps"].size() <= manifest.request.maximumGapRecords + 1,
            "invalid take gap list");
    for (const auto& gap : value["gaps"]) {
        manifest.gaps.push_back(gap_from_json(gap, manifest.request.routes.size(),
                                              manifest.request.startFrame, manifest.request.endFrame));
    }
    const auto residualSummaryCount = static_cast<std::size_t>(std::count_if(
        manifest.gaps.begin(), manifest.gaps.end(), [](const AudioTakeGap& gap) {
            return gap.reason == AudioTakeGapReason::interrupted && !gap.exact;
        }));
    require(residualSummaryCount <= 1 &&
                manifest.gaps.size() <= static_cast<std::size_t>(manifest.request.maximumGapRecords) +
                                        residualSummaryCount,
            "take gap summary exceeds its bounded allowance");
    require(value.contains("segments") && value["segments"].is_array() &&
                value["segments"].size() <= kMaximumSegments, "invalid take segment list");
    std::set<std::uint32_t> segmentIds;
    for (const auto& segment : value["segments"]) {
        auto parsed = segment_from_json(segment, manifest, false);
        require(segmentIds.insert(parsed.index).second, "duplicate segment index");
        manifest.segments.push_back(std::move(parsed));
    }
    for (const auto segmentId : segmentIds) {
        require(segmentId < nextSegment, "committed segment index exceeds the next checkpoint");
    }
    std::size_t materialFileCount = 0;
    for (const auto& segment : manifest.segments) {
        materialFileCount += segment.runs.size();
        require(materialFileCount <= kMaximumMaterialFiles,
                "take contains too many route assets");
    }
    require(value.contains("pendingSegment"), "missing pending segment metadata");
    if (!value["pendingSegment"].is_null()) {
        require(is_nonnegative_integer(value["pendingSegment"]), "invalid pending segment index");
        const auto pending = value["pendingSegment"].get<std::uint64_t>();
        require(pending > 0 && pending <= kMaximumSegments &&
                    !segmentIds.contains(static_cast<std::uint32_t>(pending)),
                "invalid pending segment index");
        require(pending + 1 == nextSegment,
                "pending segment index does not match its manifest sequence");
        manifest.pendingSegment = static_cast<std::uint32_t>(pending);
    }
    manifest.actualRange.startFrame = uint_field("actualStartFrame");
    manifest.actualRange.endFrame = uint_field("actualEndFrame");
    require(manifest.actualRange.startFrame >= manifest.request.startFrame &&
                manifest.actualRange.startFrame <= manifest.actualRange.endFrame &&
                manifest.actualRange.endFrame <= manifest.request.endFrame,
            "invalid actual take range");
    require(value.contains("unknownResidual") && value["unknownResidual"].is_boolean(),
            "invalid residual marker");
    manifest.unknownResidual = value["unknownResidual"].get<bool>();
    require(value.contains("residualFromFrame"), "missing residual boundary");
    if (!value["residualFromFrame"].is_null()) {
        require(is_nonnegative_integer(value["residualFromFrame"]), "invalid residual boundary");
        manifest.residualFromFrame = value["residualFromFrame"].get<std::uint64_t>();
        require(*manifest.residualFromFrame >= manifest.request.startFrame &&
                    *manifest.residualFromFrame <= manifest.request.endFrame,
                "residual boundary outside take range");
    }
    manifest.message = string_field("message", 1024);
    return manifest;
}

Manifest read_manifest(int takeFd, std::string_view expectedProjectId,
                       std::string_view expectedTakeId, std::uint64_t device,
                       std::uint64_t inode) {
    const auto text = read_text_file(takeFd, kManifestName, kMaximumManifestBytes);
    Json parsed = Json::parse(text);
    return manifest_from_json(parsed, expectedProjectId, expectedTakeId, device, inode);
}

void persist_manifest(int takeFd, const Manifest& manifest) {
    const std::string text = manifest_to_json(manifest).dump();
    require(text.size() <= kMaximumManifestBytes, "take manifest exceeds the size limit");
    replace_file_atomically(takeFd, kManifestName, text);
}

Json segment_descriptor_json(const Manifest& manifest, const SegmentInfo& segment,
                             bool complete) {
    Json runs = Json::array();
    Json routes = Json::array();
    for (const auto& run : segment.runs) runs.push_back(run_to_json(run));
    for (const auto& route : manifest.request.routes) routes.push_back(route.trackId);
    return Json{{"format", "divisi.audio-take-segment"}, {"version", kFormatVersion},
                {"takeId", manifest.request.takeId}, {"sampleRate", manifest.request.sampleRate},
                {"routes", std::move(routes)}, {"index", segment.index},
                {"startFrame", segment.startFrame}, {"endFrame", segment.endFrame},
                {"complete", complete}, {"runs", std::move(runs)}};
}

SegmentInfo read_segment_descriptor(int segmentFd, const Manifest& manifest,
                                    std::uint32_t expectedIndex, bool allowPending) {
    const std::string text = read_text_file(segmentFd, kSegmentDescriptorName,
                                            kMaximumSegmentDescriptorBytes);
    const Json value = Json::parse(text);
    require(value.is_object() && value.size() == 10 &&
                value.contains("format") && value["format"].is_string() &&
                value["format"].get<std::string>() == "divisi.audio-take-segment" &&
                value.contains("version") && is_nonnegative_integer(value["version"]) &&
                value["version"].get<std::uint64_t>() == kFormatVersion &&
                value.contains("takeId") && value["takeId"].is_string() &&
                value["takeId"].get<std::string>() == manifest.request.takeId &&
                value.contains("sampleRate") && is_nonnegative_integer(value["sampleRate"]) &&
                value["sampleRate"].get<std::uint64_t>() == manifest.request.sampleRate &&
                value.contains("routes") && value["routes"].is_array() &&
                value["routes"].size() == manifest.request.routes.size() &&
                value.contains("index") && is_nonnegative_integer(value["index"]) &&
                value["index"].get<std::uint64_t>() == expectedIndex && value.contains("complete") &&
                value["complete"].is_boolean(), "segment descriptor identity mismatch");
    for (std::size_t i = 0; i < manifest.request.routes.size(); ++i) {
        require(value["routes"][i].is_string() &&
                    value["routes"][i].get<std::string>() == manifest.request.routes[i].trackId,
                "segment route order does not match the take manifest");
    }
    const Json segmentEntry{{"index", value["index"]},
                            {"startFrame", value["startFrame"]},
                            {"endFrame", value["endFrame"]},
                            {"runs", value["runs"]}};
    auto group = segment_from_json(segmentEntry, manifest, allowPending);
    if (!allowPending) {
        require(value["complete"].get<bool>() && !group.runs.empty() &&
                    group.endFrame > group.startFrame,
                "completed segment has no audio runs");
    }
    return group;
}

std::string relative_file_path(std::string_view takeId, std::uint32_t segmentIndex,
                               const RunInfo& run) {
    return "recordings/" + std::string(takeId) + "/" +
           segment_directory_name(segmentIndex, false) + "/" +
           run_file_name(run.trackIndex, run.runIndex, false);
}


void verify_completed_run(int segmentFd, const Manifest& manifest, const RunInfo& run) {
    require(run.complete && !run.pending, "manifest references an unfinished audio run");
    const auto filename = run_file_name(run.trackIndex, run.runIndex, false);
    Fd file = open_file_at(segmentFd, filename, O_RDONLY);
    const auto size = file_size(file.get(), kWavHeaderBytes + kMaximumWavDataBytes);
    require(size == run.sizeBytes, "audio run size does not match its checkpoint");
    const auto info = inspect_wav(file.get(), manifest.request.sampleRate, false);
    require(info.frames == run.frames && info.trailingBytes == 0, "audio run frame count mismatch");
    validate_wav_samples(file.get(), info.frames);
    require(sha256_file(file.get(), size) == run.sha256, "audio run hash mismatch");
}

void validate_segment_contents(int takeFd, const Manifest& manifest, const SegmentInfo& listed) {
    const auto dirName = segment_directory_name(listed.index, false);
    Fd segmentFd = open_directory_at(takeFd, dirName);
    const auto descriptor = read_segment_descriptor(segmentFd.get(), manifest, listed.index, false);
    require(segment_to_json(descriptor) == segment_to_json(listed),
            "segment descriptor does not match manifest checkpoint");
    std::set<std::string, std::less<>> allowed{std::string(kSegmentDescriptorName),
                                               std::string(kSegmentDescriptorName) + ".tmp"};
    for (const auto& run : listed.runs) {
        verify_completed_run(segmentFd.get(), manifest, run);
        allowed.insert(run_file_name(run.trackIndex, run.runIndex, false));
    }
    for (const auto& name : list_names(segmentFd.get())) {
        require(allowed.contains(name), "unexpected file in completed segment");
        if (name == std::string(kSegmentDescriptorName) + ".tmp") {
            require_private_regular_at(segmentFd.get(), name);
        }
    }
}

std::uint64_t route_mask(std::size_t routeCount) {
    return routeCount == 64 ? std::numeric_limits<std::uint64_t>::max()
                            : ((std::uint64_t{1} << routeCount) - 1);
}

bool gap_same(const AudioTakeGap& left, const AudioTakeGap& right) {
    return left.routeMask == right.routeMask && left.reason == right.reason && left.exact == right.exact;
}

void merge_gap(Manifest& manifest, AudioTakeGap gap) {
    for (const auto& segment : manifest.segments) {
        for (const auto& run : segment.runs) {
            const auto bit = std::uint64_t{1} << run.trackIndex;
            const auto runEnd = run.startFrame + run.frames;
            require((gap.routeMask & bit) == 0 ||
                        gap.startFrame >= runEnd || run.startFrame >= gap.endFrame,
                    "gap overlaps committed audio samples");
        }
    }
    for (auto& existing : manifest.gaps) {
        if (!gap_same(existing, gap)) continue;
        if (gap.startFrame <= existing.endFrame && existing.startFrame <= gap.endFrame) {
            existing.startFrame = std::min(existing.startFrame, gap.startFrame);
            existing.endFrame = std::max(existing.endFrame, gap.endFrame);
            return;
        }
    }
    const bool residualSummary = gap.reason == AudioTakeGapReason::interrupted && !gap.exact;
    const auto existingSummaries = std::count_if(manifest.gaps.begin(), manifest.gaps.end(),
        [](const AudioTakeGap& item) {
            return item.reason == AudioTakeGapReason::interrupted && !item.exact;
        });
    require(!residualSummary || existingSummaries == 0,
            "multiple residual summaries exceed the bounded allowance");
    const auto limit = manifest.request.maximumGapRecords + (residualSummary ? 1U : 0U);
    require(manifest.gaps.size() < limit, "take gap record limit exceeded");
    manifest.gaps.push_back(std::move(gap));
    std::sort(manifest.gaps.begin(), manifest.gaps.end(), [](const auto& left, const auto& right) {
        if (left.startFrame != right.startFrame) return left.startFrame < right.startFrame;
        if (left.endFrame != right.endFrame) return left.endFrame < right.endFrame;
        return left.routeMask < right.routeMask;
    });
}

bool report_matches_request(const AudioTakeReport& report, const AudioTakeRequest& request) {
    if (report.takeId != request.takeId || report.projectId != request.projectId ||
        report.sessionIdentity != request.sessionIdentity || report.branch != request.branch ||
        report.expectedHead != request.expectedHead || report.sessionEpoch != request.sessionEpoch ||
        report.mode != request.mode || report.requestedRange.startFrame != request.startFrame ||
        report.requestedRange.endFrame != request.endFrame || report.sampleRate != request.sampleRate ||
        report.routes.size() != request.routes.size()) return false;
    for (std::size_t i = 0; i < request.routes.size(); ++i) {
        const auto& a = report.routes[i];
        const auto& b = request.routes[i];
        if (a.trackId != b.trackId || a.inputLeftChannel != b.inputLeftChannel ||
            a.inputRightChannel != b.inputRightChannel) return false;
    }
    return true;
}

struct Lock final {
    Fd fd;
    bool locked{};
    Lock() = default;
    Lock(Fd file, int operation, bool maySkip = false) : fd(std::move(file)) {
        if (::flock(fd.get(), operation | LOCK_NB) == 0) locked = true;
        else if (!maySkip || (errno != EWOULDBLOCK && errno != EAGAIN)) {
            fail(errno == EWOULDBLOCK || errno == EAGAIN ? "take is currently being written"
                                                        : "cannot lock private take");
        }
    }
    ~Lock() { if (locked) ::flock(fd.get(), LOCK_UN); }
    Lock(Lock&& other) noexcept : fd(std::move(other.fd)), locked(std::exchange(other.locked, false)) {}
    Lock& operator=(Lock&& other) noexcept {
        if (this != &other) {
            if (locked) ::flock(fd.get(), LOCK_UN);
            fd = std::move(other.fd);
            locked = std::exchange(other.locked, false);
        }
        return *this;
    }
    Lock(const Lock&) = delete;
    Lock& operator=(const Lock&) = delete;
};

Fd open_lock_file(int takeFd) {
    struct stat st {};
    if (::fstatat(takeFd, ".lock", &st, AT_SYMLINK_NOFOLLOW) == 0) {
        require_private_regular_at(takeFd, ".lock");
        return open_file_at(takeFd, ".lock", O_RDWR);
    }
    require(errno == ENOENT, "cannot inspect take lock");
    return open_file_at(takeFd, ".lock", O_RDWR | O_CREAT | O_EXCL, 0600);
}
Fd open_existing_lock_file(int takeFd) {
    require_private_regular_at(takeFd, ".lock");
    return open_file_at(takeFd, ".lock", O_RDWR);
}


struct RunHandle final {
    RunInfo info;
    Fd fd;
    std::string pendingName;
    std::uint64_t writtenFrames{};
};

AudioTakeFileMetadata file_metadata(const Manifest& manifest, const SegmentInfo& segment,
                                    const RunInfo& run, const std::filesystem::path& root) {
    AudioTakeFileMetadata file;
    file.trackId = manifest.request.routes[run.trackIndex].trackId;
    file.relativePath = relative_file_path(manifest.request.takeId, segment.index, run);
    file.sha256 = run.sha256;
    file.sampleRate = manifest.request.sampleRate;
    file.channels = 2;
    file.startFrame = run.startFrame;
    file.endFrame = run.startFrame + run.frames;
    file.frames = run.frames;
    file.complete = run.complete && !run.pending;
    (void)root;
    return file;
}

std::vector<AudioTakeFileMetadata> committed_files(const Manifest& manifest) {
    std::vector<AudioTakeFileMetadata> result;
    for (const auto& segment : manifest.segments) {
        for (const auto& run : segment.runs) {
            if (run.complete && !run.pending && run.frames > 0) {
                result.push_back(file_metadata(manifest, segment, run, {}));
            }
        }
    }
    std::stable_sort(result.begin(), result.end(), [&manifest](const auto& left, const auto& right) {
        const auto leftRoute = std::find_if(manifest.request.routes.begin(), manifest.request.routes.end(),
            [&left](const auto& route) { return route.trackId == left.trackId; });
        const auto rightRoute = std::find_if(manifest.request.routes.begin(), manifest.request.routes.end(),
            [&right](const auto& route) { return route.trackId == right.trackId; });
        const auto li = std::distance(manifest.request.routes.begin(), leftRoute);
        const auto ri = std::distance(manifest.request.routes.begin(), rightRoute);
        if (left.startFrame != right.startFrame) return left.startFrame < right.startFrame;
        if (li != ri) return li < ri;
        return left.relativePath < right.relativePath;
    });
    return result;
}

void refresh_report_from_manifest(AudioTakeReport& report, const Manifest& manifest) {
    report.takeId = manifest.request.takeId;
    report.projectId = manifest.request.projectId;
    report.sessionIdentity = manifest.request.sessionIdentity;
    report.branch = manifest.request.branch;
    report.expectedHead = manifest.request.expectedHead;
    report.sessionEpoch = manifest.request.sessionEpoch;
    report.mode = manifest.request.mode;
    report.routes = manifest.request.routes;
    report.requestedRange = {manifest.request.startFrame, manifest.request.endFrame};
    report.actualRange = manifest.actualRange;
    report.state = manifest.state;
    report.reason = manifest.reason;
    report.sampleRate = manifest.request.sampleRate;
    report.clockId = manifest.clockId;
    report.capturedFrames = manifest.capturedFrames;
    report.droppedFrames = manifest.droppedFrames;
    report.gaps = manifest.gaps;
    report.files = committed_files(manifest);
    report.unknownResidual = manifest.unknownResidual;
    report.residualFromFrame = manifest.residualFromFrame;
    report.message = manifest.message;
}

void recompute_actual_range(Manifest& manifest) {
    bool have = false;
    std::uint64_t start = manifest.request.endFrame;
    std::uint64_t end = manifest.request.startFrame;
    for (const auto& segment : manifest.segments) {
        for (const auto& run : segment.runs) {
            if (!run.complete || run.frames == 0) continue;
            have = true;
            start = std::min(start, run.startFrame);
            end = std::max(end, run.startFrame + run.frames);
        }
    }
    for (const auto& gap : manifest.gaps) {
        if (!gap.exact) continue;
        have = true;
        start = std::min(start, gap.startFrame);
        end = std::max(end, gap.endFrame);
    }
    manifest.actualRange = have
        ? AudioTakeRange{start, end}
        : AudioTakeRange{manifest.request.startFrame, manifest.request.startFrame};
}

std::uint64_t last_valid_data_end(const Manifest& manifest) {
    std::uint64_t end = manifest.request.startFrame;
    for (const auto& segment : manifest.segments) {
        for (const auto& run : segment.runs) {
            if (run.complete && run.frames != 0) end = std::max(end, run.startFrame + run.frames);
        }
    }
    return end;
}

bool exact_full_tail_known(const Manifest& manifest, std::uint64_t fromFrame) {
    if (fromFrame >= manifest.request.endFrame) return true;
    for (std::size_t route = 0; route < manifest.request.routes.size(); ++route) {
        const auto bit = std::uint64_t{1} << route;
        std::uint64_t cursor = fromFrame;
        while (cursor < manifest.request.endFrame) {
            std::uint64_t coveredEnd = cursor;
            for (const auto& gap : manifest.gaps) {
                if (gap.exact && (gap.routeMask & bit) != 0 &&
                    gap.startFrame <= cursor && gap.endFrame > coveredEnd) {
                    coveredEnd = gap.endFrame;
                }
            }
            if (coveredEnd == cursor) return false;
            cursor = coveredEnd;
        }
    }
    return true;
}

bool residual_is_unknown(const Manifest& manifest, std::uint64_t latestKnownFrame) {
    return latestKnownFrame < manifest.request.endFrame &&
           !exact_full_tail_known(manifest, latestKnownFrame);
}
void recompute_manifest_counters(Manifest& manifest) {
    std::vector<std::pair<std::uint64_t, std::uint64_t>> captured;
    for (const auto& segment : manifest.segments) {
        for (const auto& run : segment.runs) {
            if (run.frames != 0) captured.emplace_back(run.startFrame, run.startFrame + run.frames);
        }
    }
    std::sort(captured.begin(), captured.end());
    std::uint64_t total = 0;
    std::uint64_t first = 0;
    std::uint64_t last = 0;
    bool active = false;
    for (const auto& [start, end] : captured) {
        if (!active) {
            first = start;
            last = end;
            active = true;
        } else if (start <= last) {
            last = std::max(last, end);
        } else {
            total += last - first;
            first = start;
            last = end;
        }
    }
    if (active) total += last - first;
    manifest.capturedFrames = total;
}


void write_stereo_frames(int fd, std::span<const float> left, std::span<const float> right,
                         std::uint32_t offset, std::uint32_t frames) {
    constexpr std::size_t maxFramesPerWrite = 1024;
    std::array<std::byte, maxFramesPerWrite * kStereoFloatFrameBytes> bytes{};
    std::uint32_t done = 0;
    while (done < frames) {
        const auto count = std::min<std::uint32_t>(frames - done,
                                                   static_cast<std::uint32_t>(maxFramesPerWrite));
        for (std::uint32_t i = 0; i < count; ++i) {
            const float l = left[offset + done + i];
            const float r = right.empty() ? l : right[offset + done + i];
            const std::uint32_t lBits = std::bit_cast<std::uint32_t>(l);
            const std::uint32_t rBits = std::bit_cast<std::uint32_t>(r);
            const std::size_t at = static_cast<std::size_t>(i) * kStereoFloatFrameBytes;
            for (unsigned byte = 0; byte != 4; ++byte) {
                bytes[at + byte] = std::byte((lBits >> (8U * byte)) & 0xffU);
                bytes[at + 4 + byte] = std::byte((rBits >> (8U * byte)) & 0xffU);
            }
        }
        write_all(fd, bytes.data(), static_cast<std::size_t>(count) * kStereoFloatFrameBytes);
        done += count;
    }
}

void validate_sample_spans(const AudioTakePcmBlock& block, const AudioTakeRequest& request,
                           const std::vector<const AudioTakePcmTrack*>& byRoute) {
    for (std::size_t i = 0; i < byRoute.size(); ++i) {
        const auto* track = byRoute[i];
        if (!track) continue;
        require(track->left.size() >= block.frames, "left input span is shorter than the audio block");
        const bool expectsRight = request.routes[i].inputRightChannel.has_value();
        require(expectsRight ? track->right.size() >= block.frames : track->right.empty(),
                "input channel layout does not match the armed route");
        for (std::uint32_t frame = 0; frame < block.frames; ++frame) {
            require(std::isfinite(track->left[frame]) &&
                        (!expectsRight || std::isfinite(track->right[frame])),
                    "non-finite sample rejected by audio take storage");
        }
    }
}

void validate_segment_root_entries(int takeFd, const Manifest& manifest) {
    std::set<std::string, std::less<>> allowed{
        std::string(kManifestName), std::string(kManifestName) + ".tmp", ".lock"};
    for (const auto& segment : manifest.segments) allowed.insert(segment_directory_name(segment.index, false));
    if (manifest.pendingSegment) {
        allowed.insert(segment_directory_name(*manifest.pendingSegment, true));
        // A crash after directory rename but before manifest publication leaves the
        // manifest pending pointer intact; the final directory is a recoverable candidate.
        allowed.insert(segment_directory_name(*manifest.pendingSegment, false));
    }
    for (const auto& name : list_names(takeFd)) {
        require(allowed.contains(name), "unexpected entry in private take directory");
        if (name == std::string(kManifestName) + ".tmp") require_private_regular_at(takeFd, name);
        if (name == ".lock") require_private_regular_at(takeFd, name);
    }
    require(allowed.contains(std::string(kManifestName)), "missing take manifest");
}

void verify_manifest_segments(int takeFd, const Manifest& manifest) {
    std::vector<SegmentInfo> sorted = manifest.segments;
    std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a.index < b.index; });
    std::uint64_t previousEnd = manifest.request.startFrame;
    std::set<std::uint32_t> indices;
    for (const auto& segment : sorted) {
        require(indices.insert(segment.index).second, "duplicate segment index");
        require(segment.endFrame >= segment.startFrame && segment.endFrame <= manifest.request.endFrame,
                "invalid segment bounds");
        std::map<std::uint32_t, std::vector<std::pair<std::uint64_t, std::uint64_t>>> trackRanges;
        for (const auto& run : segment.runs) {
            require(run.trackIndex < manifest.request.routes.size(), "invalid segment track index");
            const std::uint64_t runEnd = checked_add(run.startFrame, run.frames, "audio run frame overflow");
            require(run.startFrame >= segment.startFrame && runEnd <= manifest.request.endFrame,
                    "audio run is outside its segment");
            require(run.complete && run.frames > 0, "completed segment contains an empty run");
            trackRanges[run.trackIndex].push_back({run.startFrame, runEnd});
        }
        for (auto& [track, ranges] : trackRanges) {
            (void)track;
            std::sort(ranges.begin(), ranges.end());
            for (std::size_t i = 1; i < ranges.size(); ++i) {
                require(ranges[i - 1].second <= ranges[i].first,
                        "overlapping runs for one audio route");
            }
        }
        validate_segment_contents(takeFd, manifest, segment);
        previousEnd = std::max(previousEnd, segment.endFrame);
    }
    for (const auto& gap : manifest.gaps) {
        for (const auto& segment : sorted) {
            for (const auto& run : segment.runs) {
                const auto bit = std::uint64_t{1} << run.trackIndex;
                const auto runEnd = run.startFrame + run.frames;
                require((gap.routeMask & bit) == 0 ||
                            gap.startFrame >= runEnd || run.startFrame >= gap.endFrame,
                        "take gap overlaps verified audio samples");
            }
        }
    }
    if (manifest.pendingSegment) {
        require(!indices.contains(*manifest.pendingSegment), "pending segment duplicates a checkpoint");
    }
    (void)previousEnd;
}

struct PendingInspection final {
    SegmentInfo segment;
    bool exists{};
    bool alreadyRenamed{};
    bool uninitialized{};
    std::uint64_t maxEnd{};
    std::uint64_t minStart{std::numeric_limits<std::uint64_t>::max()};
    std::uint64_t remainderBytes{};
};

PendingInspection inspect_pending(int takeFd, const Manifest& manifest) {
    PendingInspection result;
    require(manifest.pendingSegment.has_value(), "no interrupted segment to inspect");
    const auto index = *manifest.pendingSegment;
    const std::string pendingName = segment_directory_name(index, true);
    const std::string finalName = segment_directory_name(index, false);
    struct stat st {};
    if (::fstatat(takeFd, pendingName.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0) {
        require(S_ISDIR(st.st_mode) && st.st_uid == ::geteuid() && (st.st_mode & 0077) == 0,
                "unsafe pending segment directory");
        struct stat finalEntry {};
        require(::fstatat(takeFd, finalName.c_str(), &finalEntry, AT_SYMLINK_NOFOLLOW) != 0 &&
                    errno == ENOENT,
                "pending and published segment directories conflict");
        result.exists = true;
    } else {
        require(errno == ENOENT, "cannot inspect pending segment directory");
        if (::fstatat(takeFd, finalName.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0) {
            require(S_ISDIR(st.st_mode) && st.st_uid == ::geteuid() && (st.st_mode & 0077) == 0,
                    "unsafe recovered segment directory");
            result.exists = true;
            result.alreadyRenamed = true;
        } else {
            require(errno == ENOENT, "cannot inspect recovered segment directory");
            result.segment.index = index;
            result.segment.startFrame = manifest.lastTimelineEnd;
            result.segment.endFrame = manifest.lastTimelineEnd;
            result.minStart = manifest.lastTimelineEnd;
            return result;
        }
    }
    Fd directory = open_directory_at(takeFd, result.alreadyRenamed ? finalName : pendingName);
    if (!result.alreadyRenamed) {
        struct stat descriptorStat {};
        if (::fstatat(directory.get(), std::string(kSegmentDescriptorName).c_str(),
                      &descriptorStat, AT_SYMLINK_NOFOLLOW) != 0) {
            require(errno == ENOENT, "cannot inspect pending segment descriptor");
            for (const auto& name : list_names(directory.get())) {
                require(name == std::string(kSegmentDescriptorName) + ".tmp",
                        "uninitialized segment contains an unexpected entry");
                require_private_regular_at(directory.get(), name);
            }
            result.uninitialized = true;
            result.segment.index = index;
            result.segment.startFrame = manifest.lastTimelineEnd;
            result.segment.endFrame = manifest.lastTimelineEnd;
            result.minStart = manifest.lastTimelineEnd;
            return result;
        }
        require_private_regular_at(directory.get(), kSegmentDescriptorName);
    }
    result.segment = read_segment_descriptor(directory.get(), manifest, index, !result.alreadyRenamed);
    if (result.alreadyRenamed) {
        require(std::find_if(manifest.segments.begin(), manifest.segments.end(),
                             [index](const auto& segment) { return segment.index == index; }) == manifest.segments.end(),
                "recovered segment already appears in manifest");
        std::set<std::string, std::less<>> allowed{
            std::string(kSegmentDescriptorName), std::string(kSegmentDescriptorName) + ".tmp"};
        for (const auto& run : result.segment.runs) {
            verify_completed_run(directory.get(), manifest, run);
            allowed.insert(run_file_name(run.trackIndex, run.runIndex, false));
            if (run.frames > 0) {
                result.minStart = std::min(result.minStart, run.startFrame);
                result.maxEnd = std::max(result.maxEnd, run.startFrame + run.frames);
            }
        }
        require(!result.segment.runs.empty(), "recovered segment contains no audio files");
        for (const auto& name : list_names(directory.get())) {
            require(allowed.contains(name), "unexpected file in recovered segment");
            if (name == std::string(kSegmentDescriptorName) + ".tmp") {
                require_private_regular_at(directory.get(), name);
            }
        }
        return result;
    }
    std::set<std::string, std::less<>> allowed{std::string(kSegmentDescriptorName),
                                               std::string(kSegmentDescriptorName) + ".tmp"};
    for (auto& run : result.segment.runs) {
        const auto finalFile = run_file_name(run.trackIndex, run.runIndex, false);
        const auto partFile = run_file_name(run.trackIndex, run.runIndex, true);
        struct stat fileStat {};
        std::string fileName;
        if (::fstatat(directory.get(), finalFile.c_str(), &fileStat, AT_SYMLINK_NOFOLLOW) == 0) {
            require(S_ISREG(fileStat.st_mode), "unsafe pending segment run");
            fileName = finalFile;
        } else {
            require(errno == ENOENT, "cannot inspect pending segment run");
            if (::fstatat(directory.get(), partFile.c_str(), &fileStat, AT_SYMLINK_NOFOLLOW) == 0) {
                require(S_ISREG(fileStat.st_mode), "unsafe pending segment run");
                fileName = partFile;
            } else {
                require(errno == ENOENT, "cannot inspect pending segment run");
                // The descriptor is persisted before the run file. A missing file
                // therefore means that zero frames from this run were durable.
                run.frames = 0;
                run.sizeBytes = 0;
                run.complete = false;
                run.pending = true;
                continue;
            }
        }
        allowed.insert(fileName);
        Fd file = open_file_at(directory.get(), fileName, O_RDONLY);
        if (file_size(file.get(), kWavHeaderBytes + kMaximumWavDataBytes) < kWavHeaderBytes) {
            run.frames = 0;
            run.sizeBytes = 0;
            run.complete = false;
            run.pending = true;
            continue;
        }
        const auto info = inspect_wav(file.get(), manifest.request.sampleRate, true);
        require(info.frames <= kMaximumTakeFrames, "pending run exceeds take bound");
        validate_wav_samples(file.get(), info.frames);
        run.frames = info.frames;
        run.sizeBytes = kWavHeaderBytes + info.frames * kStereoFloatFrameBytes;
        run.complete = false;
        run.pending = true;
        result.remainderBytes += info.trailingBytes;
        if (run.frames > 0) {
            const auto end = checked_add(run.startFrame, run.frames, "pending run frame overflow");
            require(end <= manifest.request.endFrame, "pending run exceeds request range");
            result.minStart = std::min(result.minStart, run.startFrame);
            result.maxEnd = std::max(result.maxEnd, end);
        }
    }
    for (const auto& name : list_names(directory.get())) {
        require(allowed.contains(name), "unexpected file in pending segment");
        if (name == std::string(kSegmentDescriptorName) + ".tmp") {
            require_private_regular_at(directory.get(), name);
        }
    }
    result.segment.endFrame = result.maxEnd == 0
        ? result.segment.startFrame : result.maxEnd;
    return result;
}

void update_pending_report(Manifest& manifest, const PendingInspection& pending) {
    // Pending bytes remain diagnostic until explicit settle promotes them.
    recompute_actual_range(manifest);
    const std::uint64_t latestKnown = std::max(last_valid_data_end(manifest), pending.maxEnd);
    manifest.unknownResidual = residual_is_unknown(manifest, latestKnown);
    manifest.residualFromFrame = manifest.unknownResidual
        ? std::optional<std::uint64_t>(latestKnown) : std::nullopt;
    if (manifest.state == AudioTakeState::recording || manifest.state == AudioTakeState::stopping) {
        manifest.state = AudioTakeState::interrupted;
        manifest.reason = AudioTakeReason::writerFailure;
        manifest.message = "Recovered an interrupted audio take; review its residual before accepting.";
    }
}

void write_pending_segment_descriptor(int directoryFd, const Manifest& manifest,
                                      const SegmentInfo& segment, bool complete) {
    const auto descriptor = segment_descriptor_json(manifest, segment, complete).dump();
    require(descriptor.size() <= kMaximumSegmentDescriptorBytes,
            "audio segment descriptor exceeds its bound");
    replace_file_atomically(directoryFd, kSegmentDescriptorName, descriptor);
}

void write_initial_wav_header(int fd, std::uint32_t sampleRate) {
    const auto header = wav_header(sampleRate, 0);
    write_all(fd, header.data(), header.size());
}

void safe_remove_segment_directory(int takeFd, std::string_view dirName,
                                   const Manifest& manifest, const SegmentInfo& segment,
                                   bool pending) {
    Fd directory = open_directory_at(takeFd, dirName);
    std::set<std::string, std::less<>> allowed{std::string(kSegmentDescriptorName),
                                               std::string(kSegmentDescriptorName) + ".tmp"};
    for (const auto& run : segment.runs) {
        allowed.insert(run_file_name(run.trackIndex, run.runIndex, false));
        if (pending) allowed.insert(run_file_name(run.trackIndex, run.runIndex, true));
    }
    for (const auto& name : list_names(directory.get())) {
        require(allowed.contains(name), "cannot discard an unrecognized segment file");
        require_private_regular_at(directory.get(), name);
        require(::unlinkat(directory.get(), name.c_str(), 0) == 0,
                "cannot remove validated take segment file");
    }
    require(::fsync(directory.get()) == 0, "cannot sync removed segment");
    directory.reset();
    const std::string owned(dirName);
    require(::unlinkat(takeFd, owned.c_str(), AT_REMOVEDIR) == 0,
            "cannot remove validated take segment");
    (void)manifest;
}

void safe_discard_take(int takeFd, const Manifest& manifest, bool includePending) {
    validate_segment_root_entries(takeFd, manifest);
    verify_manifest_segments(takeFd, manifest);
    for (const auto& segment : manifest.segments) {
        safe_remove_segment_directory(takeFd, segment_directory_name(segment.index, false),
                                      manifest, segment, false);
    }
    if (includePending && manifest.pendingSegment) {
        const auto pending = inspect_pending(takeFd, manifest);
        if (pending.exists) {
            const auto name = segment_directory_name(*manifest.pendingSegment,
                                                     pending.alreadyRenamed ? false : true);
            safe_remove_segment_directory(takeFd, name, manifest, pending.segment,
                                         !pending.alreadyRenamed);
        }
    }
    for (const auto& name : list_names(takeFd)) {
        if (name == std::string(kManifestName) || name == std::string(kManifestName) + ".tmp" || name == ".lock") {
            require_private_regular_at(takeFd, name);
            require(::unlinkat(takeFd, name.c_str(), 0) == 0, "cannot remove validated take metadata");
        } else {
            fail("cannot discard an unrecognized take entry");
        }
    }
    require(::fsync(takeFd) == 0, "cannot sync discarded take");
}

AudioTakeReport report_from_manifest(const Manifest& manifest) {
    AudioTakeReport report;
    refresh_report_from_manifest(report, manifest);
    return report;
}


} // namespace

struct AudioTakeStorageImpl::Impl final {
    std::filesystem::path projectDirectory;
    explicit Impl(std::filesystem::path root) : projectDirectory(std::move(root)) {
        validate_project_path(projectDirectory);
    }
};

namespace {

class StoreWriter final : public divisi::AudioTakeWriter {
public:
    StoreWriter(std::filesystem::path root, Fd projectFd, Fd recordingsFd, Fd takeFd,
                Lock lock, Manifest manifest)
        : root_(std::move(root)), projectFd_(std::move(projectFd)),
          recordingsFd_(std::move(recordingsFd)), takeFd_(std::move(takeFd)),
          lock_(std::move(lock)), manifest_(std::move(manifest)),
          lastTimelineEnd_(manifest_.request.startFrame) {}

    ~StoreWriter() override = default;

    bool append(const AudioTakePcmBlock& block, std::string& error) override {
        return protect(error, [&] { append_impl(block); });
    }

    bool mark_gap(const AudioTakeGap& gap, std::string& error) override {
        return protect(error, [&] { mark_gap_impl(gap); });
    }

    bool checkpoint(const AudioTakeReport& report, std::string& error) override {
        return protect(error, [&] {
            require(report_matches_request(report, manifest_.request),
                    "take report identity changed during storage");
            require(report.droppedFrames <= manifest_.request.endFrame - manifest_.request.startFrame,
                    "dropped frame counter exceeds the armed range");
            manifest_.droppedFrames = report.droppedFrames;
            merge_report_gaps(report);
            if (report.clockId != 0) {
                if (!manifest_.hasClockId) {
                    manifest_.hasClockId = true;
                    manifest_.clockId = report.clockId;
                }
                require(manifest_.clockId == report.clockId, "audio clock changed during a take");
            }
            manifest_.reason = report.reason;
            if (!report.message.empty()) {
                require(safe_text(report.message, 1024), "invalid audio take message");
                manifest_.message = report.message;
            }
            close_group();
            recompute_counters();
            manifest_.state = AudioTakeState::recording;
            manifest_.unknownResidual = false;
            manifest_.residualFromFrame.reset();
            persist_manifest(takeFd_.get(), manifest_);
        });
    }

    bool finish(AudioTakeReport& report, std::string& error) override {
        return protect(error, [&] {
            require(report_matches_request(report, manifest_.request),
                    "take report identity changed during storage");
            require(report.droppedFrames <= manifest_.request.endFrame - manifest_.request.startFrame,
                    "dropped frame counter exceeds the armed range");
            manifest_.droppedFrames = report.droppedFrames;
            merge_report_gaps(report);
            if (report.clockId != 0) {
                if (!manifest_.hasClockId) {
                    manifest_.hasClockId = true;
                    manifest_.clockId = report.clockId;
                }
                require(manifest_.clockId == report.clockId, "audio clock changed during a take");
            }
            close_group();
            recompute_counters();
            recompute_actual_range(manifest_);
            if (report.actualRange.startFrame < manifest_.request.startFrame ||
                report.actualRange.endFrame > manifest_.request.endFrame ||
                report.actualRange.startFrame > report.actualRange.endFrame) {
                fail("reported audio take range is outside the request");
            }
            // An unexpected, clock-confirmed early completion can be represented
            // as an exact tail gap. A userStop boundary is the end of this take,
            // not a missing suffix of the originally armed range.
            if (report.reason != AudioTakeReason::userStop &&
                !report.unknownResidual &&
                report.actualRange.endFrame < manifest_.request.endFrame &&
                report.actualRange.endFrame >= manifest_.request.startFrame &&
                !exact_full_tail_known(manifest_, report.actualRange.endFrame)) {
                merge_gap(manifest_, AudioTakeGap{report.actualRange.endFrame,
                    manifest_.request.endFrame, route_mask(manifest_.request.routes.size()),
                    AudioTakeGapReason::interrupted, true});
            }
            manifest_.state = report.state;
            if (manifest_.state == AudioTakeState::idle || manifest_.state == AudioTakeState::recording ||
                manifest_.state == AudioTakeState::stopping) {
                manifest_.state = AudioTakeState::interrupted;
            }
            manifest_.reason = report.reason;
            manifest_.unknownResidual = report.unknownResidual;
            manifest_.residualFromFrame = report.residualFromFrame;
            if (manifest_.unknownResidual && !manifest_.residualFromFrame) {
                manifest_.residualFromFrame = manifest_.actualRange.endFrame;
            }
            if (!report.message.empty()) {
                require(safe_text(report.message, 1024), "invalid audio take message");
                manifest_.message = report.message;
            }
            recompute_actual_range(manifest_);
            recompute_counters();
            persist_manifest(takeFd_.get(), manifest_);
            refresh_report_from_manifest(report, manifest_);
            finished_ = true;
        });
    }

private:
    template <typename Function>
    bool protect(std::string& error, Function&& function) {
        try {
            require(!finished_, "audio take writer is already finished");
            std::forward<Function>(function)();
            error.clear();
            return true;
        } catch (const std::exception& exception) {
            error = exception.what();
            return false;
        } catch (...) {
            error = "unexpected audio take storage failure";
            return false;
        }
    }
    void merge_report_gaps(const AudioTakeReport& report) {
        for (const auto& original : report.gaps) {
            auto gap = gap_from_json(gap_to_json(original), manifest_.request.routes.size(),
                                     manifest_.request.startFrame, manifest_.request.endFrame);
            for (const auto& [route, active] : activeRuns_) {
                const auto bit = std::uint64_t{1} << route;
                const auto runEnd = active.info.startFrame + active.writtenFrames;
                require((gap.routeMask & bit) == 0 || gap.startFrame >= runEnd ||
                            active.info.startFrame >= gap.endFrame,
                        "reported gap overlaps active audio samples");
            }
            merge_gap(manifest_, gap);
        }
    }

    void append_impl(const AudioTakePcmBlock& block) {
        require(block.frames > 0 && block.frames <= manifest_.request.maximumFramesPerBlock,
                "audio block exceeds its armed bound");
        require(block.sampleRate == manifest_.request.sampleRate, "audio sample rate changed during take");
        require(!manifest_.request.expectedClockId || block.sourceClockId == *manifest_.request.expectedClockId,
                "audio source clock does not match the armed clock");
        if (!manifest_.hasClockId) {
            manifest_.hasClockId = true;
            manifest_.clockId = block.sourceClockId;
        } else {
            require(manifest_.clockId == block.sourceClockId, "audio source clock changed during take");
        }
        const std::uint64_t blockEnd = checked_add(block.projectFrame, block.frames,
                                                   "audio block frame overflow");
        const std::uint64_t start = std::max(block.projectFrame, manifest_.request.startFrame);
        const std::uint64_t end = std::min(blockEnd, manifest_.request.endFrame);
        if (start >= end) return;
        require(start >= lastTimelineEnd_, "audio blocks overlap or arrive out of order");
        if (start > lastTimelineEnd_) {
            const std::uint64_t all = route_mask(manifest_.request.routes.size());
            merge_gap(manifest_, AudioTakeGap{lastTimelineEnd_, start, all,
                                               AudioTakeGapReason::missingInput, true});
            persist_manifest(takeFd_.get(), manifest_);
            close_all_runs();
            close_group();
        }
        std::vector<const AudioTakePcmTrack*> byRoute(manifest_.request.routes.size(), nullptr);
        for (const auto& track : block.tracks) {
            const auto found = std::find_if(manifest_.request.routes.begin(), manifest_.request.routes.end(),
                [&track](const auto& route) { return route.trackId == track.trackId; });
            require(found != manifest_.request.routes.end(), "audio block contains an unarmed track");
            const auto index = static_cast<std::size_t>(std::distance(manifest_.request.routes.begin(), found));
            require(byRoute[index] == nullptr, "audio block contains a duplicate track");
            byRoute[index] = &track;
        }
        validate_sample_spans(block, manifest_.request, byRoute);
        std::uint64_t validMask = 0;
        for (std::size_t i = 0; i < byRoute.size(); ++i) {
            if (byRoute[i]) validMask |= (std::uint64_t{1} << i);
        }
        const std::uint64_t missingMask = route_mask(byRoute.size()) & ~validMask;
        for (std::size_t i = 0; i < byRoute.size(); ++i) {
            if ((missingMask & (std::uint64_t{1} << i)) != 0) {
                // Recorder publishes the exact invalidChannel reason immediately
                // after this aligned append; do not persist a competing guess here.
                close_run(static_cast<std::uint32_t>(i));
            }
        }
        if (validMask == 0) {
            lastTimelineEnd_ = end;
            manifest_.lastTimelineEnd = end;
            persist_manifest(takeFd_.get(), manifest_);
            return;
        }
        const std::uint64_t sourceOffset = start - block.projectFrame;
        const std::uint64_t sourceAtStart = checked_add(block.sourceFrame, sourceOffset,
                                                         "source frame overflow");
        const std::uint32_t inputOffset = static_cast<std::uint32_t>(sourceOffset);
        std::uint64_t cursor = start;
        while (cursor < end) {
            if (groupOpen_ && cursor >= group_limit_end()) close_group();
            if (!groupOpen_) open_group(cursor);
            const std::uint64_t groupEnd = group_limit_end();
            const auto amount = static_cast<std::uint32_t>(
                std::min<std::uint64_t>(end - cursor, groupEnd - cursor));
            const auto blockOffset = static_cast<std::uint32_t>(cursor - start) + inputOffset;
            const auto sourceFrame = checked_add(sourceAtStart, cursor - start,
                                                  "source frame overflow");
            for (std::size_t i = 0; i < byRoute.size(); ++i) {
                if (!byRoute[i]) continue;
                ensure_run(static_cast<std::uint32_t>(i), cursor, sourceFrame);
                auto& run = activeRuns_.at(static_cast<std::uint32_t>(i));
                write_stereo_frames(run.fd.get(), byRoute[i]->left, byRoute[i]->right,
                                    blockOffset, amount);
                run.writtenFrames += amount;
                require(run.writtenFrames <= manifest_.request.endFrame - run.info.startFrame,
                        "audio run exceeds armed range");
            }
            group_.endFrame = std::max(group_.endFrame, cursor + amount);
            cursor += amount;
            if (cursor == groupEnd) close_group();
        }
        lastTimelineEnd_ = end;
        manifest_.lastTimelineEnd = lastTimelineEnd_;
    }

    void mark_gap_impl(const AudioTakeGap& original) {
        auto gap = gap_from_json(gap_to_json(original), manifest_.request.routes.size(),
                                 manifest_.request.startFrame, manifest_.request.endFrame);
        for (std::size_t route = 0; route < manifest_.request.routes.size(); ++route) {
            if ((gap.routeMask & (std::uint64_t{1} << route)) == 0) continue;
            const auto found = activeRuns_.find(static_cast<std::uint32_t>(route));
            if (found == activeRuns_.end()) continue;
            const auto runEnd = checked_add(found->second.info.startFrame, found->second.writtenFrames,
                                            "audio run frame overflow");
            require(gap.startFrame >= runEnd, "gap overlaps already written samples");
        }
        merge_gap(manifest_, gap);
        persist_manifest(takeFd_.get(), manifest_);
        for (std::size_t route = 0; route < manifest_.request.routes.size(); ++route) {
            if ((gap.routeMask & (std::uint64_t{1} << route)) == 0) continue;
            const auto found = activeRuns_.find(static_cast<std::uint32_t>(route));
            if (found == activeRuns_.end()) continue;
            const auto runEnd = found->second.info.startFrame + found->second.writtenFrames;
            if (gap.startFrame == runEnd) close_run(static_cast<std::uint32_t>(route));
        }
        const auto all = route_mask(manifest_.request.routes.size());
        if (gap.routeMask == all && gap.startFrame <= lastTimelineEnd_ &&
            gap.endFrame > lastTimelineEnd_) {
            close_all_runs();
            close_group();
            lastTimelineEnd_ = gap.endFrame;
            manifest_.lastTimelineEnd = lastTimelineEnd_;
        }
        persist_manifest(takeFd_.get(), manifest_);
    }

    std::uint32_t segment_limit() const noexcept {
        return static_cast<std::uint32_t>(std::min<std::uint64_t>(kMaximumSegmentFrames,
            static_cast<std::uint64_t>(manifest_.request.sampleRate) * 10));
    }
    std::uint64_t group_limit_end() const noexcept {
        const auto remaining = manifest_.request.endFrame - group_.startFrame;
        return group_.startFrame + std::min<std::uint64_t>(segment_limit(), remaining);
    }

    void open_group(std::uint64_t startFrame) {
        require(!groupOpen_ && manifest_.nextSegment <= kMaximumSegments,
                "audio take segment count limit exceeded");
        group_ = SegmentInfo{};
        group_.index = manifest_.nextSegment++;
        group_.startFrame = startFrame;
        group_.endFrame = startFrame;
        manifest_.pendingSegment = group_.index;
        persist_manifest(takeFd_.get(), manifest_);
        const auto name = segment_directory_name(group_.index, true);
        require(::mkdirat(takeFd_.get(), name.c_str(), 0700) == 0,
                "cannot create pending audio segment");
        pendingFd_ = open_directory_at(takeFd_.get(), name);
        require(::fsync(takeFd_.get()) == 0, "cannot persist pending segment directory");
        write_pending_segment_descriptor(pendingFd_.get(), manifest_, group_, false);
        groupOpen_ = true;
    }

    void ensure_run(std::uint32_t routeIndex, std::uint64_t projectFrame,
                    std::uint64_t sourceFrame) {
        auto found = activeRuns_.find(routeIndex);
        if (found != activeRuns_.end()) {
            const auto& active = found->second;
            const auto expectedProject = checked_add(active.info.startFrame, active.writtenFrames,
                                                      "audio run frame overflow");
            const auto expectedSource = checked_add(active.info.sourceStartFrame, active.writtenFrames,
                                                     "source frame overflow");
            require(active.info.sourceClockId == manifest_.clockId,
                    "audio source clock changed during a take");
            require(projectFrame >= expectedProject, "audio route blocks overlap or arrive out of order");
            if (projectFrame == expectedProject) {
                require(sourceFrame == expectedSource,
                        "audio source frame discontinuity; interrupt the take");
                return;
            }
            merge_gap(manifest_, AudioTakeGap{expectedProject, projectFrame,
                std::uint64_t{1} << routeIndex, AudioTakeGapReason::missingInput, true});
            recompute_counters();
            persist_manifest(takeFd_.get(), manifest_);
            close_run(routeIndex);
        }
        require(groupOpen_, "audio segment group was not opened");
        std::uint32_t runIndex = 0;
        for (const auto& run : group_.runs) {
            if (run.trackIndex == routeIndex) runIndex = std::max(runIndex, run.runIndex + 1);
        }
        require(runIndex < kMaximumRunsPerSegment && group_.runs.size() < kMaximumRunsPerSegment,
                "audio segment has too many route runs");
        RunInfo info;
        info.trackIndex = routeIndex;
        info.runIndex = runIndex;
        info.startFrame = projectFrame;
        info.sourceClockId = manifest_.clockId;
        info.sourceStartFrame = sourceFrame;
        info.pending = true;
        const auto pendingName = run_file_name(routeIndex, runIndex, true);
        group_.runs.push_back(info);
        write_pending_segment_descriptor(pendingFd_.get(), manifest_, group_, false);
        Fd file = open_file_at(pendingFd_.get(), pendingName,
                               O_RDWR | O_CREAT | O_EXCL, 0600);
        write_initial_wav_header(file.get(), manifest_.request.sampleRate);
        activeRuns_.emplace(routeIndex, RunHandle{info, std::move(file), pendingName, 0});
    }

    void close_run(std::uint32_t routeIndex) {
        const auto found = activeRuns_.find(routeIndex);
        if (found == activeRuns_.end()) return;
        auto active = std::move(found->second);
        activeRuns_.erase(found);
        if (active.writtenFrames == 0) {
            active.fd.reset();
            const std::string name = active.pendingName;
            require(::unlinkat(pendingFd_.get(), name.c_str(), 0) == 0,
                    "cannot remove empty pending route file");
            auto run = std::find_if(group_.runs.begin(), group_.runs.end(), [&active](const RunInfo& item) {
                return item.trackIndex == active.info.trackIndex && item.runIndex == active.info.runIndex;
            });
            if (run != group_.runs.end()) group_.runs.erase(run);
            write_pending_segment_descriptor(pendingFd_.get(), manifest_, group_, false);
            return;
        }
        patch_wav_header(active.fd.get(), manifest_.request.sampleRate, active.writtenFrames);
        const auto size = file_size(active.fd.get(), kWavHeaderBytes + kMaximumWavDataBytes);
        active.info.frames = active.writtenFrames;
        active.info.sizeBytes = size;
        active.info.sha256 = sha256_file(active.fd.get(), size);
        active.info.complete = true;
        active.info.pending = false;
        active.fd.reset();
        const auto finalName = run_file_name(routeIndex, active.info.runIndex, false);
        require_absent_at(pendingFd_.get(), finalName);
        require(::renameat(pendingFd_.get(), active.pendingName.c_str(),
                           pendingFd_.get(), finalName.c_str()) == 0,
                "cannot publish completed route WAV");
        require(::fsync(pendingFd_.get()) == 0, "cannot sync completed route WAV directory");
        auto run = std::find_if(group_.runs.begin(), group_.runs.end(), [&active](const RunInfo& item) {
            return item.trackIndex == active.info.trackIndex && item.runIndex == active.info.runIndex;
        });
        require(run != group_.runs.end(), "missing active route descriptor");
        *run = active.info;
        write_pending_segment_descriptor(pendingFd_.get(), manifest_, group_, false);
    }

    void close_all_runs() {
        std::vector<std::uint32_t> routes;
        routes.reserve(activeRuns_.size());
        for (const auto& [index, run] : activeRuns_) {
            (void)run;
            routes.push_back(index);
        }
        for (const auto route : routes) close_run(route);
    }

    void close_group() {
        if (!groupOpen_) return;
        close_all_runs();
        if (group_.runs.empty()) {
            pendingFd_.reset();
            const auto name = segment_directory_name(group_.index, true);
            require(::unlinkat(takeFd_.get(), name.c_str(), AT_REMOVEDIR) == 0,
                    "cannot remove empty pending segment");
            manifest_.pendingSegment.reset();
            require(::fsync(takeFd_.get()) == 0, "cannot sync empty segment removal");
            persist_manifest(takeFd_.get(), manifest_);
            groupOpen_ = false;
            return;
        }
        std::size_t materialFileCount = group_.runs.size();
        for (const auto& segment : manifest_.segments) materialFileCount += segment.runs.size();
        require(materialFileCount <= kMaximumMaterialFiles,
                "take route asset limit exceeded");
        std::uint64_t end = group_.startFrame;
        for (const auto& run : group_.runs) {
            if (run.complete && run.frames > 0) end = std::max(end, run.startFrame + run.frames);
        }
        group_.endFrame = end;
        write_pending_segment_descriptor(pendingFd_.get(), manifest_, group_, true);
        require(::fsync(pendingFd_.get()) == 0, "cannot sync all-track segment checkpoint");
        pendingFd_.reset();
        const auto pendingName = segment_directory_name(group_.index, true);
        const auto finalName = segment_directory_name(group_.index, false);
        require_absent_at(takeFd_.get(), finalName);
        require(::renameat(takeFd_.get(), pendingName.c_str(), takeFd_.get(), finalName.c_str()) == 0,
                "cannot atomically publish all-track segment");
        require(::fsync(takeFd_.get()) == 0, "cannot sync all-track segment publication");
        manifest_.segments.push_back(group_);
        validate_segment_contents(takeFd_.get(), manifest_, group_);
        manifest_.pendingSegment.reset();
        manifest_.nextSegment = std::max(manifest_.nextSegment, group_.index + 1);
        manifest_.lastTimelineEnd = std::max(manifest_.lastTimelineEnd, group_.endFrame);
        recompute_counters();
        recompute_actual_range(manifest_);
        persist_manifest(takeFd_.get(), manifest_);
        groupOpen_ = false;
    }

    void recompute_counters() {
        recompute_manifest_counters(manifest_);
    }

    std::filesystem::path root_;
    Fd projectFd_;
    Fd recordingsFd_;
    Fd takeFd_;
    Lock lock_;
    Manifest manifest_;
    std::uint64_t lastTimelineEnd_{};
    Fd pendingFd_;
    SegmentInfo group_;
    bool groupOpen_{};
    bool finished_{};
    std::map<std::uint32_t, RunHandle> activeRuns_;
};

struct RecoveryContext final {
    Fd projectFd;
    Fd recordingsFd;
    struct stat rootStat{};
};

RecoveryContext open_recovery_context(const std::filesystem::path& root) {
    RecoveryContext context;
    context.projectFd = open_project_directory(root);
    require(::fstat(context.projectFd.get(), &context.rootStat) == 0,
            "cannot inspect selected project directory");
    context.recordingsFd = open_recordings_directory(context.projectFd.get(), false);
    return context;
}

Manifest read_and_verify_take(int takeFd, const std::filesystem::path& root,
                              const struct stat& rootStat, std::string_view projectId,
                              std::string_view takeId, bool inspectPending = true) {
    Manifest manifest = read_manifest(takeFd, projectId, takeId,
                                      static_cast<std::uint64_t>(rootStat.st_dev),
                                      static_cast<std::uint64_t>(rootStat.st_ino));
    verify_manifest_segments(takeFd, manifest);
    validate_segment_root_entries(takeFd, manifest);
    if (inspectPending && manifest.pendingSegment) (void)inspect_pending(takeFd, manifest);
    recompute_actual_range(manifest);
    recompute_manifest_counters(manifest);
    (void)root;
    return manifest;
}

AudioTakeReport scan_report(int takeFd, const std::filesystem::path& root,
                            const struct stat& rootStat, std::string_view projectId,
                            std::string_view takeId) {
    Manifest manifest = read_and_verify_take(takeFd, root, rootStat, projectId, takeId, true);
    if (manifest.pendingSegment) {
        auto pending = inspect_pending(takeFd, manifest);
        update_pending_report(manifest, pending);
    } else if (manifest.state == AudioTakeState::recording || manifest.state == AudioTakeState::stopping) {
        const auto latestKnown = last_valid_data_end(manifest);
        manifest.state = AudioTakeState::interrupted;
        manifest.reason = AudioTakeReason::writerFailure;
        manifest.message = "Recovered an interrupted audio take; review its residual before accepting.";
        manifest.unknownResidual = residual_is_unknown(manifest, latestKnown);
        manifest.residualFromFrame = manifest.unknownResidual
            ? std::optional<std::uint64_t>(latestKnown) : std::nullopt;
    }
    AudioTakeReport report = report_from_manifest(manifest);
    return report;
}

} // namespace

AudioTakeStorageImpl::AudioTakeStorageImpl(std::filesystem::path projectDirectory)
    : impl_(std::make_unique<Impl>(std::move(projectDirectory))) {}
AudioTakeStorageImpl::~AudioTakeStorageImpl() = default;
AudioTakeStorageImpl::AudioTakeStorageImpl(AudioTakeStorageImpl&&) noexcept = default;
AudioTakeStorageImpl& AudioTakeStorageImpl::operator=(AudioTakeStorageImpl&&) noexcept = default;

std::unique_ptr<divisi::AudioTakeWriter> AudioTakeStorageImpl::create(
    const AudioTakeRequest& request, std::string& error) {
    try {
        require(impl_ != nullptr, "audio take storage is not initialized");
        validate_request(request);
        Fd projectFd = open_project_directory(impl_->projectDirectory);
        struct stat rootStat {};
        require(::fstat(projectFd.get(), &rootStat) == 0, "cannot inspect selected project directory");
        Fd recordingsFd = open_recordings_directory(projectFd.get(), true);
        Fd takeFd = open_take_directory(recordingsFd.get(), request.takeId, true);
        Fd lockFd = open_lock_file(takeFd.get());
        Lock lock(std::move(lockFd), LOCK_EX);
        Manifest manifest;
        manifest.request = request;
        manifest.request.sourceSerial.clear(); // never persist or leak private device names.
        manifest.rootDevice = static_cast<std::uint64_t>(rootStat.st_dev);
        manifest.rootInode = static_cast<std::uint64_t>(rootStat.st_ino);
        manifest.state = AudioTakeState::recording;
        manifest.actualRange = {request.startFrame, request.startFrame};
        manifest.lastTimelineEnd = request.startFrame;
        manifest.nextSegment = 1;
        manifest.message.clear();
        persist_manifest(takeFd.get(), manifest);
        error.clear();
        return std::make_unique<StoreWriter>(impl_->projectDirectory, std::move(projectFd),
            std::move(recordingsFd), std::move(takeFd), std::move(lock), std::move(manifest));
    } catch (const std::exception& exception) {
        error = exception.what();
        return {};
    } catch (...) {
        error = "unexpected audio take storage failure";
        return {};
    }
}

std::vector<AudioTakeReport> AudioTakeStorageImpl::recover(
    std::string_view projectId, std::string& error) {
    auto result = recover_with_diagnostics(projectId);
    if (result.diagnostics.empty()) error.clear();
    else error = "One or more private recovery entries were skipped after validation.";
    return std::move(result.takes);
}

AudioTakeRecoveryResult AudioTakeStorageImpl::recover_with_diagnostics(
    std::string_view projectId) {
    AudioTakeRecoveryResult result;
    const auto add_diagnostic = [&result](std::optional<std::string> takeId,
                                          std::string message) {
        result.diagnostics.push_back(AudioTakeRecoveryDiagnostic{
            std::move(takeId), std::move(message)});
    };
    try {
        if (!impl_ || !safe_text(projectId, 256, false)) {
            add_diagnostic(std::nullopt, "Invalid project recovery request.");
            return result;
        }
        RecoveryContext context;
        try {
            context = open_recovery_context(impl_->projectDirectory);
        } catch (...) {
            add_diagnostic(std::nullopt, "Selected project recovery store is unavailable or unsafe.");
            return result;
        }
        if (!context.recordingsFd) return result;
        std::vector<std::string> names;
        try {
            names = list_names(context.recordingsFd.get());
        } catch (...) {
            add_diagnostic(std::nullopt, "Selected project recovery directory could not be enumerated.");
            return result;
        }
        for (const auto& takeId : names) {
            if (!valid_take_id(takeId)) {
                add_diagnostic(std::nullopt, "Skipped an invalid entry in the private recovery directory.");
                continue;
            }
            struct stat entry {};
            if (::fstatat(context.recordingsFd.get(), takeId.c_str(), &entry,
                          AT_SYMLINK_NOFOLLOW) != 0 || !S_ISDIR(entry.st_mode)) {
                add_diagnostic(takeId, "Skipped an unsafe take directory.");
                continue;
            }
            try {
                Fd takeFd = open_take_directory(context.recordingsFd.get(), takeId, false);
                Lock lock(open_existing_lock_file(takeFd.get()), LOCK_SH, true);
                if (!lock.locked) {
                    add_diagnostic(takeId, "Take is currently active and was not scanned.");
                    continue;
                }
                auto report = scan_report(takeFd.get(), impl_->projectDirectory, context.rootStat,
                                          projectId, takeId);
                result.takes.push_back(std::move(report));
            } catch (...) {
                add_diagnostic(takeId,
                    "Skipped a take that failed project identity or integrity validation.");
            }
        }
    } catch (...) {
        add_diagnostic(std::nullopt, "Selected project recovery is unavailable.");
    }
    return result;
}

bool AudioTakeStorageImpl::settle(std::string_view projectId, std::string_view takeId,
                                  AudioTakeReport& report, std::string& error) {
    try {
        require(impl_ != nullptr && safe_text(projectId, 256, false) && valid_take_id(takeId),
                "invalid take recovery identity");
        auto context = open_recovery_context(impl_->projectDirectory);
        require(static_cast<bool>(context.recordingsFd), "project has no private take directory");
        Fd takeFd = open_take_directory(context.recordingsFd.get(), takeId, false);
        Lock lock(open_existing_lock_file(takeFd.get()), LOCK_EX);
        Manifest manifest = read_and_verify_take(takeFd.get(), impl_->projectDirectory,
            context.rootStat, projectId, takeId, false);
        validate_segment_root_entries(takeFd.get(), manifest);

        if (!manifest.pendingSegment &&
            manifest.state != AudioTakeState::recording &&
            manifest.state != AudioTakeState::stopping) {
            refresh_report_from_manifest(report, manifest);
            error.clear();
            return true;
        }

        if (manifest.pendingSegment) {
            auto pending = inspect_pending(takeFd.get(), manifest);
            if (!pending.exists || pending.uninitialized ||
                (!pending.alreadyRenamed && pending.segment.runs.empty())) {
                if (pending.exists) {
                    safe_remove_segment_directory(takeFd.get(),
                        segment_directory_name(*manifest.pendingSegment, true),
                        manifest, pending.segment, true);
                }
                manifest.pendingSegment.reset();
                recompute_actual_range(manifest);
                recompute_manifest_counters(manifest);
                manifest.state = AudioTakeState::interrupted;
                manifest.reason = AudioTakeReason::writerFailure;
                const auto latestKnown = last_valid_data_end(manifest);
                manifest.unknownResidual = residual_is_unknown(manifest, latestKnown);
                manifest.residualFromFrame = manifest.unknownResidual
                    ? std::optional<std::uint64_t>(latestKnown) : std::nullopt;
                manifest.message = "Recovered an interrupted audio take; review its residual before accepting.";
                persist_manifest(takeFd.get(), manifest);
                refresh_report_from_manifest(report, manifest);
                error.clear();
                return true;
            }
            if (pending.alreadyRenamed) {
                manifest.segments.push_back(pending.segment);
                manifest.pendingSegment.reset();
                manifest.nextSegment = std::max(manifest.nextSegment, pending.segment.index + 1);
            } else {
                const auto index = *manifest.pendingSegment;
                const auto directoryName = segment_directory_name(index, true);
                Fd directory = open_directory_at(takeFd.get(), directoryName);
                bool hasCompleteFrames = false;
                for (auto& run : pending.segment.runs) {
                    const auto finalName = run_file_name(run.trackIndex, run.runIndex, false);
                    const auto partName = run_file_name(run.trackIndex, run.runIndex, true);
                    struct stat finalStat {};
                    struct stat partStat {};
                    std::string sourceName;
                    if (::fstatat(directory.get(), finalName.c_str(), &finalStat, AT_SYMLINK_NOFOLLOW) == 0) {
                        require(S_ISREG(finalStat.st_mode), "unsafe pending audio run");
                        sourceName = finalName;
                    } else {
                        require(errno == ENOENT, "cannot inspect pending audio run");
                        if (::fstatat(directory.get(), partName.c_str(), &partStat, AT_SYMLINK_NOFOLLOW) == 0) {
                            require(S_ISREG(partStat.st_mode), "unsafe pending audio run");
                            sourceName = partName;
                        } else {
                            require(errno == ENOENT, "cannot inspect pending audio run");
                            run.frames = 0;
                            continue;
                        }
                    }
                    Fd file = open_file_at(directory.get(), sourceName, O_RDWR);
                    if (file_size(file.get(), kWavHeaderBytes + kMaximumWavDataBytes) < kWavHeaderBytes) {
                        file.reset();
                        require(::unlinkat(directory.get(), sourceName.c_str(), 0) == 0,
                                "cannot remove a truncated interrupted route header");
                        run.frames = 0;
                        run.complete = false;
                        run.pending = true;
                        run.sizeBytes = 0;
                        run.sha256.clear();
                        continue;
                    }
                    const auto current = inspect_wav(file.get(), manifest.request.sampleRate, true);
                    if (current.frames == 0) {
                        file.reset();
                        require(::unlinkat(directory.get(), sourceName.c_str(), 0) == 0,
                                "cannot remove an empty interrupted route run");
                        run.frames = 0;
                        run.complete = false;
                        run.pending = true;
                        run.sizeBytes = 0;
                        run.sha256.clear();
                        continue;
                    }
                    patch_wav_header(file.get(), manifest.request.sampleRate, current.frames);
                    run.frames = current.frames;
                    run.sizeBytes = file_size(file.get(), kWavHeaderBytes + kMaximumWavDataBytes);
                    run.sha256 = sha256_file(file.get(), run.sizeBytes);
                    run.complete = true;
                    run.pending = false;
                    hasCompleteFrames = true;
                    if (sourceName == partName) {
                        file.reset();
                        require_absent_at(directory.get(), finalName);
                        require(::renameat(directory.get(), partName.c_str(), directory.get(), finalName.c_str()) == 0,
                                "cannot seal recovered audio run");
                    }
                }
                pending.segment.runs.erase(std::remove_if(pending.segment.runs.begin(), pending.segment.runs.end(),
                    [](const RunInfo& run) { return !run.complete || run.frames == 0; }),
                    pending.segment.runs.end());
                if (!hasCompleteFrames) {
                    // Empty/truncated runs carry no independently recoverable PCM.
                    // Remove the descriptor and directory now instead of leaving a
                    // pendingSegment pointer that requires a second settle pass.
                    directory.reset();
                    safe_remove_segment_directory(takeFd.get(),
                        segment_directory_name(index, true), manifest, pending.segment, true);
                    manifest.pendingSegment.reset();
                    recompute_actual_range(manifest);
                    recompute_manifest_counters(manifest);
                    manifest.state = AudioTakeState::interrupted;
                    manifest.reason = AudioTakeReason::writerFailure;
                    const auto latestKnown = last_valid_data_end(manifest);
                    manifest.unknownResidual = residual_is_unknown(manifest, latestKnown);
                    manifest.residualFromFrame = manifest.unknownResidual
                        ? std::optional<std::uint64_t>(latestKnown) : std::nullopt;
                    manifest.message = "Recovered an interrupted audio take; review its residual before accepting.";
                    persist_manifest(takeFd.get(), manifest);
                    refresh_report_from_manifest(report, manifest);
                    error.clear();
                    return true;
                }
                pending.segment.endFrame = pending.segment.startFrame;
                for (const auto& run : pending.segment.runs) {
                    pending.segment.endFrame = std::max(pending.segment.endFrame, run.startFrame + run.frames);
                }
                const std::uint64_t groupEnd = pending.segment.endFrame;
                for (std::size_t route = 0; route < manifest.request.routes.size(); ++route) {
                    std::uint64_t routeEnd = pending.segment.startFrame;
                    for (const auto& run : pending.segment.runs) {
                        if (run.trackIndex == route) routeEnd = std::max(routeEnd, run.startFrame + run.frames);
                    }
                    if (routeEnd < groupEnd && routeEnd >= pending.segment.startFrame) {
                        merge_gap(manifest, AudioTakeGap{routeEnd, groupEnd,
                            std::uint64_t{1} << route, AudioTakeGapReason::interrupted, true});
                    }
                }
                write_pending_segment_descriptor(directory.get(), manifest, pending.segment, true);
                require(::fsync(directory.get()) == 0, "cannot sync recovered segment");
                directory.reset();
                const auto finalDirectory = segment_directory_name(index, false);
                require_absent_at(takeFd.get(), finalDirectory);
                require(::renameat(takeFd.get(), directoryName.c_str(), takeFd.get(), finalDirectory.c_str()) == 0,
                        "cannot publish recovered segment");
                require(::fsync(takeFd.get()) == 0, "cannot sync recovered segment directory");
                manifest.segments.push_back(pending.segment);
                manifest.pendingSegment.reset();
                manifest.nextSegment = std::max(manifest.nextSegment, index + 1);
            }
        }
        recompute_actual_range(manifest);
        recompute_manifest_counters(manifest);
        manifest.state = AudioTakeState::interrupted;
        manifest.reason = AudioTakeReason::writerFailure;
        const auto latestKnown = last_valid_data_end(manifest);
        manifest.unknownResidual = residual_is_unknown(manifest, latestKnown);
        manifest.residualFromFrame = manifest.unknownResidual
            ? std::optional<std::uint64_t>(latestKnown) : std::nullopt;
        manifest.message = "Recovered an interrupted audio take; review its residual before accepting.";
        persist_manifest(takeFd.get(), manifest);
        verify_manifest_segments(takeFd.get(), manifest);
        refresh_report_from_manifest(report, manifest);
        error.clear();
        return true;
    } catch (const std::exception& exception) {
        error = exception.what();
        return false;
    } catch (...) {
        error = "unexpected audio take settlement failure";
        return false;
    }
}

bool AudioTakeStorageImpl::discard(std::string_view projectId, std::string_view takeId,
                                   std::string& error) {
    try {
        require(impl_ != nullptr && safe_text(projectId, 256, false) && valid_take_id(takeId),
                "invalid take discard identity");
        auto context = open_recovery_context(impl_->projectDirectory);
        if (!context.recordingsFd) {
            error.clear();
            return true;
        }
        struct stat takeEntry {};
        const std::string ownedTakeId(takeId);
        if (::fstatat(context.recordingsFd.get(), ownedTakeId.c_str(), &takeEntry,
                      AT_SYMLINK_NOFOLLOW) != 0) {
            require(errno == ENOENT, "cannot inspect take discard target");
            error.clear();
            return true;
        }
        require(S_ISDIR(takeEntry.st_mode), "take discard target is not a directory");
        Fd takeFd = open_take_directory(context.recordingsFd.get(), takeId, false);
        Lock lock(open_existing_lock_file(takeFd.get()), LOCK_EX);
        Manifest manifest = read_and_verify_take(takeFd.get(), impl_->projectDirectory,
            context.rootStat, projectId, takeId, true);
        safe_discard_take(takeFd.get(), manifest, true);
        takeFd.reset();
        require(::unlinkat(context.recordingsFd.get(), std::string(takeId).c_str(), AT_REMOVEDIR) == 0,
                "cannot remove validated take directory");
        require(::fsync(context.recordingsFd.get()) == 0, "cannot sync take removal");
        error.clear();
        return true;
    } catch (const std::exception& exception) {
        error = exception.what();
        return false;
    } catch (...) {
        error = "unexpected audio take discard failure";
        return false;
    }
}

} // namespace divisi::recording

namespace divisi {

std::unique_ptr<AudioTakeStorage> make_audio_take_storage(const std::filesystem::path& projectRoot) {
    return std::make_unique<recording::AudioTakeStorageImpl>(projectRoot);
}

} // namespace divisi
