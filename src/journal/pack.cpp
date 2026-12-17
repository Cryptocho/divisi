#include <divisi/pack.hpp>
#include <divisi/catalog.hpp>

#include "journal_schema.hpp"

#include <archive.h>
#include <archive_entry.h>
#include <nlohmann/json.hpp>
#include <openssl/evp.h>
#include <sqlite3.h>

#include <sys/stat.h>
#include <sys/syscall.h>
#include <fcntl.h>
#include <unistd.h>
#include <linux/fs.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cctype>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>

namespace divisi {
namespace {

using Json = nlohmann::json;
constexpr std::uint32_t kPackFormatVersion = 1;
constexpr std::size_t kMaxManifestBytes = 16 * 1024 * 1024;
constexpr std::uint64_t kMaxSnapshotBytes = 128ULL * 1024 * 1024;
constexpr std::uint64_t kMaxPackArchiveBytes = 8ULL * 1024 * 1024 * 1024;
constexpr std::uint64_t kMaxPackExpandedBytes = 16ULL * 1024 * 1024 * 1024;
constexpr std::size_t kMaxPackEntries = 200'000;
constexpr std::uint64_t kMaxProjectFileBytes = 4ULL * 1024 * 1024 * 1024;
constexpr std::uint64_t kMaxPluginStateBytes = 64ULL * 1024 * 1024;
constexpr std::uint64_t kMaxProjectFilesExpandedBytes = 16ULL * 1024 * 1024 * 1024;
constexpr std::size_t kMaxProjectFiles = 199'996;
std::atomic<std::uint64_t> gPackTempId{0};

[[noreturn]] void fail(std::string_view message) {
    throw JournalError(std::string(message));
}

[[noreturn]] void systemFail(std::string_view operation) {
    throw JournalError(std::string(operation) + ": " + std::strerror(errno));
}

class Fd {
public:
    explicit Fd(int fd = -1) noexcept : fd_(fd) {}
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    Fd(Fd&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
    Fd& operator=(Fd&& other) noexcept {
        if (this != &other) {
            reset();
            fd_ = std::exchange(other.fd_, -1);
        }
        return *this;
    }
    ~Fd() { reset(); }
    [[nodiscard]] int get() const noexcept { return fd_; }
    [[nodiscard]] int release() noexcept { return std::exchange(fd_, -1); }
    void reset(int fd = -1) noexcept {
        if (fd_ >= 0) (void)::close(fd_);
        fd_ = fd;
    }
    void closeChecked(std::string_view operation) {
        const int fd = release();
        if (fd >= 0 && ::close(fd) != 0) systemFail(operation);
    }
private:
    int fd_;
};

class Digest {
public:
    Digest() : ctx_(EVP_MD_CTX_new()) {
        if (!ctx_ || EVP_DigestInit_ex(ctx_, EVP_sha256(), nullptr) != 1) {
            if (ctx_) EVP_MD_CTX_free(ctx_);
            ctx_ = nullptr;
            fail("could not initialize SHA-256");
        }
    }
    ~Digest() { EVP_MD_CTX_free(ctx_); }
    Digest(const Digest&) = delete;
    Digest& operator=(const Digest&) = delete;
    void add(const void* data, std::size_t size) {
        if (EVP_DigestUpdate(ctx_, data, size) != 1) fail("could not update SHA-256");
    }
    [[nodiscard]] std::string finish() {
        std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
        unsigned int size = 0;
        if (EVP_DigestFinal_ex(ctx_, digest.data(), &size) != 1 || size != 32) {
            fail("could not finalize SHA-256");
        }
        static constexpr char hex[] = "0123456789abcdef";
        std::string value;
        value.reserve(64);
        for (unsigned int i = 0; i < size; ++i) {
            value.push_back(hex[digest[i] >> 4]);
            value.push_back(hex[digest[i] & 0x0f]);
        }
        return value;
    }
private:
    EVP_MD_CTX* ctx_{};
};

[[nodiscard]] bool isHash(std::string_view text) noexcept {
    if (text.size() != 64) return false;
    return std::all_of(text.begin(), text.end(), [](unsigned char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
    });
}

std::string canonicalHash(std::string_view text) {
    if (!isHash(text)) fail("expected a bare 64-character SHA-256 hex hash");
    std::string value(text);
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
        return static_cast<char>(c >= 'A' && c <= 'F' ? c - 'A' + 'a' : c);
    });
    return value;
}

void validateBranch(std::string_view name) {
    if (name.empty() || name.size() > 128 || name == "." || name == ".." ||
        !((name.front() >= 'A' && name.front() <= 'Z') ||
          (name.front() >= 'a' && name.front() <= 'z') ||
          (name.front() >= '0' && name.front() <= '9'))) {
        fail("invalid branch name in pack manifest");
    }
    for (unsigned char c : name) {
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-')) {
            fail("invalid branch name in pack manifest");
        }
    }
}

void writeAll(int fd, const unsigned char* data, std::size_t size) {
    std::size_t offset = 0;
    while (offset < size) {
        const ssize_t count = ::write(fd, data + offset, size - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) systemFail("write pack staging file");
        offset += static_cast<std::size_t>(count);
    }
}

Fd openDirectory(const std::filesystem::path& path) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) systemFail("open pack directory");
    return Fd(fd);
}

Fd openDirectoryAt(int parent, const char* name) {
    const int fd = ::openat(parent, name, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) systemFail(std::string("open pack directory ") + name);
    return Fd(fd);
}

Fd makeDirectoryAt(int parent, const char* name) {
    if (::mkdirat(parent, name, 0700) != 0 && errno != EEXIST) systemFail("create pack directory");
    struct stat status{};
    if (::fstatat(parent, name, &status, AT_SYMLINK_NOFOLLOW) != 0) systemFail("inspect pack directory");
    if (!S_ISDIR(status.st_mode)) fail("pack staging entry is not a directory");
    return openDirectoryAt(parent, name);
}

void syncDirectory(int fd) {
    if (::fsync(fd) != 0) systemFail("sync pack directory");
}

std::string generatedName(std::string_view prefix, std::string_view suffix) {
    return std::string(prefix) + std::to_string(static_cast<unsigned long long>(::getpid())) + "-" +
           std::to_string(static_cast<unsigned long long>(gPackTempId.fetch_add(1))) + std::string(suffix);
}

std::filesystem::path canonicalParentAndCheckFresh(const std::filesystem::path& input,
                                                    std::string_view suffix) {
    if (input.empty()) fail("destination path cannot be empty");
    const auto absolute = std::filesystem::absolute(input).lexically_normal();
    const std::string filename = absolute.filename().string();
    if (filename.empty() || filename == "." || !filename.ends_with(suffix)) {
        fail(std::string("destination name must end in ") + std::string(suffix));
    }
    std::error_code error;
    const auto status = std::filesystem::symlink_status(absolute, error);
    if (!error && status.type() != std::filesystem::file_type::not_found) {
        fail("destination already exists; pack operations never overwrite");
    }
    const auto parent = absolute.parent_path();
    if (!std::filesystem::is_directory(parent)) fail("destination parent must already exist");
    const auto canonicalParent = std::filesystem::canonical(parent, error);
    if (error) fail("cannot resolve destination parent: " + error.message());
    return canonicalParent / absolute.filename();
}

std::filesystem::path checkedPackInput(const std::filesystem::path& input) {
    if (input.empty()) fail("pack input path cannot be empty");
    const auto absolute = std::filesystem::absolute(input).lexically_normal();
    if (!absolute.filename().string().ends_with(".divisipack")) fail("pack filename must end in .divisipack");
    struct stat status{};
    if (::lstat(absolute.c_str(), &status) != 0) systemFail("inspect pack input");
    if (!S_ISREG(status.st_mode)) fail("pack input must be a regular non-symlink file");
    return std::filesystem::canonical(absolute);
}

std::filesystem::path createStagingDirectory(const std::filesystem::path& parent,
                                             std::string_view destinationName) {
    std::string pattern = (parent / ("." + std::string(destinationName) + ".stage-XXXXXX")).string();
    std::vector<char> buffer(pattern.begin(), pattern.end());
    buffer.push_back('\0');
    char* created = ::mkdtemp(buffer.data());
    if (!created) systemFail("create private unpack staging directory");
    return std::filesystem::path(created);
}

class StagingCleanup {
public:
    explicit StagingCleanup(std::filesystem::path path) : path_(std::move(path)) {}
    ~StagingCleanup() {
        if (keep_) return;
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }
    void keep() noexcept { keep_ = true; }
private:
    std::filesystem::path path_;
    bool keep_{};
};


