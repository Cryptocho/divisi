#include <divisi/pack.hpp>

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
#include <cstring>
#include <fstream>
#include <limits>
#include <map>
#include <functional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <type_traits>

namespace divisi {
namespace {

using Json = nlohmann::json;
constexpr std::uint32_t kPackFormatVersion = 1;
constexpr std::size_t kMaxManifestBytes = 16 * 1024 * 1024;
constexpr std::uint64_t kMaxSnapshotBytes = 128ULL * 1024 * 1024;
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
                  std::uint64_t* sizeOut = nullptr) {
    try {
        const std::string safeHash = canonicalHash(hash);
        const std::string filename = safeHash + std::string(suffix);
        Fd file(::openat(directory, filename.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
        if (file.get() < 0) return false;
        struct stat status{};
        if (::fstat(file.get(), &status) != 0 || !S_ISREG(status.st_mode) || status.st_size < 0) return false;
        Digest digest;
        std::array<unsigned char, 128 * 1024> buffer{};
        std::uint64_t total = 0;
        for (;;) {
            const ssize_t count = ::read(file.get(), buffer.data(), buffer.size());
            if (count < 0 && errno == EINTR) continue;
            if (count < 0) return false;
            if (count == 0) break;
            digest.add(buffer.data(), static_cast<std::size_t>(count));
            total += static_cast<std::uint64_t>(count);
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
};

Json manifestJson(const Manifest& manifest) {
    Json branches = Json::array();
    Json revisions = Json::array();
    Json dependencies = Json::array();
    for (const auto& value : manifest.branches) branches.push_back(branchJson(value));
    for (const auto& value : manifest.revisions) revisions.push_back(revisionJson(value));
    for (const auto& value : manifest.unbundledAssets) dependencies.push_back(dependencyJson(value));
    return Json{{"asset_hashes", manifest.assetHashes}, {"branches", std::move(branches)},
                {"complete_history", manifest.completeHistory}, {"excluded_asset_hashes", manifest.excludedAssetHashes},
                {"format", "divisipack"}, {"format_version", kPackFormatVersion},
                {"include_history", manifest.includeHistory}, {"object_hashes", manifest.objectHashes},
                {"portable", manifest.portable}, {"project", projectMetadataJson(manifest.project)},
                {"revisions", std::move(revisions)}, {"snapshot_hash", manifest.snapshotHash},
                {"snapshot_source_revision", manifest.snapshotSourceRevision},
                {"source_revisions", manifest.sourceRevisions}, {"unbundled_assets", std::move(dependencies)}};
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
        if (manifest.portable && (!manifest.unbundledAssets.empty() || !manifest.excludedAssetHashes.empty())) {
            fail("portable pack declares omitted assets");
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
        if (!S_ISREG(status.st_mode) || status.st_size < 0) fail("source pack object is not a regular file");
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
    const char* raw = archive_entry_pathname(entry);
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
        if (bytes.size() > limit - static_cast<std::size_t>(count)) fail("pack metadata entry exceeds its limit");
        bytes.append(buffer.data(), static_cast<std::size_t>(count));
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
        total += static_cast<std::uint64_t>(amount);
        if (total > advertised || total > limit) fail("archive member exceeds its declared or configured size");
        digest.add(buffer.data(), amount);
        writeAll(file.get(), buffer.data(), amount);
    }
    if (total != advertised || digest.finish() != hash) fail("archive member size or SHA-256 does not match its content address");
    if (::fsync(file.get()) != 0) systemFail("sync extracted pack member");
    file.closeChecked("close extracted pack member");
    syncDirectory(directory);
}

struct ParsedArchive {
    std::string manifestBytes;
    std::string projectBytes;
    std::string snapshotBytes;
    std::set<std::string> names;
    std::filesystem::path staging;
    Fd objects;
    Fd assets;
};

void validateEntryNameSet(const Manifest& manifest, const std::set<std::string>& names) {
    std::set<std::string> expected{"manifest.json", "project.json"};
    if (manifest.includeHistory) {
        for (const auto& hash : manifest.objectHashes) expected.insert("objects/" + hash + ".json");
    } else {
        expected.insert("snapshot.json");
    }
    for (const auto& hash : manifest.assetHashes) expected.insert("assets/" + hash);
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

PackReport createPack(const std::filesystem::path& repositoryRoot,
                      const std::filesystem::path& destination,
                      const PackOptions& options) {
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
        const auto gatherAssets = [&](const Project& project) {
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
                    if (verifyBlobAt(assetDirectory.get(), hash, "", &size)) {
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
        for (const auto& hash : excludedHashes) {
            if (!excludedReferencedHashes.contains(hash)) {
                fail("excluded asset hash is not referenced by the selected snapshot or history");
            }
        }
        manifest.assetHashes.assign(assetHashes.begin(), assetHashes.end());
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
        const std::string projectBytes = projectMetadataJson(manifest.project).dump(2) + "\n";
        ArchiveWriter archive(temp.get());
        archive.addBytes("manifest.json", manifestBytes);
        archive.addBytes("project.json", projectBytes);
        if (!includeHistory) {
            archive.addBytes("snapshot.json", snapshotBytes);
        } else {
            Fd objectDirectory = openDirectory(reader.root() / "objects");
            for (const auto& hash : manifest.objectHashes) {
                archive.addFile("objects/" + hash + ".json", objectDirectory.get(), hash, hash, ".json");
            }
        }
        Fd assetDirectory = openDirectory(reader.root() / "assets");
        for (const auto& hash : manifest.assetHashes) {
            archive.addFile("assets/" + hash, assetDirectory.get(), hash, hash, "");
        }
        syncAndCloseWriter(archive, temp.get());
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
    ArchiveReader archive(input.get());
    ParsedArchive parsed;
    parsed.staging = stagingPath;
    parsed.objects = std::move(objectStage);
    parsed.assets = std::move(assetStage);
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
        }
    }
    if (!formatChecked || parsed.manifestBytes.empty() || parsed.projectBytes.empty()) fail(".divisipack is missing required metadata");
    const Manifest manifest = parseManifest(parsed.manifestBytes);
    validateEntryNameSet(manifest, parsed.names);
    validateManifestGraph(manifest);
    const ProjectMetadata projectMetadata = parseProjectMetadataJson(parsed.projectBytes);
    if (projectMetadata.projectId != manifest.project.projectId || projectMetadata.name != manifest.project.name ||
        projectMetadata.schemaVersion != manifest.project.schemaVersion || projectMetadata.defaultBranch != "main") {
        fail("project.json and pack manifest metadata disagree");
    }
    if ((!manifest.portable || !manifest.unbundledAssets.empty()) && !options.allowMissingAssets) {
        fail("non-portable pack requires explicit allowMissingAssets");
    }
    AssetReferenceUsage assetUsage;
    for (const auto& hash : manifest.assetHashes) {
        if (!verifyBlobAt(parsed.assets.get(), hash, "")) fail("pack asset failed SHA-256 verification");
    }
    if (manifest.includeHistory) {
        for (const auto& hash : manifest.objectHashes) {
            if (!verifyBlobAt(parsed.objects.get(), hash, ".json")) fail("pack snapshot failed SHA-256 verification");
        }
    } else {
        if (parsed.snapshotBytes.empty()) fail("snapshot-only pack has no snapshot payload");
        Digest digest;
        digest.add(parsed.snapshotBytes.data(), parsed.snapshotBytes.size());
        if (digest.finish() != manifest.snapshotHash) fail("snapshot payload failed SHA-256 verification");
        try {
            Project snapshot = decodeProject(parsed.snapshotBytes);
            const auto validation = validate(snapshot);
            if (!validation.ok() || snapshot.id != manifest.project.projectId ||
                snapshot.schemaVersion != manifest.project.schemaVersion) {
                fail("snapshot-only project does not match pack metadata");
            }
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
            }
        }
            finishAssetReferenceCheck(manifest, assetUsage);
        {
            auto writable = Repository::open(repoRoot);
            if (writable.branches().size() != manifest.branches.size()) fail("restored writer branch index differs");
            writable.close();
        }
        report.includedRevisions = manifest.sourceRevisions;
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
    try {
        PackOptions options;
        options.completeHistory = true;
        (void)createPack(sourceRoot, tempPack, options);
        (void)unpackPack(tempPack, output, UnpackOptions{});
        if (::unlink(tempPack.c_str()) != 0) systemFail("remove temporary complete-history pack");
        Fd parentFd = openDirectory(parent);
        syncDirectory(parentFd.get());
    } catch (...) {
        (void)::unlink(tempPack.c_str());
        throw;
    }
}

} // namespace divisi