bool verifyBlobAt(int directory, const std::string& hash, std::string_view suffix,
                  std::uint64_t* sizeOut = nullptr,
                  std::uint64_t maxBytes = kMaxProjectFileBytes,
                  std::string* contentsOut = nullptr) {
    try {
        const std::uint64_t byteLimit = contentsOut
            ? std::min(maxBytes, kMaxSnapshotBytes) : maxBytes;
        const std::string safeHash = canonicalHash(hash);
        const std::string filename = safeHash + std::string(suffix);
        Fd file(::openat(directory, filename.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
        if (file.get() < 0) return false;
        struct stat status{};
        if (::fstat(file.get(), &status) != 0 || !S_ISREG(status.st_mode) || status.st_size < 0 ||
            static_cast<std::uint64_t>(status.st_size) > byteLimit) return false;
        if (contentsOut) {
            contentsOut->clear();
            contentsOut->reserve(static_cast<std::size_t>(status.st_size));
        }
        Digest digest;
        std::array<unsigned char, 128 * 1024> buffer{};
        std::uint64_t total = 0;
        for (;;) {
            const ssize_t count = ::read(file.get(), buffer.data(), buffer.size());
            if (count < 0 && errno == EINTR) continue;
            if (count < 0) return false;
            if (count == 0) break;
            const auto amount = static_cast<std::size_t>(count);
            if (amount > byteLimit - total) return false;
            digest.add(buffer.data(), amount);
            if (contentsOut)
                contentsOut->append(reinterpret_cast<const char*>(buffer.data()), amount);
            total += static_cast<std::uint64_t>(amount);
        }
        if (sizeOut) *sizeOut = total;
        return digest.finish() == safeHash;
    } catch (...) {
        return false;
    }
}


Json projectMetadataJson(const ProjectMetadata& metadata) {
    return Json{{"defaultBranch", metadata.defaultBranch}, {"formatVersion", 1},
                {"name", metadata.name}, {"projectId", metadata.projectId},
                {"projectSchemaVersion", metadata.schemaVersion}};
}

ProjectMetadata parseProjectMetadataJson(std::string_view bytes) {
    try {
        const Json json = Json::parse(bytes);
        if (json.at("formatVersion").get<std::uint32_t>() != 1) fail("unsupported project.json format version");
        ProjectMetadata metadata;
        metadata.projectId = json.at("projectId").get<std::string>();
        metadata.name = json.at("name").get<std::string>();
        metadata.schemaVersion = json.at("projectSchemaVersion").get<std::uint32_t>();
        metadata.defaultBranch = json.at("defaultBranch").get<std::string>();
        if (metadata.projectId.empty() || metadata.schemaVersion != currentSchemaVersion || metadata.defaultBranch != "main") {
            fail("unsupported or inconsistent project metadata");
        }
        return metadata;
    } catch (const JournalError&) {
        throw;
    } catch (const std::exception& error) {
        throw JournalError("invalid pack project metadata: " + std::string(error.what()));
    }
}

Json revisionJson(const RevisionInfo& revision) {
    return Json{{"author", revision.author}, {"branch", revision.branch}, {"created_at_unix_ms", revision.createdAtUnixMs},
                {"history_action", revision.historyAction}, {"history_target", revision.historyTarget},
                {"id", revision.id}, {"label", revision.label}, {"parents", revision.parents},
                {"snapshot_hash", revision.snapshotHash}};
}

RevisionInfo parseRevisionJson(const Json& json) {
    RevisionInfo revision;
    revision.id = canonicalHash(json.at("id").get<std::string>());
    revision.branch = json.at("branch").get<std::string>();
    validateBranch(revision.branch);
    revision.author = json.at("author").get<std::string>();
    revision.label = json.at("label").get<std::string>();
    revision.snapshotHash = canonicalHash(json.at("snapshot_hash").get<std::string>());
    revision.createdAtUnixMs = json.at("created_at_unix_ms").get<std::int64_t>();
    revision.historyAction = json.value("history_action", std::string("edit"));
    revision.historyTarget = json.value("history_target", std::string{});
    if (revision.historyAction == "edit") {
        if (!revision.historyTarget.empty()) fail("edit revision cannot have a historyTarget");
    } else if (revision.historyAction == "undo" || revision.historyAction == "redo") {
        revision.historyTarget = canonicalHash(revision.historyTarget);
    } else {
        fail("invalid historyAction in pack manifest");
    }
    if (json.contains("parents")) {
        for (const auto& value : json.at("parents")) revision.parents.push_back(canonicalHash(value.get<std::string>()));
    }
    return revision;
}

Json branchJson(const BranchInfo& branch) {
    return Json{{"author", branch.author}, {"created_at_unix_ms", branch.createdAtUnixMs},
                {"head_revision", branch.headRevision}, {"name", branch.name}};
}

BranchInfo parseBranchJson(const Json& json) {
    BranchInfo branch;
    branch.name = json.at("name").get<std::string>();
    validateBranch(branch.name);
    branch.headRevision = canonicalHash(json.at("head_revision").get<std::string>());
    branch.author = json.at("author").get<std::string>();
    branch.createdAtUnixMs = json.at("created_at_unix_ms").get<std::int64_t>();
    return branch;
}

Json dependencyJson(const PackDependency& dependency) {
    return Json{{"asset_id", dependency.assetId}, {"content_hash", dependency.contentHash},
                {"reason", dependency.reason}};
}

PackDependency parseDependencyJson(const Json& json) {
    PackDependency dependency;
    dependency.assetId = json.value("asset_id", std::string{});
    dependency.contentHash = json.value("content_hash", std::string{});
    if (!dependency.contentHash.empty()) dependency.contentHash = canonicalHash(dependency.contentHash);
    dependency.reason = json.at("reason").get<std::string>();
    if (dependency.reason.empty()) fail("pack dependency has an empty reason");
    return dependency;
}

struct ProjectFileRecord {
    std::string path;
    std::string sha256;
    std::uint64_t size{};
    bool trustedState{true};
};

bool validUtf8(std::string_view text) noexcept {
    std::size_t i = 0;
    while (i < text.size()) {
        const unsigned char first = static_cast<unsigned char>(text[i++]);
        if (first <= 0x7f) continue;
        unsigned int continuation = 0;
        std::uint32_t value = 0;
        if (first >= 0xc2 && first <= 0xdf) {
            continuation = 1;
            value = first & 0x1f;
        } else if (first >= 0xe0 && first <= 0xef) {
            continuation = 2;
            value = first & 0x0f;
        } else if (first >= 0xf0 && first <= 0xf4) {
            continuation = 3;
            value = first & 0x07;
        } else {
            return false;
        }
        if (i + continuation > text.size()) return false;
        for (unsigned int n = 0; n < continuation; ++n) {
            const unsigned char next = static_cast<unsigned char>(text[i++]);
            if ((next & 0xc0) != 0x80) return false;
            value = (value << 6) | (next & 0x3f);
        }
        if ((continuation == 2 && value < 0x800) ||
            (continuation == 3 && value < 0x10000) ||
            (value >= 0xd800 && value <= 0xdfff) || value > 0x10ffff) {
            return false;
        }
    }
    return true;
}

bool isProjectFilePath(std::string_view path) noexcept {
    if (path.empty() || path.size() > 4096 || path.front() == '/' ||
        path.find('\\') != std::string_view::npos || !validUtf8(path)) return false;
    const auto slash = path.find('/');
    if (slash == std::string_view::npos) return false;
    const std::string_view root = path.substr(0, slash);
    if (root != "notes" && root != "scripts" && root != "plugin-states") return false;
    std::size_t start = 0;
    while (start < path.size()) {
        const std::size_t end = path.find('/', start);
        const auto component = path.substr(start, end == std::string_view::npos ? path.size() - start : end - start);
        if (component.empty() || component == "." || component == "..") return false;
        if (end == std::string_view::npos) break;
        start = end + 1;
    }
    return path.back() != '/';
}
/// Only direct 64-hex leaves are managed opaque state blobs; nested or
/// differently named plugin-states files remain user sidecars.
bool managedPluginStatePath(std::string_view path) noexcept {
    constexpr std::string_view prefix = "plugin-states/";
    if (!path.starts_with(prefix)) return false;
    const std::string_view hash = path.substr(prefix.size());
    if (hash.size() != 64 || hash.find('/') != std::string_view::npos) return false;
    return std::all_of(hash.begin(), hash.end(), [](unsigned char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
               (c >= 'A' && c <= 'F');
    });
}

std::string lowerAscii(std::string_view value) {
    std::string result(value);
    std::transform(result.begin(), result.end(), result.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return result;
}

bool privateProjectPath(std::string_view path) {
    std::size_t start = 0;
    while (start < path.size()) {
        const std::size_t end = path.find('/', start);
        const std::string component = lowerAscii(path.substr(
            start, end == std::string_view::npos ? path.size() - start : end - start));
        const std::size_t extension = component.find('.');
        const std::string_view stem(component.data(),
            extension == std::string::npos ? component.size() : extension);
        if (component == ".env" || component.starts_with(".env.") ||
            component == ".credentials" || component == ".secret" || component == ".token" ||
            stem == "credentials" || stem == "credential" || stem == "secrets" ||
            stem == "secret" || stem == "password" || stem == "passwd" || stem == "token" ||
            stem == "api_key" || stem == "api-key" || stem == "private" ||
            stem == "id_rsa" || stem == "id_ed25519" ||
            component == ".ssh" || component == ".gnupg" ||
            stem == "private_conversation" || stem == "private-chat" ||
            stem == "chat" || stem == "chats" || stem == "conversation" ||
            stem == "conversations" || stem == "messages" || stem == "transcript" ||
            stem == "transcripts" || stem == "chat_history" || stem == "conversation_history" ||
            stem == "chat-transcript" || stem == "conversation-transcript") {
            return true;
        }
        static constexpr std::array<std::string_view, 4> keySuffixes = {
            ".pem", ".p12", ".pfx", ".key"
        };
        if (std::any_of(keySuffixes.begin(), keySuffixes.end(), [&](std::string_view suffix) {
                return component.ends_with(suffix);
            })) {
            return true;
        }
        if (end == std::string_view::npos) break;
        start = end + 1;
    }
    return false;
}

bool pluginBinaryPath(std::string_view path) {
    static constexpr std::array<std::string_view, 15> suffixes = {
        ".so", ".dll", ".dylib", ".exe", ".com", ".vst", ".vst3",
        ".component", ".aaxplugin", ".app", ".bundle", ".framework", ".wasm", ".o", ".lib"
    };
    std::size_t start = 0;
    while (start < path.size()) {
        const std::size_t end = path.find('/', start);
        const std::string component = lowerAscii(path.substr(
            start, end == std::string_view::npos ? path.size() - start : end - start));
        if (std::any_of(suffixes.begin(), suffixes.end(), [&](std::string_view suffix) {
                return component.ends_with(suffix);
            })) {
            return true;
        }
        if (end == std::string_view::npos) break;
        start = end + 1;
    }
    return false;
}

bool pluginBinarySignature(const unsigned char* bytes, std::size_t size) noexcept {
    if (size >= 4 && bytes[0] == 0x7f && bytes[1] == 'E' && bytes[2] == 'L' && bytes[3] == 'F') return true;
    if (size >= 4) {
        const std::array<unsigned char, 4> prefix{bytes[0], bytes[1], bytes[2], bytes[3]};
        return prefix == std::array<unsigned char, 4>{0xfe, 0xed, 0xfa, 0xce} ||
               prefix == std::array<unsigned char, 4>{0xce, 0xfa, 0xed, 0xfe} ||
               prefix == std::array<unsigned char, 4>{0xfe, 0xed, 0xfa, 0xcf} ||
               prefix == std::array<unsigned char, 4>{0xcf, 0xfa, 0xed, 0xfe} ||
               prefix == std::array<unsigned char, 4>{0xca, 0xfe, 0xba, 0xbe};
    }
    return false;
}

std::uint32_t peHeaderOffset(const unsigned char* dosHeader) noexcept {
    return static_cast<std::uint32_t>(dosHeader[0x3c]) |
           (static_cast<std::uint32_t>(dosHeader[0x3d]) << 8) |
           (static_cast<std::uint32_t>(dosHeader[0x3e]) << 16) |
           (static_cast<std::uint32_t>(dosHeader[0x3f]) << 24);
}

bool isPeSignature(const unsigned char* bytes) noexcept {
    return bytes[0] == 'P' && bytes[1] == 'E' && bytes[2] == 0 && bytes[3] == 0;
}

class PluginSignatureProbe {
public:
    bool consume(const unsigned char* bytes, std::size_t size,
                 std::uint64_t streamOffset, std::uint64_t advertised) noexcept {
        if (streamOffset < firstBytes_.size()) {
            const auto offset = static_cast<std::size_t>(streamOffset);
            const std::size_t count = std::min<std::size_t>(
                firstBytes_.size() - offset, size);
            std::copy_n(bytes, count, firstBytes_.data() + offset);
            firstBytesSize_ = std::max(firstBytesSize_,
                offset + count);
            if (firstBytesSize_ == firstBytes_.size() &&
                pluginBinarySignature(firstBytes_.data(), firstBytesSize_)) return true;
        }
        if (streamOffset < dosHeader_.size()) {
            const auto offset = static_cast<std::size_t>(streamOffset);
            const std::size_t count = std::min<std::size_t>(
                dosHeader_.size() - offset, size);
            std::copy_n(bytes, count, dosHeader_.data() + offset);
            dosHeaderSize_ = std::max(dosHeaderSize_,
                offset + count);
        }
        if (!peOffsetChecked_ && dosHeaderSize_ == dosHeader_.size()) {
            peOffsetChecked_ = true;
            if (dosHeader_[0] == 'M' && dosHeader_[1] == 'Z') {
                peOffset_ = peHeaderOffset(dosHeader_.data());
                hasPeOffset_ = peOffset_ >= dosHeader_.size() &&
                    peOffset_ <= advertised && advertised - peOffset_ >= peHeader_.size();
            }
        }
        if (!hasPeOffset_) return false;
        for (std::size_t index = 0; index < size; ++index) {
            const std::uint64_t position = streamOffset + index;
            if (position >= peOffset_ && position - peOffset_ < peHeader_.size() &&
                position == peOffset_ + peHeaderBytes_) {
                peHeader_[peHeaderBytes_++] = bytes[index];
            }
        }
        return peHeaderBytes_ == peHeader_.size() && isPeSignature(peHeader_.data());
    }

private:
    std::array<unsigned char, 4> firstBytes_{};
    std::size_t firstBytesSize_{};
    std::array<unsigned char, 0x40> dosHeader_{};
    std::size_t dosHeaderSize_{};
    bool peOffsetChecked_{};
    bool hasPeOffset_{};
    std::uint64_t peOffset_{};
    std::array<unsigned char, 4> peHeader_{};
    std::size_t peHeaderBytes_{};
};

bool possibleCredentialContent(std::string_view bytes) {
    const std::string lower = lowerAscii(bytes);
    static constexpr std::array<std::string_view, 33> markers = {
        "-----begin private key-----", "-----begin rsa private key-----",
        "-----begin ec private key-----", "-----begin dsa private key-----",
        "-----begin openssh private key-----",
        "aws_secret_access_key", "aws_access_key_id",
        "client_secret=", "\"client_secret\":", "access_token=", "\"access_token\":",
        "refresh_token=", "\"refresh_token\":", "api_key=", "\"api_key\":", "api_key:",
        "api-key:", "authorization: bearer", "authorization: basic", "password=",
        "\"password\":", "password:", "secret=", "\"secret\":", "secret:",
        "secret_key=", "\"secret_key\":", "api_token=", "\"api_token\":",
        "token=", "\"token\":", "private_key=", "\"private_key\":"
    };
    return std::any_of(markers.begin(), markers.end(), [&](std::string_view marker) {
        return lower.find(marker) != std::string::npos;
    });
}

Json projectFileJson(const ProjectFileRecord& file) {
    return Json{{"path", file.path}, {"sha256", file.sha256}, {"size", file.size}};
}

ProjectFileRecord parseProjectFile(const Json& json) {
    ProjectFileRecord file;
    file.path = json.at("path").get<std::string>();
    if (!isProjectFilePath(file.path)) fail("unsafe project file path in pack manifest");
    file.sha256 = canonicalHash(json.at("sha256").get<std::string>());
    file.size = json.at("size").get<std::uint64_t>();
    if (file.size > kMaxProjectFileBytes) fail("project file exceeds its configured size limit");
    return file;
}

std::vector<PackFileOmission> parseProjectFileOmissions(const Json& json) {
    std::vector<PackFileOmission> omissions;
    std::set<std::string> reasons;
    std::uint64_t total = 0;
    for (const auto& value : json) {
        PackFileOmission omission;
        omission.reason = value.at("reason").get<std::string>();
        omission.count = value.at("count").get<std::uint64_t>();
        if ((omission.reason != "private-or-credential" &&
             omission.reason != "plugin-binary" &&
             omission.reason != "project-files-not-included" &&
             omission.reason != "missing-plugin-state") ||
            omission.count == 0 || !reasons.insert(omission.reason).second ||
            omission.count > kMaxProjectFiles - total) {
            fail("invalid omitted project file record");
        }
        total += omission.count;
        omissions.push_back(std::move(omission));
    }
    return omissions;
}

struct Manifest {
    ProjectMetadata project;
    bool includeHistory{};
    bool completeHistory{};
    bool portable{true};
    std::string snapshotSourceRevision;
    std::string snapshotHash;
    std::vector<std::string> sourceRevisions;
    std::vector<BranchInfo> branches;
    std::vector<RevisionInfo> revisions;
    std::vector<std::string> objectHashes;
    std::vector<std::string> assetHashes;
    std::vector<std::string> excludedAssetHashes;
    std::vector<PackDependency> unbundledAssets;
    std::vector<ProjectFileRecord> projectFiles;
    std::vector<PackFileOmission> unbundledFiles;
};

Json manifestJson(const Manifest& manifest) {
    Json branches = Json::array();
    Json revisions = Json::array();
    Json dependencies = Json::array();
    Json projectFiles = Json::array();
    Json unbundledFiles = Json::array();
    for (const auto& value : manifest.branches) branches.push_back(branchJson(value));
    for (const auto& value : manifest.revisions) revisions.push_back(revisionJson(value));
    for (const auto& value : manifest.unbundledAssets) dependencies.push_back(dependencyJson(value));
    for (const auto& value : manifest.projectFiles) projectFiles.push_back(projectFileJson(value));
    for (const auto& value : manifest.unbundledFiles) {
        unbundledFiles.push_back(Json{{"count", value.count}, {"reason", value.reason}});
    }
    return Json{{"asset_hashes", manifest.assetHashes}, {"branches", std::move(branches)},
                {"complete_history", manifest.completeHistory}, {"excluded_asset_hashes", manifest.excludedAssetHashes},
                {"format", "divisipack"}, {"format_version", kPackFormatVersion},
                {"include_history", manifest.includeHistory}, {"object_hashes", manifest.objectHashes},
                {"portable", manifest.portable}, {"project", projectMetadataJson(manifest.project)},
                {"project_files", std::move(projectFiles)}, {"revisions", std::move(revisions)},
                {"snapshot_hash", manifest.snapshotHash},
                {"snapshot_source_revision", manifest.snapshotSourceRevision},
                {"source_revisions", manifest.sourceRevisions}, {"unbundled_assets", std::move(dependencies)},
                {"unbundled_files", std::move(unbundledFiles)}};
}

Manifest parseManifest(std::string_view bytes) {
    try {
        const Json json = Json::parse(bytes);
        if (json.at("format").get<std::string>() != "divisipack" ||
            json.at("format_version").get<std::uint32_t>() != kPackFormatVersion) {
            fail("unknown or unsupported .divisipack format");
        }
        Manifest manifest;
        manifest.project = parseProjectMetadataJson(json.at("project").dump());
        manifest.includeHistory = json.at("include_history").get<bool>();
        manifest.completeHistory = json.at("complete_history").get<bool>();
        manifest.portable = json.at("portable").get<bool>();
        manifest.snapshotHash = json.value("snapshot_hash", std::string{});
        manifest.snapshotSourceRevision = json.value("snapshot_source_revision", std::string{});
        if (!manifest.snapshotHash.empty()) manifest.snapshotHash = canonicalHash(manifest.snapshotHash);
        if (!manifest.snapshotSourceRevision.empty()) manifest.snapshotSourceRevision = canonicalHash(manifest.snapshotSourceRevision);
        for (const auto& value : json.at("source_revisions")) manifest.sourceRevisions.push_back(canonicalHash(value.get<std::string>()));
        for (const auto& value : json.at("branches")) manifest.branches.push_back(parseBranchJson(value));
        for (const auto& value : json.at("revisions")) manifest.revisions.push_back(parseRevisionJson(value));
        for (const auto& value : json.at("object_hashes")) manifest.objectHashes.push_back(canonicalHash(value.get<std::string>()));
        for (const auto& value : json.at("asset_hashes")) manifest.assetHashes.push_back(canonicalHash(value.get<std::string>()));
        for (const auto& value : json.value("excluded_asset_hashes", Json::array())) {
            manifest.excludedAssetHashes.push_back(canonicalHash(value.get<std::string>()));
        }
        for (const auto& value : json.at("unbundled_assets")) manifest.unbundledAssets.push_back(parseDependencyJson(value));
        for (const auto& value : json.value("project_files", Json::array())) {
            manifest.projectFiles.push_back(parseProjectFile(value));
        }
        manifest.unbundledFiles =
            parseProjectFileOmissions(json.value("unbundled_files", Json::array()));
        if (manifest.projectFiles.size() > kMaxProjectFiles) fail("too many project files in pack manifest");
        std::uint64_t projectFileBytes = 0;
        for (const auto& file : manifest.projectFiles) {
            if (privateProjectPath(file.path) || pluginBinaryPath(file.path)) {
                fail("pack manifest attempts to include private or executable project content");
            }
            if (projectFileBytes > kMaxProjectFilesExpandedBytes - file.size) {
                fail("project files exceed their configured total size limit");
            }
            projectFileBytes += file.size;
        }
        std::set<std::string> projectFilePaths;
        for (const auto& file : manifest.projectFiles) {
            if (!projectFilePaths.insert(file.path).second) fail("duplicate project file path in pack manifest");
        }
        auto unique = [](const auto& values) {
            using Value = typename std::decay_t<decltype(values)>::value_type;
            std::set<Value> seen;
            for (const auto& value : values) if (!seen.insert(value).second) return false;
            return true;
        };
        if (!unique(manifest.sourceRevisions) || !unique(manifest.objectHashes) || !unique(manifest.assetHashes)) {
            fail("duplicate hash or reference in pack manifest");
        }
        if (!unique(manifest.excludedAssetHashes)) fail("duplicate excluded asset hash");
        const std::set<std::string> excluded(manifest.excludedAssetHashes.begin(), manifest.excludedAssetHashes.end());
        const std::set<std::string> bundled(manifest.assetHashes.begin(), manifest.assetHashes.end());
        for (const auto& hash : excluded) {
            if (bundled.contains(hash)) fail("excluded asset hash is also bundled");
            if (std::none_of(manifest.unbundledAssets.begin(), manifest.unbundledAssets.end(),
                             [&](const PackDependency& dependency) {
                                 return dependency.contentHash == hash && dependency.reason == "excluded-reference-only";
                             })) {
                fail("excluded hash has no reference-only manifest record");
            }
        }
        for (const auto& dependency : manifest.unbundledAssets) {
            if (dependency.reason == "excluded-reference-only" &&
                (dependency.contentHash.empty() || !excluded.contains(dependency.contentHash))) {
                fail("reference-only dependency is absent from excluded hash list");
            }
        }
        if (manifest.portable &&
            (!manifest.unbundledAssets.empty() || !manifest.excludedAssetHashes.empty() ||
             !manifest.unbundledFiles.empty())) {
            fail("portable pack declares omitted content");
        }
        if (manifest.completeHistory && !manifest.includeHistory) fail("completeHistory requires history data");
        if (manifest.includeHistory) {
            if (manifest.revisions.empty() || manifest.branches.empty() || manifest.snapshotHash.size() != 0) {
                fail("history pack has inconsistent revision metadata");
            }
        } else if (!manifest.revisions.empty() || !manifest.branches.empty() ||
                   manifest.snapshotSourceRevision.empty() || manifest.snapshotHash.empty()) {
            fail("snapshot-only pack has inconsistent metadata");
        }
        return manifest;
    } catch (const JournalError&) {
        throw;
    } catch (const std::exception& error) {
        throw JournalError("invalid .divisipack manifest: " + std::string(error.what()));
    }
}


struct ProjectFileInventory {
    std::vector<ProjectFileRecord> files;
    std::map<std::string, std::uint64_t> omissions;
    std::uint64_t expandedBytes{};
    std::size_t entries{};
};
struct PluginStateReferenceScope {
    std::set<std::string> hashes;
    bool hasExternalSnapshot{};
};
struct DirectoryCloser {
    void operator()(DIR* directory) const noexcept {
        if (directory) (void)::closedir(directory);
    }
};

void omitProjectFile(ProjectFileInventory& inventory, std::string_view reason,
                     std::uint64_t amount = 1) {
    if (amount == 0) return;
    auto& count = inventory.omissions[std::string(reason)];
    if (amount > kMaxProjectFiles - count) fail("too many omitted project files");
    count += amount;
}

std::uint64_t countProjectFilesAt(int directory, std::string_view prefix,
                                  ProjectFileInventory& inventory, std::size_t depth = 0) {
    if (depth > 256) fail("project file nesting exceeds the configured limit");
    const int duplicate = ::dup(directory);
    if (duplicate < 0) systemFail("duplicate omitted project file directory");
    DIR* rawEntries = ::fdopendir(duplicate);
    if (!rawEntries) {
        const int error = errno;
        (void)::close(duplicate);
        errno = error;
        systemFail("read omitted project file directory");
    }
    std::unique_ptr<DIR, DirectoryCloser> entries(rawEntries);
    std::uint64_t files = 0;
    for (;;) {
        errno = 0;
        dirent* item = ::readdir(entries.get());
        if (!item) {
            if (errno != 0) systemFail("read omitted project file directory");
            break;
        }
        const std::string leaf(item->d_name);
        if (leaf == "." || leaf == "..") continue;
        const std::string path = std::string(prefix) + "/" + leaf;
        if (path.size() > 4096 || ++inventory.entries > kMaxProjectFiles) {
            fail("too many or overlong omitted project file paths");
        }
        struct stat status{};
        if (::fstatat(directory, leaf.c_str(), &status, AT_SYMLINK_NOFOLLOW) != 0) {
            systemFail("inspect omitted project file");
        }
        if (S_ISLNK(status.st_mode)) fail("project file directories may not contain symbolic links");
        if (S_ISDIR(status.st_mode)) {
            Fd child = openDirectoryAt(directory, leaf.c_str());
            files += countProjectFilesAt(child.get(), path, inventory, depth + 1);
        } else if (S_ISREG(status.st_mode)) {
            if (status.st_nlink > 1) fail("project sidecar files with multiple hard links are unsupported");
            ++files;
        } else {
            fail("project file directories contain an unsupported non-regular entry");
        }
    }
    return files;
}

void collectProjectFilesAt(int directory, std::string_view prefix,
                           ProjectFileInventory& inventory, bool sharing,
                           const PluginStateReferenceScope* stateScope = nullptr,
                           std::size_t depth = 0) {
    if (depth > 256) fail("project file nesting exceeds the configured limit");
    const int duplicate = ::dup(directory);
    if (duplicate < 0) systemFail("duplicate project file directory");
    DIR* rawEntries = ::fdopendir(duplicate);
    if (!rawEntries) {
        const int error = errno;
        (void)::close(duplicate);
        errno = error;
        systemFail("read project file directory");
    }
    std::unique_ptr<DIR, DirectoryCloser> entries(rawEntries);
    for (;;) {
        errno = 0;
        dirent* item = ::readdir(entries.get());
        if (!item) {
            if (errno != 0) systemFail("read project file directory");
            break;
        }
        const std::string leaf(item->d_name);
        if (leaf == "." || leaf == "..") continue;
        const std::string path = std::string(prefix) + "/" + leaf;
        if (!isProjectFilePath(path)) fail("project file path is not safe UTF-8");
        const bool managedState = managedPluginStatePath(path);
        if (++inventory.entries > kMaxProjectFiles) fail("too many project files to package");
        struct stat status{};
        if (::fstatat(directory, leaf.c_str(), &status, AT_SYMLINK_NOFOLLOW) != 0) {
            systemFail("inspect project file");
        }
        if (S_ISLNK(status.st_mode)) fail("project file directories may not contain symbolic links");
        if (S_ISREG(status.st_mode) && status.st_nlink > 1) {
            fail("project sidecar files with multiple hard links are unsupported");
        }
        if (!S_ISDIR(status.st_mode) && !S_ISREG(status.st_mode)) {
            fail("project file directories contain an unsupported non-regular entry");
        }
        if (stateScope && managedState && S_ISREG(status.st_mode) &&
            !stateScope->hashes.contains(
                path.substr(std::string_view("plugin-states/").size()))) {
            continue;
        }
        if (sharing && privateProjectPath(path)) {
            std::uint64_t count = 1;
            if (S_ISDIR(status.st_mode)) {
                Fd child = openDirectoryAt(directory, leaf.c_str());
                count = countProjectFilesAt(child.get(), path, inventory, depth + 1);
            }
            omitProjectFile(inventory, "private-or-credential", count);
            continue;
        }
        if (pluginBinaryPath(path)) {
            if (sharing) {
                std::uint64_t count = 1;
                if (S_ISDIR(status.st_mode)) {
                    Fd child = openDirectoryAt(directory, leaf.c_str());
                    count = countProjectFilesAt(child.get(), path, inventory, depth + 1);
                }
                omitProjectFile(inventory, "plugin-binary", count);
                continue;
            }
            fail("local Save As cannot copy plugin binary files");
        }
        if (S_ISDIR(status.st_mode)) {
            Fd child = openDirectoryAt(directory, leaf.c_str());
            collectProjectFilesAt(child.get(), path, inventory, sharing, stateScope, depth + 1);
            continue;
        }
        if (status.st_size < 0 || static_cast<std::uint64_t>(status.st_size) > kMaxProjectFileBytes) {
            fail("project file exceeds its configured size limit");
        }
        const auto advertised = static_cast<std::uint64_t>(status.st_size);
        if (managedState && advertised > kMaxPluginStateBytes) {
            fail("plugin-state blob exceeds its configured size limit");
        }
        if (inventory.expandedBytes > kMaxProjectFilesExpandedBytes - advertised) {
            fail("project files exceed their configured total size limit");
        }
        inventory.expandedBytes += advertised;
        Fd file(::openat(directory, leaf.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
        if (file.get() < 0) systemFail("open project file");
        struct stat opened{};
        if (::fstat(file.get(), &opened) != 0) systemFail("inspect open project file");
        if (!S_ISREG(opened.st_mode) || opened.st_size != status.st_size || opened.st_nlink > 1) {
            fail("project file changed or is linked while being inspected");
        }
        const bool trustedState = !managedState ||
            (opened.st_uid == ::geteuid() && (opened.st_mode & 0077) == 0);
        static thread_local std::array<unsigned char, 128 * 1024> buffer{};
        Digest digest;
        std::string tail;
        std::uint64_t total = 0;
        bool omitted = false;
        PluginSignatureProbe signatureProbe;
        for (;;) {
            const ssize_t count = ::read(file.get(), buffer.data(), buffer.size());
            if (count < 0 && errno == EINTR) continue;
            if (count < 0) systemFail("read project file");
            if (count == 0) break;
            const auto amount = static_cast<std::size_t>(count);
            if (total > advertised || amount > advertised - total) {
                fail("project file grew beyond its inspected size");
            }
            if (!managedState &&
                signatureProbe.consume(buffer.data(), amount, total, advertised)) {
                if (sharing) {
                    omitProjectFile(inventory, "plugin-binary");
                    omitted = true;
                    break;
                }
                fail("local Save As cannot copy plugin binary files");
            }
            total += static_cast<std::uint64_t>(amount);
            digest.add(buffer.data(), amount);
            if (sharing && !managedState) {
                std::string scan = tail;
                scan.append(reinterpret_cast<const char*>(buffer.data()), amount);
                if (possibleCredentialContent(scan)) {
                    omitProjectFile(inventory, "private-or-credential");
                    omitted = true;
                    break;
                }
                constexpr std::size_t overlap = 64;
                tail.assign(scan.end() - static_cast<std::ptrdiff_t>(std::min(scan.size(), overlap)), scan.end());
            }
        }
        if (omitted) continue;
        if (total != advertised) fail("project file size differs from its inspected size");
        const std::string contentHash = digest.finish();
        inventory.files.push_back(ProjectFileRecord{path, contentHash, total, trustedState});
    }
}

ProjectFileInventory collectProjectFiles(int rootDirectory, bool sharing,
                                         const PluginStateReferenceScope* stateScope = nullptr) {
    ProjectFileInventory inventory;
    static constexpr std::array<std::string_view, 3> roots = {
        "notes", "scripts", "plugin-states"
    };
    for (const auto root : roots) {
        struct stat status{};
        if (::fstatat(rootDirectory, std::string(root).c_str(), &status, AT_SYMLINK_NOFOLLOW) != 0) {
            if (errno == ENOENT) continue;
            systemFail("inspect project file directory");
        }
        if (S_ISLNK(status.st_mode) || !S_ISDIR(status.st_mode)) {
            fail("project content root must be a real directory");
        }
        Fd directory = openDirectoryAt(rootDirectory, std::string(root).c_str());
        if (root == "plugin-states") {
            struct stat opened{};
            if (::fstat(directory.get(), &opened) != 0) systemFail("inspect plugin-state directory");
            if (opened.st_uid != ::geteuid() || (opened.st_mode & 0077) != 0) {
                fail("plugin-states directory is not trusted local storage");
            }
        }
        collectProjectFilesAt(directory.get(), root, inventory, sharing, stateScope);
    }
    std::sort(inventory.files.begin(), inventory.files.end(),
              [](const ProjectFileRecord& a, const ProjectFileRecord& b) { return a.path < b.path; });
    return inventory;
}

void gatherPluginStateHashes(const Project& project, std::set<std::string>& hashes) {
    for (const auto& device : project.devices) {
        if (!device.external || !device.external->stateHash) continue;
        const std::string& hash = *device.external->stateHash;
        if (!isHash(hash) || canonicalHash(hash) != hash) {
            fail("external plugin-state reference is not a lowercase SHA-256 key");
        }
        hashes.insert(hash);
    }
}

void gatherPluginStateReferences(const Project& project, PluginStateReferenceScope& scope) {
    if (snapshotSchemaVersion(project) == 3) scope.hasExternalSnapshot = true;
    gatherPluginStateHashes(project, scope.hashes);
}

std::set<std::string> missingPluginStateHashes(
    const std::set<std::string>& references,
    const std::vector<ProjectFileRecord>& files,
    bool projectFilesIncluded) {
    std::map<std::string, const ProjectFileRecord*, std::less<>> filesByPath;
    if (projectFilesIncluded) {
        for (const auto& file : files) {
            if (managedPluginStatePath(file.path)) filesByPath.emplace(file.path, &file);
        }
    }
    std::set<std::string> missing;
    for (const auto& hash : references) {
        const std::string path = "plugin-states/" + hash;
        const auto found = filesByPath.find(path);
        if (found == filesByPath.end()) {
            missing.insert(hash);
            continue;
        }
        const ProjectFileRecord& file = *found->second;
        if (!file.trustedState) fail("referenced plugin-state blob is not trusted local storage");
        if (file.sha256 != hash || file.size > kMaxPluginStateBytes) {
            fail("referenced plugin-state blob failed SHA-256 or size validation");
        }
    }
    return missing;
}

void filterManagedPluginStateFiles(std::vector<ProjectFileRecord>& files,
                                   const PluginStateReferenceScope& scope) {
    std::erase_if(files, [&](const ProjectFileRecord& file) {
        if (!managedPluginStatePath(file.path)) return false;
        const std::string hash = file.path.substr(std::string_view("plugin-states/").size());
        return !scope.hashes.contains(hash);
    });
}

PluginStateReferenceScope collectCompleteHistoryPluginStateScope(SnapshotReader& reader) {
    const FrozenRepositoryIndex index = reader.freezeIndex();
    std::unordered_map<std::string, const RevisionInfo*> revisions;
    for (const auto& revision : index.revisions) revisions.emplace(revision.id, &revision);
    std::vector<std::string> pending;
    for (const auto& branch : index.branches) pending.push_back(branch.headRevision);
    std::set<std::string> visited;
    PluginStateReferenceScope scope;
    while (!pending.empty()) {
        const std::string id = std::move(pending.back());
        pending.pop_back();
        if (!visited.insert(id).second) continue;
        const auto found = revisions.find(id);
        if (found == revisions.end()) fail("Save As history contains an unavailable revision");
        const RevisionInfo& revision = *found->second;
        gatherPluginStateReferences(reader.loadRevision(id), scope);
        pending.insert(pending.end(), revision.parents.begin(), revision.parents.end());
        if (revision.historyAction != "edit") pending.push_back(revision.historyTarget);
    }
    return scope;
}


Fd openProjectFileAt(int rootDirectory, std::string_view path) {
    if (!isProjectFilePath(path)) fail("unsafe project file path");
    Fd current(::dup(rootDirectory));
    if (current.get() < 0) systemFail("duplicate project root");
    std::size_t start = 0;
    for (;;) {
        const std::size_t slash = path.find('/', start);
        if (slash == std::string_view::npos) {
            const std::string leaf(path.substr(start));
            Fd file(::openat(current.get(), leaf.c_str(),
                             O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
            if (file.get() < 0) systemFail("open project file for pack");
            struct stat status{};
            if (::fstat(file.get(), &status) != 0) systemFail("inspect project file for pack");
            if (!S_ISREG(status.st_mode) || status.st_size < 0 || status.st_nlink > 1) {
                fail("project file is no longer a single-linked regular file");
            }
            return file;
        }
        const std::string component(path.substr(start, slash - start));
        current = openDirectoryAt(current.get(), component.c_str());
        start = slash + 1;
    }
}

class ArchiveWriter {
public:
    explicit ArchiveWriter(int fd) {
        archive_ = archive_write_new();
        if (!archive_) fail("libarchive allocation failed");
        if (archive_write_add_filter_zstd(archive_) != ARCHIVE_OK ||
            archive_write_set_format_pax_restricted(archive_) != ARCHIVE_OK) {
            const std::string error = archive_error_string(archive_) ? archive_error_string(archive_) : "unsupported archive format";
            archive_write_free(archive_);
            archive_ = nullptr;
            throw JournalError("configure .divisipack writer: " + error);
        }
        // Sidecar paths are validated UTF-8; BINARY prevents locale-dependent
        // pathname conversion from changing those exact bytes.
        if (archive_write_set_format_option(archive_, "pax", "hdrcharset", "BINARY") != ARCHIVE_OK) {
            const std::string error = archive_error_string(archive_) ? archive_error_string(archive_) : "unsupported pathname encoding";
            archive_write_free(archive_);
            archive_ = nullptr;
            throw JournalError("configure .divisipack pathname encoding: " + error);
        }
        (void)archive_write_set_filter_option(archive_, "zstd", "compression-level", "3");
        if (archive_write_open_fd(archive_, fd) != ARCHIVE_OK) {
            const std::string error = archive_error_string(archive_) ? archive_error_string(archive_) : "open failed";
            archive_write_free(archive_);
            archive_ = nullptr;
            throw JournalError("open .divisipack writer: " + error);
        }
    }
    ~ArchiveWriter() {
        if (archive_) {
            (void)archive_write_close(archive_);
            archive_write_free(archive_);
        }
    }
    ArchiveWriter(const ArchiveWriter&) = delete;
    ArchiveWriter& operator=(const ArchiveWriter&) = delete;
    void addBytes(std::string_view name, std::string_view bytes) {
        archive_entry* entry = archive_entry_new();
        if (!entry) fail("libarchive entry allocation failed");
        archive_entry_set_pathname(entry, std::string(name).c_str());
        archive_entry_set_filetype(entry, AE_IFREG);
        archive_entry_set_perm(entry, 0600);
        archive_entry_set_uid(entry, 0);
        archive_entry_set_gid(entry, 0);
        archive_entry_set_mtime(entry, 0, 0);
        archive_entry_set_size(entry, static_cast<la_int64_t>(bytes.size()));
        if (archive_write_header(archive_, entry) != ARCHIVE_OK) {
            const std::string error = archive_error_string(archive_) ? archive_error_string(archive_) : "header failed";
            archive_entry_free(entry);
            throw JournalError("write .divisipack header: " + error);
        }
        std::size_t offset = 0;
        while (offset < bytes.size()) {
            const la_ssize_t written = archive_write_data(archive_, bytes.data() + offset, bytes.size() - offset);
            if (written <= 0) {
                const std::string error = archive_error_string(archive_) ? archive_error_string(archive_) : "data failed";
                archive_entry_free(entry);
                throw JournalError("write .divisipack entry: " + error);
            }
            offset += static_cast<std::size_t>(written);
        }
        if (archive_write_finish_entry(archive_) != ARCHIVE_OK) {
            archive_entry_free(entry);
            fail("finish .divisipack entry failed");
        }
        archive_entry_free(entry);
    }
    void addFile(std::string_view name, int directory, const std::string& fileName,
                 const std::string& expectedHash, std::string_view suffix) {
        const std::string safeHash = canonicalHash(expectedHash);
        const std::string actualName = fileName + std::string(suffix);
        Fd input(::openat(directory, actualName.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
        if (input.get() < 0) systemFail("open source pack object");
        struct stat status{};
        if (::fstat(input.get(), &status) != 0) systemFail("inspect source pack object");
        if (!S_ISREG(status.st_mode) || status.st_size < 0 ||
            static_cast<std::uint64_t>(status.st_size) > kMaxProjectFileBytes) {
            fail("source pack object exceeds its configured regular-file limit");
        }
        archive_entry* entry = archive_entry_new();
        if (!entry) fail("libarchive entry allocation failed");
        archive_entry_set_pathname(entry, std::string(name).c_str());
        archive_entry_set_filetype(entry, AE_IFREG);
        archive_entry_set_perm(entry, 0600);
        archive_entry_set_uid(entry, 0);
        archive_entry_set_gid(entry, 0);
        archive_entry_set_mtime(entry, 0, 0);
        archive_entry_set_size(entry, static_cast<la_int64_t>(status.st_size));
        if (archive_write_header(archive_, entry) != ARCHIVE_OK) {
            archive_entry_free(entry);
            fail("write .divisipack object header failed");
        }
        Digest digest;
        std::array<unsigned char, 128 * 1024> buffer{};
        std::uint64_t total = 0;
        for (;;) {
            const ssize_t count = ::read(input.get(), buffer.data(), buffer.size());
            if (count < 0 && errno == EINTR) continue;
            if (count < 0) {
                archive_entry_free(entry);
                systemFail("read source pack object");
            }
            if (count == 0) break;
            const auto amount = static_cast<std::size_t>(count);
            if (amount > kMaxProjectFileBytes - total) {
                archive_entry_free(entry);
                fail("source pack object grew beyond its configured size limit");
            }
            digest.add(buffer.data(), amount);
            total += static_cast<std::uint64_t>(amount);
            la_ssize_t offset = 0;
            while (offset < count) {
                const la_ssize_t written = archive_write_data(archive_, buffer.data() + offset,
                                                               static_cast<std::size_t>(count - offset));
                if (written <= 0) {
                    archive_entry_free(entry);
                    fail("write .divisipack object data failed");
                }
                offset += written;
            }
        }
        if (total != static_cast<std::uint64_t>(status.st_size) || digest.finish() != safeHash) {
            archive_entry_free(entry);
            fail("source object changed or failed SHA-256 verification during pack creation");
        }
        if (archive_write_finish_entry(archive_) != ARCHIVE_OK) {
            archive_entry_free(entry);
            fail("finish .divisipack object failed");
        }
        archive_entry_free(entry);
    }
    void addProjectFile(std::string_view name, int rootDirectory,
                        const ProjectFileRecord& expected) {
        const bool managedState = managedPluginStatePath(expected.path);
        if (!isProjectFilePath(expected.path) || privateProjectPath(expected.path) ||
            pluginBinaryPath(expected.path)) {
            fail("unsafe project file selected for pack");
        }
        Fd input = openProjectFileAt(rootDirectory, expected.path);
        struct stat status{};
        if (::fstat(input.get(), &status) != 0) systemFail("inspect source project file");
        if (status.st_size < 0 || static_cast<std::uint64_t>(status.st_size) != expected.size ||
            expected.size > kMaxProjectFileBytes ||
            (managedState && expected.trustedState &&
             (status.st_uid != ::geteuid() || (status.st_mode & 0077) != 0))) {
            fail("project file changed size or trust before pack creation");
        }
        archive_entry* entry = archive_entry_new();
        if (!entry) fail("libarchive entry allocation failed");
        archive_entry_set_pathname(entry, std::string(name).c_str());
        archive_entry_set_filetype(entry, AE_IFREG);
        archive_entry_set_perm(entry, 0600);
        archive_entry_set_uid(entry, 0);
        archive_entry_set_gid(entry, 0);
        archive_entry_set_mtime(entry, 0, 0);
        archive_entry_set_size(entry, static_cast<la_int64_t>(expected.size));
        if (archive_write_header(archive_, entry) != ARCHIVE_OK) {
            archive_entry_free(entry);
            fail("write .divisipack project file header failed");
        }
        Digest digest;
        std::array<unsigned char, 128 * 1024> buffer{};
        std::uint64_t total = 0;
        for (;;) {
            const ssize_t count = ::read(input.get(), buffer.data(), buffer.size());
            if (count < 0 && errno == EINTR) continue;
            if (count < 0) {
                archive_entry_free(entry);
                systemFail("read source project file");
            }
            if (count == 0) break;
            const auto amount = static_cast<std::size_t>(count);
            if (amount > expected.size - total) {
                archive_entry_free(entry);
                fail("project file grew while creating the pack");
            }
            digest.add(buffer.data(), amount);
            total += static_cast<std::uint64_t>(amount);
            la_ssize_t offset = 0;
            while (offset < count) {
                const la_ssize_t written = archive_write_data(
                    archive_, buffer.data() + offset, static_cast<std::size_t>(count - offset));
                if (written <= 0) {
                    archive_entry_free(entry);
                    fail("write .divisipack project file data failed");
                }
                offset += written;
            }
        }
        const std::string contentHash = digest.finish();
        if (total != expected.size || contentHash != expected.sha256) {
            archive_entry_free(entry);
            fail("project file changed or failed SHA-256 verification during pack creation");
        }
        if (archive_write_finish_entry(archive_) != ARCHIVE_OK) {
            archive_entry_free(entry);
            fail("finish .divisipack project file failed");
        }
        archive_entry_free(entry);
    }
    void close() {
        if (!archive_) return;
        if (archive_write_close(archive_) != ARCHIVE_OK) {
            const std::string error = archive_error_string(archive_) ? archive_error_string(archive_) : "close failed";
            throw JournalError("close .divisipack archive: " + error);
        }
        archive_write_free(archive_);
        archive_ = nullptr;
    }
private:
    archive* archive_{};

};

class ArchiveReader {
public:
    explicit ArchiveReader(int fd) {
        const int duplicate = ::dup(fd);
        if (duplicate < 0) systemFail("duplicate package read descriptor");
        ownedFd_.reset(duplicate);
        archive_ = archive_read_new();
        if (!archive_) fail("libarchive allocation failed");
        if (archive_read_support_filter_zstd(archive_) != ARCHIVE_OK ||
            archive_read_support_format_tar(archive_) != ARCHIVE_OK) {
            archive_read_free(archive_);
            archive_ = nullptr;
            fail("libarchive cannot enable TAR+Zstandard support");
        }
        if (archive_read_open_fd(archive_, ownedFd_.get(), 128 * 1024) != ARCHIVE_OK) {
            const std::string error = archive_error_string(archive_) ? archive_error_string(archive_) : "open failed";
            archive_read_free(archive_);
            archive_ = nullptr;
            throw JournalError("open .divisipack reader: " + error);
        }
    }
    ~ArchiveReader() {
        if (archive_) {
            (void)archive_read_close(archive_);
            archive_read_free(archive_);
            archive_ = nullptr;
        }
        if (ownedFd_.get() >= 0 && ::fcntl(ownedFd_.get(), F_GETFD) < 0 && errno == EBADF) {
            (void)ownedFd_.release();
        }
    }
    ArchiveReader(const ArchiveReader&) = delete;
    ArchiveReader& operator=(const ArchiveReader&) = delete;
    [[nodiscard]] archive* get() const noexcept { return archive_; }
private:
    archive* archive_{};
    Fd ownedFd_;
};

std::string safeMemberName(archive_entry* entry) {
    if (archive_entry_filetype(entry) != AE_IFREG || archive_entry_symlink(entry) || archive_entry_hardlink(entry)) {
        fail(".divisipack contains a non-regular or linked member");
    }
    const char* raw = archive_entry_pathname_utf8(entry);
    if (!raw) raw = archive_entry_pathname(entry);
    if (!raw) fail(".divisipack member has no path");
    const std::string name(raw);
    if (name.empty() || name.front() == '/' || name.find('\\') != std::string::npos ||
        name.find('\0') != std::string::npos || name.ends_with('/')) {
        fail("unsafe .divisipack member path");
    }
    if (name == "manifest.json" || name == "project.json" || name == "snapshot.json") return name;
    if (name.starts_with("objects/") && name.size() == 8 + 64 + 5 && name.ends_with(".json")) {
        (void)canonicalHash(std::string_view(name).substr(8, 64));
        return name;
    }
    if (name.starts_with("project-files/")) {
        const std::string_view path(name.data() + 14, name.size() - 14);
        if (!isProjectFilePath(path)) fail("unsafe .divisipack project file path");
        return name;
    }
    if (name.starts_with("assets/") && name.size() == 7 + 64) {
        (void)canonicalHash(std::string_view(name).substr(7));
        return name;
    }
    fail("unknown or unsafe .divisipack member path");
}

std::string readEntry(archive* reader, std::uint64_t advertised, std::uint64_t limit) {
    if (advertised > limit || advertised > std::numeric_limits<std::size_t>::max()) fail("pack metadata entry exceeds its limit");
    std::string bytes;
    bytes.reserve(static_cast<std::size_t>(advertised));
    std::array<char, 64 * 1024> buffer{};
    for (;;) {
        const la_ssize_t count = archive_read_data(reader, buffer.data(), buffer.size());
        if (count < 0) fail(std::string("read .divisipack member: ") +
                             (archive_error_string(reader) ? archive_error_string(reader) : "archive error"));
        if (count == 0) break;
        const auto amount = static_cast<std::size_t>(count);
        if (amount > advertised - bytes.size() || amount > limit - bytes.size()) {
            fail("pack metadata entry exceeds its declared or configured size limit");
        }
        bytes.append(buffer.data(), amount);
    }
    if (bytes.size() != advertised) fail("pack entry size differs from its header");
    return bytes;
}

void extractHashEntry(archive* reader, int directory, const std::string& name,
                      std::uint64_t advertised, std::uint64_t limit) {
    if (advertised > limit) fail("pack asset/object exceeds its per-entry limit");
    const bool object = name.starts_with("objects/");
    const std::string hash = object ? name.substr(8, 64) : name.substr(7);
    const std::string fileName = hash + (object ? ".json" : "");
    Fd file(::openat(directory, fileName.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600));
    if (file.get() < 0) systemFail("create extracted pack member");
    Digest digest;
    std::array<unsigned char, 128 * 1024> buffer{};
    std::uint64_t total = 0;
    for (;;) {
        const la_ssize_t count = archive_read_data(reader, buffer.data(), buffer.size());
        if (count < 0) fail(std::string("read archive member: ") +
                             (archive_error_string(reader) ? archive_error_string(reader) : "archive error"));
        if (count == 0) break;
        const auto amount = static_cast<std::size_t>(count);
        if (amount > advertised - total || amount > limit - total) {
            fail("archive member exceeds its declared or configured size");
        }
        total += static_cast<std::uint64_t>(amount);
        digest.add(buffer.data(), amount);
        writeAll(file.get(), buffer.data(), amount);
    }
    if (total != advertised || digest.finish() != hash) fail("archive member size or SHA-256 does not match its content address");
    if (::fsync(file.get()) != 0) systemFail("sync extracted pack member");
    file.closeChecked("close extracted pack member");
    syncDirectory(directory);
}

struct ExtractedProjectFile {
    std::string sha256;
    std::uint64_t size{};
};

struct ParsedArchive {
    std::string manifestBytes;
    std::string projectBytes;
    std::string snapshotBytes;
    std::set<std::string> names;
    std::map<std::string, ExtractedProjectFile> projectFiles;
    std::filesystem::path staging;
    Fd objects;
    Fd assets;
    Fd projectFileRoot;
};

void extractProjectFileEntry(archive* reader, int root, const std::string& memberName,
                             std::uint64_t advertised, std::uint64_t limit,
                             std::map<std::string, ExtractedProjectFile>& extracted) {
    if (!memberName.starts_with("project-files/")) fail("invalid project file archive member");
    const std::string relative = memberName.substr(14);
    const bool managedState = managedPluginStatePath(relative);
    if (!isProjectFilePath(relative) || privateProjectPath(relative) || pluginBinaryPath(relative)) {
        fail("archive contains private or executable project content");
    }
    const std::size_t pathDepth = static_cast<std::size_t>(
        std::count(relative.begin(), relative.end(), '/')) - 1;
    if (pathDepth > 256) fail("project file nesting exceeds the configured limit");
    if (advertised > limit || advertised > kMaxProjectFileBytes ||
        (managedState && advertised > kMaxPluginStateBytes)) {
        fail("project file exceeds its configured per-entry size limit");
    }
    Fd directory(::dup(root));
    if (directory.get() < 0) systemFail("duplicate project file staging directory");
    std::size_t start = 0;
    for (;;) {
        const std::size_t slash = relative.find('/', start);
        if (slash == std::string::npos) break;
        const std::string component = relative.substr(start, slash - start);
        directory = makeDirectoryAt(directory.get(), component.c_str());
        start = slash + 1;
    }
    const std::string leaf = relative.substr(start);
    Fd file(::openat(directory.get(), leaf.c_str(),
                     O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600));
    if (file.get() < 0) systemFail("create unpacked project file");
    Digest digest;
    std::array<unsigned char, 128 * 1024> buffer{};
    std::string tail;
    std::uint64_t total = 0;
    PluginSignatureProbe signatureProbe;
    for (;;) {
        const la_ssize_t count = archive_read_data(reader, buffer.data(), buffer.size());
        if (count < 0) fail(std::string("read project file archive member: ") +
                             (archive_error_string(reader) ? archive_error_string(reader) : "archive error"));
        if (count == 0) break;
        const auto amount = static_cast<std::size_t>(count);
        if (amount > advertised - total || amount > limit - total) {
            fail("project file exceeds its declared or configured size");
        }
        if (!managedState &&
            signatureProbe.consume(buffer.data(), amount, total, advertised)) {
            fail("archive contains plugin executable content");
        }
        std::string scan = tail;
        scan.append(reinterpret_cast<const char*>(buffer.data()), amount);
        if (!managedState && possibleCredentialContent(scan)) {
            fail("archive contains private or credential project content");
        }
        constexpr std::size_t overlap = 64;
        tail.assign(scan.end() - static_cast<std::ptrdiff_t>(std::min(scan.size(), overlap)), scan.end());
        total += static_cast<std::uint64_t>(amount);
        digest.add(buffer.data(), amount);
        writeAll(file.get(), buffer.data(), amount);
    }
    if (total != advertised) fail("project file size differs from its archive header");
    if (::fsync(file.get()) != 0) systemFail("sync unpacked project file");
    file.closeChecked("close unpacked project file");
    syncDirectory(directory.get());
    const std::string contentHash = digest.finish();
    const auto [unused, inserted] = extracted.emplace(
        relative, ExtractedProjectFile{contentHash, total});
    (void)unused;
    if (!inserted) fail("duplicate project file archive member");
}

void validateProjectFileEntries(const Manifest& manifest,
                                const std::map<std::string, ExtractedProjectFile>& extracted) {
    if (manifest.projectFiles.size() != extracted.size()) {
        fail("project file archive entries differ from the pack manifest");
    }
    for (const auto& file : manifest.projectFiles) {
        const auto found = extracted.find(file.path);
        if (found == extracted.end() || found->second.size != file.size ||
            found->second.sha256 != file.sha256) {
            fail("project file failed manifest size or SHA-256 verification");
        }
    }
}

void validatePluginStateReferences(
    const Manifest& manifest,
    const std::set<std::string>& references,
    const std::map<std::string, ExtractedProjectFile>& extracted,
    bool hasExternalSnapshot) {
    std::uint64_t declaredMissing = 0;
    for (const auto& omission : manifest.unbundledFiles) {
        if (omission.reason == "missing-plugin-state") declaredMissing = omission.count;
    }
    if (!hasExternalSnapshot && !references.empty()) {
        fail("legacy pack declares plugin-state references without an external snapshot");
    }

    for (const auto& [path, file] : extracted) {
        if (!managedPluginStatePath(path)) continue;
        const std::string hash = path.substr(std::string_view("plugin-states/").size());
        if (!references.contains(hash)) {
            fail("pack contains an unexpected managed plugin-state blob");
        }
        if (file.sha256 != hash || file.size > kMaxPluginStateBytes) {
            fail("managed plugin-state blob failed SHA-256 or size validation");
        }
    }
    std::set<std::string> missing;
    for (const auto& hash : references) {
        if (!extracted.contains("plugin-states/" + hash)) missing.insert(hash);
    }
    if (declaredMissing != missing.size()) {
        fail("pack plugin-state references do not match its declared missing-state diagnostics");
    }
}

void validateEntryNameSet(const Manifest& manifest, const std::set<std::string>& names) {
    std::set<std::string> expected{"manifest.json", "project.json"};
    if (manifest.includeHistory) {
        for (const auto& hash : manifest.objectHashes) expected.insert("objects/" + hash + ".json");
    } else {
        expected.insert("snapshot.json");
    }
    for (const auto& hash : manifest.assetHashes) expected.insert("assets/" + hash);
    for (const auto& file : manifest.projectFiles) expected.insert("project-files/" + file.path);
    if (expected != names) fail("archive members do not match the authenticated pack manifest");
}

void validateManifestGraph(const Manifest& manifest) {
    std::unordered_map<std::string, const RevisionInfo*> revisions;
    for (const auto& revision : manifest.revisions) {
        if (!revisions.emplace(revision.id, &revision).second) fail("duplicate revision in pack manifest");
    }
    std::set<std::string> objects(manifest.objectHashes.begin(), manifest.objectHashes.end());
    for (const auto& revision : manifest.revisions) {
        if (!objects.contains(revision.snapshotHash)) fail("revision snapshot is not listed in pack object closure");
        for (const auto& parent : revision.parents) {
            if (!revisions.contains(parent)) fail("pack omits a revision parent");
        }
        if (revision.historyAction != "edit") {
            const auto target = revisions.find(revision.historyTarget);
            if (target == revisions.end() || target->second->historyAction != "edit") {
                fail("historyTarget in pack does not resolve to an edit revision");
            }
        }
    }
    if (manifest.includeHistory) {
        for (const auto& root : manifest.sourceRevisions) {
            if (!revisions.contains(root)) fail("selected history reference is outside its parent closure");
        }
    }
    if (manifest.includeHistory) {
        std::set<std::string> heads;
        for (const auto& branch : manifest.branches) heads.insert(branch.headRevision);
        const std::set<std::string> roots(manifest.sourceRevisions.begin(), manifest.sourceRevisions.end());
        if (heads != roots) fail("pack branch heads do not match selected source references");
    } else if (manifest.sourceRevisions.size() != 1 ||
               manifest.sourceRevisions.front() != manifest.snapshotSourceRevision) {
        fail("snapshot pack source reference does not match its payload");
    }
    std::unordered_map<std::string, unsigned char> visit;
    const std::function<void(const std::string&)> checkAcyclic = [&](const std::string& id) {
        unsigned char& state = visit[id];
        if (state == 1) fail("revision parent graph contains a cycle");
        if (state == 2) return;
        state = 1;
        for (const auto& parent : revisions.at(id)->parents) checkAcyclic(parent);
        state = 2;
    };
    for (const auto& [id, unused] : revisions) {
        (void)unused;
        checkAcyclic(id);
    }
    std::set<std::string> branchNames;
    for (const auto& branch : manifest.branches) {
        if (!branchNames.insert(branch.name).second) fail("duplicate branch in pack manifest");
        if (!revisions.contains(branch.headRevision)) fail("pack branch head is outside its revision closure");
    }
    if (manifest.includeHistory && !branchNames.contains("main")) fail("history pack has no default main branch");
    if (manifest.includeHistory && manifest.revisions.size() != objects.size()) {
        // Multiple revisions may legitimately reference the same snapshot, but each object must be referenced.
        for (const auto& object : objects) {
            const bool referenced = std::any_of(manifest.revisions.begin(), manifest.revisions.end(),
                [&](const RevisionInfo& revision) { return revision.snapshotHash == object; });
            if (!referenced) fail("pack contains an unreferenced project object");
        }
    }
}

using AssetDependencyKey = std::pair<std::string, std::string>;

struct AssetReferenceUsage {
    std::set<std::string> bundledHashes;
    std::set<std::string> excludedHashes;
    std::set<AssetDependencyKey> unbundledReferences;
};

void accountProjectAssets(const Project& project, const Manifest& manifest,
                         AssetReferenceUsage& usage) {
    const std::set<std::string> bundled(manifest.assetHashes.begin(), manifest.assetHashes.end());
    const std::set<std::string> excluded(manifest.excludedAssetHashes.begin(), manifest.excludedAssetHashes.end());
    std::map<AssetDependencyKey, std::string> declared;
    for (const auto& dependency : manifest.unbundledAssets) {
        if (!declared.emplace(AssetDependencyKey{dependency.assetId, dependency.contentHash},
                              dependency.reason).second) {
            fail("duplicate unbundled asset dependency in pack manifest");
        }
    }
    for (const auto& asset : project.assets) {
        const std::string hash = isHash(asset.contentHash) ? canonicalHash(asset.contentHash) : std::string{};
        if (!hash.empty() && excluded.contains(hash)) {
            const AssetDependencyKey reference{asset.id, hash};
            const auto found = declared.find(reference);
            if (found == declared.end() || found->second != "excluded-reference-only") {
                fail("excluded media hash was not marked reference-only in the pack manifest");
            }
            usage.excludedHashes.insert(hash);
            usage.unbundledReferences.insert(reference);
            continue;
        }
        if (!hash.empty() && bundled.contains(hash)) {
            usage.bundledHashes.insert(hash);
            continue;
        }
        const AssetDependencyKey reference{asset.id, hash};
        const auto found = declared.find(reference);
        if (found == declared.end() || found->second == "excluded-reference-only") {
            fail("project snapshot contains an unlisted or inconsistent media reference");
        }
        usage.unbundledReferences.insert(reference);
    }
}

void finishAssetReferenceCheck(const Manifest& manifest, const AssetReferenceUsage& usage) {
    const std::set<std::string> bundled(manifest.assetHashes.begin(), manifest.assetHashes.end());
    const std::set<std::string> excluded(manifest.excludedAssetHashes.begin(), manifest.excludedAssetHashes.end());
    if (usage.bundledHashes != bundled) fail("pack contains unreferenced or missing managed assets");
    if (usage.excludedHashes != excluded) fail("pack exclusion list does not match selected media references");
    std::set<AssetDependencyKey> declared;
    for (const auto& dependency : manifest.unbundledAssets) {
        declared.emplace(dependency.assetId, dependency.contentHash);
    }
    if (usage.unbundledReferences != declared) fail("pack dependency manifest does not match snapshot references");
}

struct PackSqliteStatement {
    sqlite3* db{};
    sqlite3_stmt* stmt{};
    PackSqliteStatement(sqlite3* database, const char* sql) : db(database) {
        if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
            throw JournalError(std::string("prepare restored journal SQL: ") + sqlite3_errmsg(db));
        }
    }
    ~PackSqliteStatement() { if (stmt) sqlite3_finalize(stmt); }
    void text(int index, std::string_view value) {
        if (value.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()) ||
            sqlite3_bind_text(stmt, index, value.data(), static_cast<int>(value.size()), SQLITE_TRANSIENT) != SQLITE_OK) {
            throw JournalError(std::string("bind restored journal SQL: ") + sqlite3_errmsg(db));
        }
    }
    void integer(int index, std::int64_t value) {
        if (sqlite3_bind_int64(stmt, index, value) != SQLITE_OK) {
            throw JournalError(std::string("bind restored journal SQL: ") + sqlite3_errmsg(db));
        }
    }
    int step() {
        const int status = sqlite3_step(stmt);
        if (status != SQLITE_ROW && status != SQLITE_DONE) {
            throw JournalError(std::string("execute restored journal SQL: ") + sqlite3_errmsg(db));
        }
        return status;
    }
};

void executeSql(sqlite3* db, const char* sql) {
    char* error = nullptr;
    const int status = sqlite3_exec(db, sql, nullptr, nullptr, &error);
    if (status != SQLITE_OK) {
        std::string message = error ? error : sqlite3_errmsg(db);
        sqlite3_free(error);
        throw JournalError("restore journal database: " + message);
    }
}

class PackSqliteTransaction {
public:
    explicit PackSqliteTransaction(sqlite3* db) : db_(db) { executeSql(db_, "BEGIN IMMEDIATE"); }
    ~PackSqliteTransaction() { if (active_) (void)sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr); }
    void commit() { executeSql(db_, "COMMIT"); active_ = false; }
private:
    sqlite3* db_{};
    bool active_{true};
};

std::uint64_t fileSizeAt(int dir, const std::string& name) {
    Fd file(::openat(dir, name.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
    if (file.get() < 0) systemFail("open restored object");
    struct stat status{};
    if (::fstat(file.get(), &status) != 0) systemFail("inspect restored object");
    if (!S_ISREG(status.st_mode) || status.st_size < 0) fail("restored object is not a regular file");
    return static_cast<std::uint64_t>(status.st_size);
}

void writeBytesAt(int directory, const char* name, std::string_view bytes) {
    Fd file(::openat(directory, name, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600));
    if (file.get() < 0) systemFail("create restored repository metadata");
    writeAll(file.get(), reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size());
    if (::fsync(file.get()) != 0) systemFail("sync restored repository metadata");
    file.closeChecked("close restored repository metadata");
    syncDirectory(directory);
}

void linkRestoredFile(int sourceDir, int targetDir, const std::string& name) {
    if (::linkat(sourceDir, name.c_str(), targetDir, name.c_str(), 0) != 0) systemFail("install restored pack object");
    syncDirectory(targetDir);
}
void installProjectFiles(int sourceRoot, int targetRoot,
                         const std::vector<ProjectFileRecord>& files) {
    for (const auto& file : files) {
        if (!isProjectFilePath(file.path)) fail("unsafe project file install path");
        Fd sourceDirectory(::dup(sourceRoot));
        Fd targetDirectory(::dup(targetRoot));
        if (sourceDirectory.get() < 0 || targetDirectory.get() < 0) {
            systemFail("duplicate project file install directory");
        }
        std::size_t start = 0;
        for (;;) {
            const std::size_t slash = file.path.find('/', start);
            if (slash == std::string::npos) break;
            const std::string component = file.path.substr(start, slash - start);
            sourceDirectory = openDirectoryAt(sourceDirectory.get(), component.c_str());
            targetDirectory = makeDirectoryAt(targetDirectory.get(), component.c_str());
            start = slash + 1;
        }
        const std::string leaf = file.path.substr(start);
        if (::linkat(sourceDirectory.get(), leaf.c_str(), targetDirectory.get(), leaf.c_str(), 0) != 0) {
            systemFail("publish unpacked project file");
        }
        syncDirectory(targetDirectory.get());
    }
}
void copyProjectFiles(int sourceRoot, int targetRoot,
                      const std::vector<ProjectFileRecord>& files) {
    for (const auto& file : files) {
        Fd input = openProjectFileAt(sourceRoot, file.path);
        struct stat status{};
        if (::fstat(input.get(), &status) != 0) systemFail("inspect project file for Save As");
        if (!S_ISREG(status.st_mode) || status.st_size < 0 ||
            static_cast<std::uint64_t>(status.st_size) != file.size ||
            file.size > kMaxProjectFileBytes) {
            fail("project file changed size during Save As");
        }
        Fd directory(::dup(targetRoot));
        if (directory.get() < 0) systemFail("duplicate Save As destination directory");
        std::size_t start = 0;
        for (;;) {
            const std::size_t slash = file.path.find('/', start);
            if (slash == std::string::npos) break;
            const std::string component = file.path.substr(start, slash - start);
            directory = makeDirectoryAt(directory.get(), component.c_str());
            start = slash + 1;
        }
        const std::string leaf = file.path.substr(start);
        Fd output(::openat(directory.get(), leaf.c_str(),
                           O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600));
        if (output.get() < 0) systemFail("create Save As project file");
        Digest digest;
        std::array<unsigned char, 128 * 1024> buffer{};
        std::uint64_t total = 0;
        for (;;) {
            const ssize_t count = ::read(input.get(), buffer.data(), buffer.size());
            if (count < 0 && errno == EINTR) continue;
            if (count < 0) systemFail("read project file for Save As");
            if (count == 0) break;
            const auto amount = static_cast<std::size_t>(count);
            if (total > file.size || amount > file.size - total) {
                fail("project file grew during Save As");
            }
            digest.add(buffer.data(), amount);
            total += static_cast<std::uint64_t>(amount);
            writeAll(output.get(), buffer.data(), amount);
        }
        if (total != file.size || digest.finish() != file.sha256) {
            fail("project file changed or failed SHA-256 verification during Save As");
        }
        if (::fsync(output.get()) != 0) systemFail("sync Save As project file");
        output.closeChecked("close Save As project file");
        syncDirectory(directory.get());
    }
}


void createRestoredHistoryDatabase(const std::filesystem::path& root,
                                   const Manifest& manifest,
                                   int objectDirectory, int assetDirectory) {
    sqlite3* db = nullptr;
    const auto databasePath = root / "history.sqlite";
    if (sqlite3_open_v2(databasePath.c_str(), &db,
                        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX | SQLITE_OPEN_NOFOLLOW,
                        nullptr) != SQLITE_OK) {
        const std::string error = db ? sqlite3_errmsg(db) : "could not allocate SQLite handle";
        if (db) sqlite3_close_v2(db);
        throw JournalError("create unpacked history.sqlite: " + error);
    }
    try {
        sqlite3_extended_result_codes(db, 1);
        executeSql(db, "PRAGMA foreign_keys=ON");
        executeSql(db, "PRAGMA synchronous=FULL");
        executeSql(db, "PRAGMA trusted_schema=OFF");
        executeSql(db, journal_detail::kCreateSchemaSql);
        PackSqliteTransaction transaction(db);
        const auto insertMeta = [db](std::string_view key, std::string_view value) {
            PackSqliteStatement query(db, "INSERT INTO repository_meta(key,value) VALUES(?1,?2)");
            query.text(1, key);
            query.text(2, value);
            (void)query.step();
        };
        insertMeta("projectId", manifest.project.projectId);
        insertMeta("defaultBranch", "main");
        insertMeta("schemaVersion", std::to_string(manifest.project.schemaVersion));
        for (const auto& hash : manifest.objectHashes) {
            PackSqliteStatement query(db, "INSERT INTO objects(hash,size_bytes) VALUES(?1,?2)");
            query.text(1, hash);
            query.integer(2, static_cast<std::int64_t>(fileSizeAt(objectDirectory, hash + ".json")));
            (void)query.step();
        }
        for (const auto& hash : manifest.assetHashes) {
            PackSqliteStatement query(db, "INSERT INTO assets(hash,size_bytes) VALUES(?1,?2)");
            query.text(1, hash);
            query.integer(2, static_cast<std::int64_t>(fileSizeAt(assetDirectory, hash)));
            (void)query.step();
        }
        for (const auto& revision : manifest.revisions) {
            PackSqliteStatement query(db,
                "INSERT INTO revisions(revision_id,branch,author,label,snapshot_hash,created_ms) VALUES(?1,?2,?3,?4,?5,?6)");
            query.text(1, revision.id);
            query.text(2, revision.branch);
            query.text(3, revision.author);
            query.text(4, revision.label);
            query.text(5, revision.snapshotHash);
            query.integer(6, revision.createdAtUnixMs);
            (void)query.step();
        }
        for (const auto& revision : manifest.revisions) {
            for (std::size_t i = 0; i < revision.parents.size(); ++i) {
                PackSqliteStatement query(db,
                    "INSERT INTO revision_parents(revision_id,parent_revision_id,ordinal) VALUES(?1,?2,?3)");
                query.text(1, revision.id);
                query.text(2, revision.parents[i]);
                query.integer(3, static_cast<std::int64_t>(i));
                (void)query.step();
            }
            if (revision.historyAction != "edit") {
                PackSqliteStatement query(db,
                    "INSERT INTO revision_history_metadata(revision_id,history_action,history_target) VALUES(?1,?2,?3)");
                query.text(1, revision.id);
                query.text(2, revision.historyAction);
                query.text(3, revision.historyTarget);
                (void)query.step();
            }
        }
        for (const auto& branch : manifest.branches) {
            PackSqliteStatement query(db,
                "INSERT INTO branches(name,head_revision,author,created_ms) VALUES(?1,?2,?3,?4)");
            query.text(1, branch.name);
            query.text(2, branch.headRevision);
            query.text(3, branch.author);
            query.integer(4, branch.createdAtUnixMs);
            (void)query.step();
        }
        transaction.commit();
        if (sqlite3_close(db) != SQLITE_OK) throw JournalError("close restored history.sqlite failed");
        db = nullptr;
    } catch (...) {
        if (db) sqlite3_close_v2(db);
        throw;
    }
    Fd rootFd = openDirectory(root);
    syncDirectory(rootFd.get());
}

int publishDirectoryNoReplace(const std::filesystem::path& source,
                              const std::filesystem::path& destination) {
    return static_cast<int>(::syscall(SYS_renameat2, AT_FDCWD, source.c_str(),
                                      AT_FDCWD, destination.c_str(), RENAME_NOREPLACE));
}

PackReport reportFor(const Manifest& manifest, const std::filesystem::path& artifact) {
    PackReport report;
    report.artifact = artifact;
    report.projectId = manifest.project.projectId;
    report.sourceRevisions = manifest.sourceRevisions;
    report.includedRevisions.reserve(manifest.revisions.size());
    for (const auto& revision : manifest.revisions) report.includedRevisions.push_back(revision.id);
    report.includedAssets = manifest.assetHashes;
    report.unbundledAssets = manifest.unbundledAssets;
    for (const auto& omission : manifest.unbundledFiles) report.unbundledFiles.push_back(omission);
    report.excludedAssetHashes = manifest.excludedAssetHashes;
    report.includesHistory = manifest.includeHistory;
    report.portable = manifest.portable;
    return report;
}

void syncAndCloseWriter(ArchiveWriter& writer, int fd) {
    writer.close();
    if (::fsync(fd) != 0) systemFail("sync completed .divisipack");
}

} // namespace

static PackReport createPackImpl(const std::filesystem::path& repositoryRoot,
                                 const std::filesystem::path& destination,
                                 const PackOptions& options,
                                 const ProjectFileInventory* preScannedProjectFiles) {
    std::set<std::string> excludedHashes;
    for (const auto& value : options.excludedAssetHashes) {
        if (!excludedHashes.insert(canonicalHash(value)).second) {
            fail("duplicate excluded SHA-256 asset hash");
        }
    }
    if (!options.pinnedBranches.empty()) {
        if (!options.includeHistory || options.completeHistory) {
            fail("pinned branch heads require selected history, not completeHistory");
        }
        if (!options.branches.empty()) {
            fail("pinned and dynamically resolved branch selectors cannot be combined");
        }
    }
    const auto output = canonicalParentAndCheckFresh(destination, ".divisipack");
    const auto destinationDirectory = openDirectory(output.parent_path());
    const std::string outputName = output.filename().string();
    const std::string temporaryName = generatedName(".divisi-pack-", ".tmp");
    Fd temp(::openat(destinationDirectory.get(), temporaryName.c_str(),
                     O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600));
    if (temp.get() < 0) systemFail("create temporary .divisipack");
    bool tempPresent = true;
    try {
        auto reader = SnapshotReader::open(repositoryRoot);
        const FrozenRepositoryIndex index = reader.freezeIndex();
        std::unordered_map<std::string, const RevisionInfo*> revisionMap;
        for (const auto& revision : index.revisions) revisionMap.emplace(revision.id, &revision);
        std::unordered_map<std::string, BranchInfo> branchMap;
        for (const auto& branch : index.branches) branchMap.emplace(branch.name, branch);

        std::vector<std::string> roots;
        std::vector<BranchInfo> selectedBranches;
        const bool completeHistory = options.completeHistory;
        const bool includeHistory = options.includeHistory || completeHistory;
        if (completeHistory) {
            for (const auto& branch : index.branches) {
                roots.push_back(branch.headRevision);
                selectedBranches.push_back(branch);
            }
        } else {
            if (options.branches.empty() && options.revisions.empty() && options.pinnedBranches.empty()) {
                const auto main = branchMap.find("main");
                if (main == branchMap.end()) fail("repository has no main branch");
                selectedBranches.push_back(main->second);
                roots.push_back(main->second.headRevision);
            }
            for (const auto& name : options.branches) {
                validateBranch(name);
                const auto found = branchMap.find(name);
                if (found == branchMap.end()) throw JournalError("selected pack branch does not exist: " + name);
                selectedBranches.push_back(found->second);
                roots.push_back(found->second.headRevision);
            }
            std::set<std::string> pinnedNames;
            for (const auto& pin : options.pinnedBranches) {
                validateBranch(pin.name);
                if (!pinnedNames.insert(pin.name).second) fail("duplicate pinned branch name");
                const std::string expectedHead = canonicalHash(pin.headRevision);
                const auto found = branchMap.find(pin.name);
                if (found == branchMap.end()) {
                    throw JournalError("pinned branch no longer exists: " + pin.name);
                }
                if (found->second.headRevision != expectedHead) {
                    throw JournalError("pinned branch head changed since preview: " + pin.name);
                }
                if (!revisionMap.contains(expectedHead)) {
                    throw JournalError("pinned branch revision is unavailable: " + pin.name);
                }
                selectedBranches.push_back(found->second);
                roots.push_back(expectedHead);
            }
            for (const auto& value : options.revisions) {
                const std::string id = canonicalHash(value);
                const auto found = revisionMap.find(id);
                if (found == revisionMap.end()) throw JournalError("selected pack revision does not exist: " + id);
                roots.push_back(id);
            }
        }
        std::sort(roots.begin(), roots.end());
        roots.erase(std::unique(roots.begin(), roots.end()), roots.end());
        if (roots.empty()) fail("pack selection resolves to no revision");
        if (!includeHistory && roots.size() != 1) {
            fail("snapshot-only packs require exactly one selected branch head or revision");
        }
        Fd projectRootDirectory = openDirectory(reader.root());
        if (preScannedProjectFiles && options.includeProjectFiles) {
            fail("pre-scanned project files are only valid when project-file packaging is disabled");
        }
        ProjectFileInventory scannedProjectFiles;
        const ProjectFileInventory* projectFileInventory = preScannedProjectFiles;

        Manifest manifest;
        manifest.project = index.project;
        manifest.includeHistory = includeHistory;
        manifest.completeHistory = completeHistory;
        manifest.portable = !options.allowMissingAssets;
        manifest.sourceRevisions = roots;
        manifest.excludedAssetHashes.assign(excludedHashes.begin(), excludedHashes.end());

        std::set<std::string> objectHashes;
        std::set<std::string> assetHashes;
        std::set<std::string> missingKeys;
        std::set<std::string> excludedReferencedHashes;
        std::vector<Asset> referencedAssets;
        PluginStateReferenceScope pluginStateScope;
        const auto gatherAssets = [&](const Project& project) {
            gatherPluginStateReferences(project, pluginStateScope);
            for (const auto& asset : project.assets) {
                referencedAssets.push_back(asset);
                std::string hash;
                if (!asset.contentHash.empty() && isHash(asset.contentHash)) hash = canonicalHash(asset.contentHash);
                std::string reason;
                if (hash.empty()) {
                    reason = "external-or-unhashed-reference";
                } else if (excludedHashes.contains(hash)) {
                    reason = "excluded-reference-only";
                    excludedReferencedHashes.insert(hash);
                } else {
                    std::uint64_t size = 0;
                    Fd assetDirectory = openDirectory(reader.root() / "assets");
                    if (verifyBlobAt(assetDirectory.get(), hash, "", &size, kMaxProjectFileBytes)) {
                        assetHashes.insert(hash);
                    } else {
                        reason = "missing-or-sha256-mismatch";
                    }
                }
                if (!reason.empty()) {
                    const std::string key = asset.id + ":" + hash;
                    if (missingKeys.insert(key).second) {
                        manifest.unbundledAssets.push_back(PackDependency{asset.id, hash, reason});
                    }
                }
            }
        };

        std::string snapshotBytes;
        if (!includeHistory) {
            const std::string& sourceId = roots.front();
            Project snapshot = reader.loadRevision(sourceId);
            gatherAssets(snapshot);
            for (auto& asset : snapshot.assets) {
                if (!asset.contentHash.empty() && isHash(asset.contentHash) &&
                    assetHashes.contains(canonicalHash(asset.contentHash))) {
                    asset.uri = "assets/" + canonicalHash(asset.contentHash);
                } else {
                    asset.uri.clear();
                }
            }
            snapshotBytes = encodeProject(snapshot);
            manifest.snapshotSourceRevision = sourceId;
            manifest.snapshotHash = ""; // Filled after the canonical snapshot has been encoded.
            manifest.snapshotHash = [&] {
                std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
                unsigned int length = 0;
                if (EVP_Digest(snapshotBytes.data(), snapshotBytes.size(), digest.data(), &length,
                               EVP_sha256(), nullptr) != 1 || length != 32) fail("could not hash pack snapshot");
                static constexpr char hex[] = "0123456789abcdef";
                std::string result;
                result.reserve(64);
                for (unsigned int i = 0; i < length; ++i) {
                    result.push_back(hex[digest[i] >> 4]);
                    result.push_back(hex[digest[i] & 0x0f]);
                }
                return result;
            }();
        } else {
            std::unordered_map<std::string, std::size_t> included;
            std::vector<std::string> pending = roots;
            while (!pending.empty()) {
                const std::string id = std::move(pending.back());
                pending.pop_back();
                if (included.contains(id)) continue;
                const auto found = revisionMap.find(id);
                if (found == revisionMap.end()) fail("selected history has an unavailable parent revision");
                const RevisionInfo& info = *found->second;
                Project project = reader.loadRevision(info.id);
                gatherAssets(project);
                included.emplace(id, manifest.revisions.size());
                manifest.revisions.push_back(info);
                objectHashes.insert(info.snapshotHash);
                for (const auto& parent : info.parents) pending.push_back(parent);
                if (info.historyAction != "edit") pending.push_back(info.historyTarget);
            }
            std::sort(manifest.revisions.begin(), manifest.revisions.end(),
                      [](const RevisionInfo& a, const RevisionInfo& b) { return a.id < b.id; });
            if (selectedBranches.empty()) {
                std::set<std::string> used;
                for (const auto& root : roots) {
                    const auto found = revisionMap.find(root);
                    const auto& info = *found->second;
                    std::string name = info.branch;
                    if (used.contains(name)) name = "rev-" + root.substr(0, 12);
                    validateBranch(name);
                    selectedBranches.push_back(BranchInfo{name, root, info.author, info.createdAtUnixMs});
                    used.insert(name);
                }
            } else {
                std::set<std::string> used;
                for (const auto& branch : selectedBranches) used.insert(branch.name);
                for (const auto& root : roots) {
                    const bool alreadyHead = std::any_of(selectedBranches.begin(), selectedBranches.end(),
                        [&](const BranchInfo& branch) { return branch.headRevision == root; });
                    if (alreadyHead) continue;
                    const auto found = revisionMap.find(root);
                    const auto& info = *found->second;
                    std::string name = info.branch;
                    if (used.contains(name)) name = "rev-" + root.substr(0, 12);
                    validateBranch(name);
                    selectedBranches.push_back(BranchInfo{name, root, info.author, info.createdAtUnixMs});
                    used.insert(name);
                }
            }
            if (std::none_of(selectedBranches.begin(), selectedBranches.end(),
                             [](const BranchInfo& branch) { return branch.name == "main"; })) {
                const auto& source = selectedBranches.front();
                selectedBranches.push_back(BranchInfo{"main", source.headRevision, source.author, source.createdAtUnixMs});
            }
            std::sort(selectedBranches.begin(), selectedBranches.end(),
                      [](const BranchInfo& a, const BranchInfo& b) { return a.name < b.name; });
            manifest.branches = selectedBranches;
            manifest.objectHashes.assign(objectHashes.begin(), objectHashes.end());
        }
        if (!projectFileInventory) {
            // Shared packs always use the share policy, independent of whether
            // sidecars are selected. Restrict opaque state blobs to the chosen
            // snapshot/history before hashing or counting them.
            scannedProjectFiles = collectProjectFiles(
                projectRootDirectory.get(), true, &pluginStateScope);
            projectFileInventory = &scannedProjectFiles;
        }
        std::vector<ProjectFileRecord> scopedProjectFiles = projectFileInventory->files;
        filterManagedPluginStateFiles(scopedProjectFiles, pluginStateScope);
        if (options.includeProjectFiles) {
            manifest.projectFiles = std::move(scopedProjectFiles);
        } else {
            if (!scopedProjectFiles.empty()) {
                manifest.unbundledFiles.push_back(PackFileOmission{
                    "project-files-not-included",
                    static_cast<std::uint64_t>(scopedProjectFiles.size())});
            }
        }
        for (const auto& [reason, count] : projectFileInventory->omissions) {
            manifest.unbundledFiles.push_back(PackFileOmission{reason, count});
        }
        if (!manifest.unbundledFiles.empty()) {
            manifest.portable = false;
            const bool explicitlyExcludedProjectFiles = !options.includeProjectFiles &&
                std::all_of(manifest.unbundledFiles.begin(), manifest.unbundledFiles.end(),
                    [](const PackFileOmission& omission) {
                        return omission.reason == "project-files-not-included" ||
                               omission.reason == "private-or-credential" ||
                               omission.reason == "plugin-binary";
                    });
            if (!options.allowMissingAssets && !explicitlyExcludedProjectFiles) {
                fail("project files will be omitted; explicit non-portable consent is required");
            }
        }
        for (const auto& hash : excludedHashes) {
            if (!excludedReferencedHashes.contains(hash)) {
                fail("excluded asset hash is not referenced by the selected snapshot or history");
            }
        }
        manifest.assetHashes.assign(assetHashes.begin(), assetHashes.end());
        const auto missingPluginStates = missingPluginStateHashes(
            pluginStateScope.hashes, manifest.projectFiles, options.includeProjectFiles);
        if (!missingPluginStates.empty()) {
            manifest.unbundledFiles.push_back(PackFileOmission{
                "missing-plugin-state", static_cast<std::uint64_t>(missingPluginStates.size())});
            manifest.portable = false;
            if (!options.allowMissingAssets) {
                fail("pack selection references missing plugin-state blobs");
            }
        }
        std::erase_if(manifest.unbundledAssets, [&](const PackDependency& dependency) {
            return !dependency.contentHash.empty() &&
                   assetHashes.contains(dependency.contentHash);
        });
        if (!manifest.unbundledAssets.empty()) {
            manifest.portable = false;
            if (!options.allowMissingAssets) {
                fail("pack selection references missing, corrupt, external, or reference-only assets");
            }
        }
        if (options.allowMissingAssets) manifest.portable = false;
        Project assetReferenceProject;
        assetReferenceProject.assets = referencedAssets;
        AssetReferenceUsage assetUsage;
        accountProjectAssets(assetReferenceProject, manifest, assetUsage);
        finishAssetReferenceCheck(manifest, assetUsage);
        validateManifestGraph(manifest);
        const std::string manifestBytes = manifestJson(manifest).dump() + "\n";
        if (manifestBytes.size() > kMaxManifestBytes) fail("pack manifest exceeds its configured size limit");
        const std::string projectBytes = projectMetadataJson(manifest.project).dump(2) + "\n";
        Fd objectDirectory;
        if (includeHistory) objectDirectory = openDirectory(reader.root() / "objects");
        Fd assetDirectory = openDirectory(reader.root() / "assets");
        std::uint64_t expandedBytes = 0;
        std::size_t entryCount = 0;
        const auto accountEntry = [&](std::uint64_t size) {
            if (size > kMaxProjectFileBytes ||
                expandedBytes > kMaxPackExpandedBytes - size ||
                ++entryCount > kMaxPackEntries) {
                fail("pack contents exceed configured entry or expansion limits");
            }
            expandedBytes += size;
        };
        accountEntry(static_cast<std::uint64_t>(manifestBytes.size()));
        accountEntry(static_cast<std::uint64_t>(projectBytes.size()));
        if (!includeHistory) {
            if (snapshotBytes.size() > kMaxSnapshotBytes) fail("pack snapshot exceeds its configured size limit");
            accountEntry(static_cast<std::uint64_t>(snapshotBytes.size()));
        } else {
            for (const auto& hash : manifest.objectHashes) {
                accountEntry(fileSizeAt(objectDirectory.get(), hash + ".json"));
            }
        }
        for (const auto& hash : manifest.assetHashes) {
            accountEntry(fileSizeAt(assetDirectory.get(), hash));
        }
        for (const auto& file : manifest.projectFiles) accountEntry(file.size);

        ArchiveWriter archive(temp.get());
        archive.addBytes("manifest.json", manifestBytes);
        archive.addBytes("project.json", projectBytes);
        if (!includeHistory) {
            archive.addBytes("snapshot.json", snapshotBytes);
        } else {
            for (const auto& hash : manifest.objectHashes) {
                archive.addFile("objects/" + hash + ".json", objectDirectory.get(), hash, hash, ".json");
            }
        }
        for (const auto& hash : manifest.assetHashes) {
            archive.addFile("assets/" + hash, assetDirectory.get(), hash, hash, "");
        }
        for (const auto& file : manifest.projectFiles) {
            archive.addProjectFile("project-files/" + file.path, projectRootDirectory.get(), file);
        }
        syncAndCloseWriter(archive, temp.get());
        struct stat archiveStatus{};
        if (::fstat(temp.get(), &archiveStatus) != 0) systemFail("inspect completed .divisipack");
        if (archiveStatus.st_size < 0 ||
            static_cast<std::uint64_t>(archiveStatus.st_size) > kMaxPackArchiveBytes) {
            fail(".divisipack exceeds the configured archive-size limit");
        }
        if (::linkat(destinationDirectory.get(), temporaryName.c_str(),
                     destinationDirectory.get(), outputName.c_str(), 0) != 0) {
            if (errno == EEXIST) fail("pack destination already exists");
            systemFail("publish .divisipack");
        }
        if (::unlinkat(destinationDirectory.get(), temporaryName.c_str(), 0) != 0) systemFail("remove temporary .divisipack");
        tempPresent = false;
        syncDirectory(destinationDirectory.get());
        return reportFor(manifest, output);
    } catch (...) {
        if (tempPresent) (void)::unlinkat(destinationDirectory.get(), temporaryName.c_str(), 0);
        throw;
    }
}
PackReport createPack(const std::filesystem::path& repositoryRoot,
                      const std::filesystem::path& destination,
                      const PackOptions& options) {
    return createPackImpl(repositoryRoot, destination, options, nullptr);
}


PackReport unpackPack(const std::filesystem::path& packFile,
                      const std::filesystem::path& destination,
                      const UnpackOptions& options) {
    const auto inputPath = checkedPackInput(packFile);
    const auto output = canonicalParentAndCheckFresh(destination, ".divisi");
    Fd input(::open(inputPath.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
    if (input.get() < 0) systemFail("open .divisipack input");
    struct stat inputStatus{};
    if (::fstat(input.get(), &inputStatus) != 0) systemFail("inspect .divisipack input");
    if (!S_ISREG(inputStatus.st_mode) || inputStatus.st_size < 0 ||
        static_cast<std::uint64_t>(inputStatus.st_size) > options.limits.maxArchiveBytes) {
        fail(".divisipack exceeds the configured archive-size limit");
    }
    const auto stagingPath = createStagingDirectory(output.parent_path(), output.filename().string());
    StagingCleanup cleanup(stagingPath);
    Fd stagingFd = openDirectory(stagingPath);
    Fd objectStage = makeDirectoryAt(stagingFd.get(), "objects");
    Fd assetStage = makeDirectoryAt(stagingFd.get(), "assets");
    Fd projectFileStage = makeDirectoryAt(stagingFd.get(), "project-files");
    ParsedArchive parsed;
    parsed.staging = stagingPath;
    parsed.objects = std::move(objectStage);
    parsed.assets = std::move(assetStage);
    parsed.projectFileRoot = std::move(projectFileStage);
    ArchiveReader archive(input.get());
    bool formatChecked = false;
    std::uint64_t expanded = 0;
    std::size_t entries = 0;
    archive_entry* entry = nullptr;
    for (;;) {
        const int status = archive_read_next_header(archive.get(), &entry);
        if (status == ARCHIVE_EOF) break;
        if (status != ARCHIVE_OK) {
            throw JournalError(std::string("read .divisipack header: ") +
                               (archive_error_string(archive.get()) ? archive_error_string(archive.get()) : "archive error"));
        }
        if (!formatChecked) {
            const int format = archive_format(archive.get()) & ARCHIVE_FORMAT_BASE_MASK;
            if (format != ARCHIVE_FORMAT_TAR || archive_filter_code(archive.get(), 0) != ARCHIVE_FILTER_ZSTD) {
                fail("unknown .divisipack compression or archive format");
            }
            formatChecked = true;
        }
        if (++entries > options.limits.maxEntries) fail(".divisipack has too many members");
        const la_int64_t fileSize = archive_entry_size(entry);
        if (fileSize < 0) fail(".divisipack member has an unknown size");
        const auto advertised = static_cast<std::uint64_t>(fileSize);
        if (advertised > options.limits.maxEntryBytes ||
            advertised > options.limits.maxExpandedBytes ||
            expanded > options.limits.maxExpandedBytes - advertised) {
            fail(".divisipack exceeds configured expansion limits");
        }
        expanded += advertised;
        const std::string name = safeMemberName(entry);
        if (!parsed.names.insert(name).second) fail("duplicate .divisipack member");
        if (name == "manifest.json") {
            parsed.manifestBytes = readEntry(archive.get(), advertised, kMaxManifestBytes);
        } else if (name == "project.json") {
            parsed.projectBytes = readEntry(archive.get(), advertised, 1024 * 1024);
        } else if (name == "snapshot.json") {
            parsed.snapshotBytes = readEntry(archive.get(), advertised, kMaxSnapshotBytes);
        } else if (name.starts_with("objects/")) {
            extractHashEntry(archive.get(), parsed.objects.get(), name, advertised, options.limits.maxEntryBytes);
        } else if (name.starts_with("assets/")) {
            extractHashEntry(archive.get(), parsed.assets.get(), name, advertised, options.limits.maxEntryBytes);
        } else if (name.starts_with("project-files/")) {
            extractProjectFileEntry(archive.get(), parsed.projectFileRoot.get(), name,
                                    advertised, options.limits.maxEntryBytes, parsed.projectFiles);
        }
    }
    if (!formatChecked || parsed.manifestBytes.empty() || parsed.projectBytes.empty()) fail(".divisipack is missing required metadata");
    const Manifest manifest = parseManifest(parsed.manifestBytes);
    validateEntryNameSet(manifest, parsed.names);
    validateProjectFileEntries(manifest, parsed.projectFiles);
    validateManifestGraph(manifest);
    const ProjectMetadata projectMetadata = parseProjectMetadataJson(parsed.projectBytes);
    if (projectMetadata.projectId != manifest.project.projectId || projectMetadata.name != manifest.project.name ||
        projectMetadata.schemaVersion != manifest.project.schemaVersion || projectMetadata.defaultBranch != "main") {
        fail("project.json and pack manifest metadata disagree");
    }
    if ((!manifest.portable || !manifest.unbundledAssets.empty() ||
         !manifest.unbundledFiles.empty()) && !options.allowMissingAssets) {
        fail("non-portable pack requires explicit allowMissingAssets");
    }
    AssetReferenceUsage assetUsage;
    PluginStateReferenceScope pluginStateScope;
    for (const auto& hash : manifest.assetHashes) {
        if (!verifyBlobAt(parsed.assets.get(), hash, "", nullptr, options.limits.maxEntryBytes)) {
            fail("pack asset failed SHA-256 verification");
        }
    }
    if (manifest.includeHistory) {
        for (const auto& hash : manifest.objectHashes) {
            std::string snapshotBytes;
            if (!verifyBlobAt(parsed.objects.get(), hash, ".json", nullptr,
                              options.limits.maxEntryBytes, &snapshotBytes)) {
                fail("pack snapshot failed SHA-256 verification");
            }
            try {
                const Project snapshot = decodeProjectSnapshot(snapshotBytes);
                const auto automationValidation = validate_catalog_automation(snapshot);
                if (!automationValidation.empty())
                    fail("pack snapshot contains invalid automation: " +
                         automationValidation.front().message);
            } catch (const JournalError&) {
                throw;
            } catch (const std::exception& error) {
                throw JournalError("invalid snapshot in pack history: " +
                                   std::string(error.what()));
            }
        }
    } else {
        if (parsed.snapshotBytes.empty()) fail("snapshot-only pack has no snapshot payload");
        Digest digest;
        digest.add(parsed.snapshotBytes.data(), parsed.snapshotBytes.size());
        if (digest.finish() != manifest.snapshotHash) fail("snapshot payload failed SHA-256 verification");
        try {
            Project snapshot = decodeProject(parsed.snapshotBytes);
            const auto validation = validate(snapshot);
            const auto automationValidation = validate_catalog_automation(snapshot);
            if (!validation.ok() || !automationValidation.empty() ||
                snapshot.id != manifest.project.projectId ||
                snapshot.schemaVersion != manifest.project.schemaVersion) {
                fail("snapshot-only project does not match pack metadata");
            }
            gatherPluginStateReferences(snapshot, pluginStateScope);
            accountProjectAssets(snapshot, manifest, assetUsage);
        } catch (const JournalError&) {
            throw;
        } catch (const std::exception& error) {
            throw JournalError("invalid snapshot-only payload: " + std::string(error.what()));
        }
        finishAssetReferenceCheck(manifest, assetUsage);
    }

    const auto repoRoot = stagingPath / "restored.divisi";
    PackReport report = reportFor(manifest, output);
    if (options.allowMissingAssets) report.portable = false;
    if (!manifest.includeHistory) {
        Project snapshot;
        try {
            snapshot = decodeProject(parsed.snapshotBytes);
        } catch (const std::exception& error) {
            throw JournalError("invalid snapshot-only payload: " + std::string(error.what()));
        }
        for (auto& asset : snapshot.assets) {
            if (!asset.contentHash.empty() && isHash(asset.contentHash) &&
                std::binary_search(manifest.assetHashes.begin(), manifest.assetHashes.end(), canonicalHash(asset.contentHash))) {
                asset.uri = "assets/" + canonicalHash(asset.contentHash);
            } else {
                asset.uri.clear();
            }
        }
        auto repository = Repository::create(repoRoot, std::move(snapshot), "Divisi package import", "Imported snapshot");
        for (const auto& hash : manifest.assetHashes) {
            const auto copied = repository.importAsset(stagingPath / "assets" / hash);
            if (copied.sha256 != hash) fail("asset hash changed while importing snapshot pack");
        }
        const auto newHead = repository.head().headRevision;
        repository.close();
        report.includedRevisions = {newHead};
    } else {
        if (::mkdir(repoRoot.c_str(), 0700) != 0) systemFail("create restored repository root");
        Fd rootFd = openDirectory(repoRoot);
        Fd objects = makeDirectoryAt(rootFd.get(), "objects");
        Fd assets = makeDirectoryAt(rootFd.get(), "assets");
        (void)makeDirectoryAt(rootFd.get(), "plugin-states");
        (void)makeDirectoryAt(rootFd.get(), "notes");
        (void)makeDirectoryAt(rootFd.get(), "scripts");
        (void)makeDirectoryAt(rootFd.get(), "cache");
        (void)makeDirectoryAt(rootFd.get(), "exports");
        for (const auto& hash : manifest.objectHashes) linkRestoredFile(parsed.objects.get(), objects.get(), hash + ".json");
        for (const auto& hash : manifest.assetHashes) linkRestoredFile(parsed.assets.get(), assets.get(), hash);
        writeBytesAt(rootFd.get(), "project.json", parsed.projectBytes);
        {
            Fd lock(::openat(rootFd.get(), ".writer.lock", O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600));
            if (lock.get() < 0) systemFail("create restored repository writer lock");
            if (::fsync(lock.get()) != 0) systemFail("sync restored repository writer lock");
        }
        syncDirectory(rootFd.get());
        createRestoredHistoryDatabase(repoRoot, manifest, objects.get(), assets.get());
        syncDirectory(rootFd.get());
        {
            auto verified = SnapshotReader::open(repoRoot);
            const auto frozen = verified.freezeIndex();
            if (frozen.revisions.size() != manifest.revisions.size() || frozen.branches.size() != manifest.branches.size()) {
                fail("restored repository index differs from pack manifest");
            }
            for (const auto& revision : manifest.revisions) {
                const auto restored = verified.revision(revision.id);
                if (restored.historyAction != revision.historyAction || restored.historyTarget != revision.historyTarget ||
                    restored.parents != revision.parents || restored.snapshotHash != revision.snapshotHash) {
                    fail("restored revision metadata differs from pack manifest");
                }
                Project revisionProject = verified.loadRevision(revision.id);
                accountProjectAssets(revisionProject, manifest, assetUsage);
                gatherPluginStateReferences(revisionProject, pluginStateScope);
            }
        }
            finishAssetReferenceCheck(manifest, assetUsage);
        {
            auto writable = Repository::open(repoRoot);
            if (writable.branches().size() != manifest.branches.size()) fail("restored writer branch index differs");
            writable.close();
        }
    }
    validatePluginStateReferences(manifest, pluginStateScope.hashes,
                                  parsed.projectFiles, pluginStateScope.hasExternalSnapshot);
    if (!manifest.projectFiles.empty()) {
        Fd restoredRoot = openDirectory(repoRoot);
        installProjectFiles(parsed.projectFileRoot.get(), restoredRoot.get(), manifest.projectFiles);
        syncDirectory(restoredRoot.get());
    }
    Fd destinationParent = openDirectory(output.parent_path());
    if (publishDirectoryNoReplace(repoRoot, output) != 0) {
        if (errno == EEXIST) fail("unpack destination already exists");
        systemFail("atomically publish unpacked repository");
    }
    syncDirectory(destinationParent.get());
    return report;
}

void cloneRepository(const std::filesystem::path& sourceRoot,
                     const std::filesystem::path& freshDestination) {
    const auto output = canonicalParentAndCheckFresh(freshDestination, ".divisi");
    const auto parent = output.parent_path();
    const std::string tempName = generatedName(".divisi-clone-", ".divisipack");
    const auto tempPack = parent / tempName;
    const auto staging = canonicalParentAndCheckFresh(
        parent / generatedName(".divisi-clone-stage-", ".divisi"), ".divisi");
    StagingCleanup stagingCleanup(staging);
    try {
        Fd sourceDirectory = openDirectory(sourceRoot);
        PluginStateReferenceScope stateScope;
        {
            auto reader = SnapshotReader::open(sourceRoot);
            stateScope = collectCompleteHistoryPluginStateScope(reader);
        }
        ProjectFileInventory sidecars =
            collectProjectFiles(sourceDirectory.get(), false, &stateScope);
        (void)missingPluginStateHashes(stateScope.hashes, sidecars.files, true);
        filterManagedPluginStateFiles(sidecars.files, stateScope);
        PackOptions options;
        options.completeHistory = true;
        options.allowMissingAssets = true; // Preserve unresolved state references without manufacturing blobs.
        options.includeProjectFiles = false;
        const PackReport stagingPack =
            createPackImpl(sourceRoot, tempPack, options, &sidecars);
        if (!stagingPack.unbundledAssets.empty() || !stagingPack.excludedAssetHashes.empty()) {
            fail("Save As cannot omit missing or reference-only managed media");
        }
        std::uint64_t omittedProjectFiles = 0;
        for (const auto& omission : stagingPack.unbundledFiles) {
            if (omission.reason == "project-files-not-included") {
                omittedProjectFiles += omission.count;
            } else if (omission.reason != "missing-plugin-state") {
                fail("Save As staging pack has an unexpected project file omission");
            }
        }
        if (omittedProjectFiles != sidecars.files.size()) {
            fail("Save As staging pack did not account for every project sidecar");
        }
        UnpackOptions localUnpackOptions;
        localUnpackOptions.allowMissingAssets = true; // Checked sidecars are copied after history validation.
        (void)unpackPack(tempPack, staging, localUnpackOptions);

        Fd stagingDirectory = openDirectory(staging);
        copyProjectFiles(sourceDirectory.get(), stagingDirectory.get(), sidecars.files);
        syncDirectory(stagingDirectory.get());

        if (::unlink(tempPack.c_str()) != 0) systemFail("remove temporary complete-history pack");
        Fd parentFd = openDirectory(parent);
        if (publishDirectoryNoReplace(staging, output) != 0) {
            if (errno == EEXIST) fail("Save As destination already exists");
            systemFail("atomically publish Save As repository");
        }
        stagingCleanup.keep();
        syncDirectory(parentFd.get());
    } catch (...) {
        (void)::unlink(tempPack.c_str());
        throw;
    }
}

} // namespace divisi
