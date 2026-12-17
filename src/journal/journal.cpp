#include <divisi/journal.hpp>
#include <divisi/catalog.hpp>
#include "journal_schema.hpp"

#include <nlohmann/json.hpp>
#include <openssl/evp.h>
#include <sqlite3.h>

#include <sys/file.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <limits>
#include <thread>
#include <utility>
#include <unordered_map>

namespace divisi {
namespace {

constexpr std::uint32_t kFormatVersion = 1;
constexpr int kApplicationId = 0x44495649; // "DIVI"
constexpr int kDatabaseVersion = 1;
constexpr std::size_t kMaximumSnapshotBytes = 64U * 1024U * 1024U;

constexpr std::size_t kMaximumPluginStateBytes = 64U * 1024U * 1024U;
std::atomic<std::uint64_t> gTemporaryFileSequence{0};

[[noreturn]] void systemFailure(std::string_view operation) {
    throw JournalError(std::string(operation) + ": " + std::strerror(errno));
}

class FileDescriptor {
public:
    explicit FileDescriptor(int fd = -1) noexcept : fd_(fd) {}
    FileDescriptor(const FileDescriptor&) = delete;
    FileDescriptor& operator=(const FileDescriptor&) = delete;
    FileDescriptor(FileDescriptor&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
    FileDescriptor& operator=(FileDescriptor&& other) noexcept {
        if (this != &other) {
            reset();
            fd_ = std::exchange(other.fd_, -1);
        }
        return *this;
    }
    ~FileDescriptor() { reset(); }
    [[nodiscard]] int get() const noexcept { return fd_; }
    [[nodiscard]] int release() noexcept { return std::exchange(fd_, -1); }
    void reset(int fd = -1) noexcept {
        if (fd_ >= 0) (void)::close(fd_);
        fd_ = fd;
    }
    void closeChecked(std::string_view operation) {
        const int fd = release();
        if (fd >= 0 && ::close(fd) != 0) systemFailure(operation);
    }
private:
    int fd_;
};

void writeAll(int fd, const unsigned char* bytes, std::size_t size) {
    std::size_t offset = 0;
    while (offset < size) {
        const ssize_t result = ::write(fd, bytes + offset, size - offset);
        if (result < 0 && errno == EINTR) continue;
        if (result <= 0) systemFailure("write journal file");
        offset += static_cast<std::size_t>(result);
    }
}

std::string sha256(std::string_view bytes) {
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned int digestSize = 0;
    if (EVP_Digest(bytes.data(), bytes.size(), digest.data(), &digestSize, EVP_sha256(), nullptr) != 1 ||
        digestSize != 32) {
        throw JournalError("OpenSSL could not calculate SHA-256");
    }
    static constexpr char digits[] = "0123456789abcdef";
    std::string result;
    result.reserve(64);
    for (unsigned int i = 0; i < digestSize; ++i) {
        result.push_back(digits[digest[i] >> 4]);
        result.push_back(digits[digest[i] & 0x0f]);
    }
    return result;
}

class DigestContext {
public:
    DigestContext() : context_(EVP_MD_CTX_new()) {
        if (!context_ || EVP_DigestInit_ex(context_, EVP_sha256(), nullptr) != 1) {
            if (context_) EVP_MD_CTX_free(context_);
            context_ = nullptr;
            throw JournalError("OpenSSL could not initialize SHA-256");
        }
    }
    ~DigestContext() { EVP_MD_CTX_free(context_); }
    DigestContext(const DigestContext&) = delete;
    DigestContext& operator=(const DigestContext&) = delete;
    void update(const void* data, std::size_t size) {
        if (EVP_DigestUpdate(context_, data, size) != 1) {
            throw JournalError("OpenSSL could not update SHA-256");
        }
    }
    [[nodiscard]] std::string finish() {
        std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
        unsigned int digestSize = 0;
        if (EVP_DigestFinal_ex(context_, digest.data(), &digestSize) != 1 || digestSize != 32) {
            throw JournalError("OpenSSL could not finalize SHA-256");
        }
        static constexpr char digits[] = "0123456789abcdef";
        std::string result;
        result.reserve(64);
        for (unsigned int i = 0; i < digestSize; ++i) {
            result.push_back(digits[digest[i] >> 4]);
            result.push_back(digits[digest[i] & 0x0f]);
        }
        return result;
    }
private:
    EVP_MD_CTX* context_{};
};

[[nodiscard]] bool isHexHash(std::string_view value) noexcept {
    if (value.size() != 64) return false;
    return std::all_of(value.begin(), value.end(), [](unsigned char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
               (c >= 'A' && c <= 'F');
    });
}

std::string normalizedHash(std::string_view value) {
    if (!isHexHash(value)) throw JournalError("expected a 64-character SHA-256 hex key");
    std::string result(value);
    std::transform(result.begin(), result.end(), result.begin(), [](unsigned char c) {
        return static_cast<char>(c >= 'A' && c <= 'F' ? c - 'A' + 'a' : c);
    });
    return result;
}

void validateBranchName(std::string_view name) {
    if (name.empty() || name.size() > 128 || name == "." || name == ".." ||
        !((name.front() >= 'A' && name.front() <= 'Z') ||
          (name.front() >= 'a' && name.front() <= 'z') ||
          (name.front() >= '0' && name.front() <= '9'))) {
        throw JournalError("invalid branch name");
    }
    for (unsigned char c : name) {
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-')) {
            throw JournalError("branch names may contain only ASCII letters, digits, '.', '_' and '-'");
        }
    }
}

std::string temporaryName() {
    return ".tmp-" + std::to_string(static_cast<unsigned long long>(::getpid())) + "-" +
           std::to_string(static_cast<unsigned long long>(gTemporaryFileSequence.fetch_add(1)));
}

FileDescriptor openDirectory(const std::filesystem::path& path) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) systemFailure("open project directory");
    return FileDescriptor(fd);
}

FileDescriptor openDirectoryAt(int parentFd, const char* name) {
    const int fd = ::openat(parentFd, name, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) systemFailure(std::string("open project subdirectory ") + name);
    return FileDescriptor(fd);
}

FileDescriptor ensureDirectoryAt(int parentFd, const char* name) {
    if (::mkdirat(parentFd, name, 0700) != 0 && errno != EEXIST) {
        systemFailure(std::string("create project subdirectory ") + name);
    }
    struct stat status{};
    if (::fstatat(parentFd, name, &status, AT_SYMLINK_NOFOLLOW) != 0) {
        systemFailure(std::string("inspect project subdirectory ") + name);
    }
    if (!S_ISDIR(status.st_mode)) throw JournalError(std::string("project entry is not a directory: ") + name);
    return openDirectoryAt(parentFd, name);
}

void syncDirectory(int fd) {
    if (::fsync(fd) != 0) systemFailure("sync project directory");
}

void publishBytes(int dirFd, std::string_view targetName, std::string_view bytes,
                  bool* published = nullptr) {
    if (published) *published = false;
    const std::string tempName = temporaryName();
    FileDescriptor temp(::openat(dirFd, tempName.c_str(),
                                 O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600));
    if (temp.get() < 0) systemFailure("create temporary journal object");
    try {
        writeAll(temp.get(), reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size());
        if (::fsync(temp.get()) != 0) systemFailure("sync temporary journal object");
        temp.closeChecked("close temporary journal object");
        if (::linkat(dirFd, tempName.c_str(), dirFd, std::string(targetName).c_str(), 0) != 0) {
            if (errno != EEXIST) systemFailure("publish immutable journal object");
        } else if (published) {
            *published = true;
        }
        if (::unlinkat(dirFd, tempName.c_str(), 0) != 0) systemFailure("remove temporary journal object");
        syncDirectory(dirFd);
    } catch (...) {
        (void)::unlinkat(dirFd, tempName.c_str(), 0);
        throw;
    }
}

std::string readFileAt(int dirFd, const std::string& name,
                       std::size_t maxSize = kMaximumSnapshotBytes) {
    FileDescriptor file(::openat(dirFd, name.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
    if (file.get() < 0) systemFailure("open repository file");
    struct stat status{};
    if (::fstat(file.get(), &status) != 0) systemFailure("inspect repository file");
    if (!S_ISREG(status.st_mode) || status.st_size < 0 ||
        static_cast<std::uint64_t>(status.st_size) > maxSize) {
        throw JournalError("repository file is not a regular file or exceeds its size limit");
    }
    std::string contents;
    contents.reserve(static_cast<std::size_t>(status.st_size));
    std::array<char, 64 * 1024> buffer{};
    while (true) {
        const ssize_t amount = ::read(file.get(), buffer.data(), buffer.size());
        if (amount < 0 && errno == EINTR) continue;
        if (amount < 0) systemFailure("read repository file");
        if (amount == 0) break;
        if (contents.size() > maxSize - static_cast<std::size_t>(amount)) {
            throw JournalError("repository file exceeds its size limit");
        }
        contents.append(buffer.data(), static_cast<std::size_t>(amount));
    }
    return contents;
}


PluginStateRead readPluginStateAt(int rootFd, const std::string& hash) {
    const auto corrupt = [&](std::string diagnostic) {
        return PluginStateRead{hash, PluginStateStatus::corrupt, {}, std::move(diagnostic)};
    };
    struct stat directoryStatus{};
    if (::fstatat(rootFd, "plugin-states", &directoryStatus, AT_SYMLINK_NOFOLLOW) != 0) {
        if (errno == ENOENT) return PluginStateRead{hash, PluginStateStatus::missing, {}, "plugin-states directory is missing"};
        return corrupt(std::string("cannot inspect plugin-states directory: ") + std::strerror(errno));
    }
    if (!S_ISDIR(directoryStatus.st_mode) || S_ISLNK(directoryStatus.st_mode)) {
        return corrupt("plugin-states is not a real directory");
    }
    FileDescriptor directory(::openat(rootFd, "plugin-states",
                                      O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
    if (directory.get() < 0) {
        return corrupt(std::string("cannot safely open plugin-states directory: ") + std::strerror(errno));
    }
    if (::fstat(directory.get(), &directoryStatus) != 0) {
        return corrupt(std::string("cannot inspect plugin-states directory: ") + std::strerror(errno));
    }
    if (!S_ISDIR(directoryStatus.st_mode) || directoryStatus.st_uid != ::geteuid() ||
        (directoryStatus.st_mode & 0077) != 0) {
        return corrupt("plugin-states directory is not trusted local storage");
    }
    FileDescriptor file(::openat(directory.get(), hash.c_str(),
                                 O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
    if (file.get() < 0) {
        if (errno == ENOENT) return PluginStateRead{hash, PluginStateStatus::missing, {}, "plugin-state blob is missing"};
        return corrupt(std::string("cannot safely open plugin-state blob: ") + std::strerror(errno));
    }
    struct stat status{};
    if (::fstat(file.get(), &status) != 0) {
        return corrupt(std::string("cannot inspect plugin-state blob: ") + std::strerror(errno));
    }
    if (!S_ISREG(status.st_mode) || status.st_uid != ::geteuid() || (status.st_mode & 0077) != 0 ||
        status.st_nlink != 1 || status.st_size < 0 ||
        static_cast<std::uint64_t>(status.st_size) > kMaximumPluginStateBytes) {
        return corrupt("plugin-state blob is not a trusted bounded single-linked regular file");
    }
    std::string bytes;
    bytes.reserve(static_cast<std::size_t>(status.st_size));
    std::array<char, 64 * 1024> buffer{};
    for (;;) {
        const ssize_t amount = ::read(file.get(), buffer.data(), buffer.size());
        if (amount < 0 && errno == EINTR) continue;
        if (amount < 0) return corrupt(std::string("cannot read plugin-state blob: ") + std::strerror(errno));
        if (amount == 0) break;
        const auto count = static_cast<std::size_t>(amount);
        const auto advertised = static_cast<std::size_t>(status.st_size);
        if (bytes.size() > advertised || count > advertised - bytes.size() ||
            bytes.size() > kMaximumPluginStateBytes - count) {
            return corrupt("plugin-state blob changed or exceeded its configured size limit");
        }
        bytes.append(buffer.data(), count);
    }
    if (bytes.size() != static_cast<std::size_t>(status.st_size) || sha256(bytes) != hash) {
        return corrupt("plugin-state blob failed size or SHA-256 verification");
    }
    return PluginStateRead{hash, PluginStateStatus::available, std::move(bytes), {}};
}

std::string readAndVerifyBlob(int dirFd, const std::string& hash, std::string_view suffix) {
    const std::string safeHash = normalizedHash(hash);
    const std::string filename = safeHash + std::string(suffix);
    const std::string bytes = readFileAt(dirFd, filename);
    if (sha256(bytes) != safeHash) throw JournalError("immutable object failed SHA-256 verification: " + safeHash);
    return bytes;
}

void maybeFail(const RepositoryOptions& options, FailurePoint point) {
    if (options.failureHook) options.failureHook(point);
}

int readPragmaInt(sqlite3* db, const char* pragma) {
    sqlite3_stmt* raw = nullptr;
    const std::string sql = std::string("PRAGMA ") + pragma;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &raw, nullptr) != SQLITE_OK) {
        throw JournalError(std::string("SQLite ") + pragma + ": " + sqlite3_errmsg(db));
    }
    const int result = sqlite3_step(raw) == SQLITE_ROW ? sqlite3_column_int(raw, 0) : -1;
    sqlite3_finalize(raw);
    return result;
}

[[noreturn]] void sqliteFailure(sqlite3* db, std::string_view operation) {
    throw JournalError(std::string(operation) + ": " + (db ? sqlite3_errmsg(db) : "SQLite error"));
}

void sqliteExec(sqlite3* db, const char* sql) {
    char* error = nullptr;
    const int status = sqlite3_exec(db, sql, nullptr, nullptr, &error);
    if (status != SQLITE_OK) {
        std::string message = error ? error : sqlite3_errmsg(db);
        sqlite3_free(error);
        throw JournalError("SQLite statement failed: " + message);
    }
}

class Statement {
public:
    Statement(sqlite3* db, const char* sql) : db_(db) {
        if (sqlite3_prepare_v2(db, sql, -1, &statement_, nullptr) != SQLITE_OK) {
            sqliteFailure(db, "prepare SQLite statement");
        }
    }
    ~Statement() { if (statement_) sqlite3_finalize(statement_); }
    Statement(const Statement&) = delete;
    Statement& operator=(const Statement&) = delete;
    void text(int index, std::string_view value) {
        if (value.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
            throw JournalError("SQLite text field exceeds the supported size");
        }
        if (sqlite3_bind_text(statement_, index, value.data(), static_cast<int>(value.size()), SQLITE_TRANSIENT) != SQLITE_OK) {
            sqliteFailure(db_, "bind SQLite text");
        }
    }
    void integer(int index, std::int64_t value) {
        if (sqlite3_bind_int64(statement_, index, value) != SQLITE_OK) sqliteFailure(db_, "bind SQLite integer");
    }
    void null(int index) {
        if (sqlite3_bind_null(statement_, index) != SQLITE_OK) sqliteFailure(db_, "bind SQLite NULL");
    }
    [[nodiscard]] int step() {
        const int status = sqlite3_step(statement_);
        if (status != SQLITE_ROW && status != SQLITE_DONE) sqliteFailure(db_, "execute SQLite statement");
        return status;
    }
    [[nodiscard]] std::string string(int column) const {
        const auto* text = sqlite3_column_text(statement_, column);
        const int size = sqlite3_column_bytes(statement_, column);
        return text ? std::string(reinterpret_cast<const char*>(text), static_cast<std::size_t>(size)) : std::string{};
    }
    [[nodiscard]] std::int64_t int64(int column) const { return sqlite3_column_int64(statement_, column); }
    [[nodiscard]] bool isNull(int column) const { return sqlite3_column_type(statement_, column) == SQLITE_NULL; }
private:
    sqlite3* db_{};
    sqlite3_stmt* statement_{};
};

class Transaction {
public:
    explicit Transaction(sqlite3* db) : db_(db) { sqliteExec(db_, "BEGIN IMMEDIATE"); }
    ~Transaction() { if (active_) (void)sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr); }
    Transaction(const Transaction&) = delete;
    Transaction& operator=(const Transaction&) = delete;
    void commit() {
        sqliteExec(db_, "COMMIT");
        active_ = false;
    }
private:
    sqlite3* db_{};
    bool active_{true};
};
class ReadTransaction {
public:
    explicit ReadTransaction(sqlite3* db) : db_(db) { sqliteExec(db_, "BEGIN"); }
    ~ReadTransaction() { if (active_) (void)sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr); }
    ReadTransaction(const ReadTransaction&) = delete;
    ReadTransaction& operator=(const ReadTransaction&) = delete;
    void commit() {
        sqliteExec(db_, "COMMIT");
        active_ = false;
    }
private:
    sqlite3* db_{};
    bool active_{true};
};

void appendField(std::string& output, std::string_view field) {
    output += std::to_string(field.size());
    output.push_back(':');
    output.append(field);
}

void appendRevisionFields(std::string& material, Project project,
                          const std::vector<std::string>& parents,
                          std::string_view author, std::string_view label) {
    project.revisionId.clear();
    project.parentRevisionId.clear();
    appendField(material, encodeProject(project));
    material += std::to_string(parents.size());
    material.push_back(':');
    for (const auto& parent : parents) appendField(material, parent);
    appendField(material, author);
    appendField(material, label);
}

std::string makeRevisionId(Project project, const std::vector<std::string>& parents,
                           std::string_view author, std::string_view label,
                           std::string_view historyAction = "edit",
                           std::string_view historyTarget = {}) {
    std::string material;
    const bool ordinaryEdit = historyAction == "edit" && historyTarget.empty();
    material = ordinaryEdit ? "divisi-revision-v1" : "divisi-history-revision-v1";
    material.push_back(static_cast<char>(0));
    appendRevisionFields(material, std::move(project), parents, author, label);
    if (!ordinaryEdit) {
        appendField(material, historyAction);
        appendField(material, historyTarget);
    }
    return sha256(material);
}

std::string legacyDoubleNullRevisionId(Project project, const std::vector<std::string>& parents,
                                       std::string_view author, std::string_view label) {
    std::string material("divisi-revision-v1");
    material.append(2, static_cast<char>(0));
    appendRevisionFields(material, std::move(project), parents, author, label);
    return sha256(material);
}

bool revisionIdMatches(Project project, const std::vector<std::string>& parents,
                       std::string_view author, std::string_view label,
                       std::string_view historyAction, std::string_view historyTarget,
                       std::string_view expectedId) {
    if (makeRevisionId(project, parents, author, label, historyAction, historyTarget) == expectedId) return true;
    return historyAction == "edit" && historyTarget.empty() &&
           legacyDoubleNullRevisionId(std::move(project), parents, author, label) == expectedId;
}

bool historyMetadataTableExists(sqlite3* db) {
    Statement query(db, "SELECT 1 FROM sqlite_master WHERE type='table' AND name='revision_history_metadata'");
    return query.step() == SQLITE_ROW;
}

std::pair<std::string, std::string> readHistoryMetadata(sqlite3* db, std::string_view revisionId) {
    if (!historyMetadataTableExists(db)) return {"edit", {}};
    Statement query(db, "SELECT history_action,history_target FROM revision_history_metadata WHERE revision_id=?1");
    query.text(1, revisionId);
    if (query.step() != SQLITE_ROW) return {"edit", {}};
    const std::string action = query.string(0);
    const std::string target = normalizedHash(query.string(1));
    if ((action != "undo" && action != "redo") || target == revisionId) {
        throw JournalError("invalid structured history metadata");
    }
    Statement targetExists(db, "SELECT 1 FROM revisions WHERE revision_id=?1");
    targetExists.text(1, target);
    if (targetExists.step() != SQLITE_ROW) throw JournalError("historyTarget does not reference an existing revision");
    Statement targetMetadata(db,
        "SELECT history_action FROM revision_history_metadata WHERE revision_id=?1");
    targetMetadata.text(1, target);
    if (targetMetadata.step() == SQLITE_ROW) {
        throw JournalError("historyTarget must refer to an edit revision");
    }
    return {action, target};
}

std::int64_t nowUnixMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

std::filesystem::path checkedRootPath(const std::filesystem::path& input, bool mustExist) {
    if (input.empty()) throw JournalError("repository root path cannot be empty");
    std::filesystem::path absolute = std::filesystem::absolute(input).lexically_normal();
    const std::string filename = absolute.filename().string();
    if (filename.size() <= 7 || !filename.ends_with(".divisi")) {
        throw JournalError("repository directory name must end in .divisi");
    }
    std::error_code error;
    const auto status = std::filesystem::symlink_status(absolute, error);
    if (mustExist) {
        if (error || !std::filesystem::is_directory(status) || std::filesystem::is_symlink(status)) {
            throw JournalError("repository root must be an existing, non-symlink directory");
        }
    } else if (!error && status.type() != std::filesystem::file_type::not_found) {
        throw JournalError("repository path already exists");
    }
    if (!mustExist) {
        const auto parent = absolute.parent_path();
        if (!std::filesystem::is_directory(parent)) throw JournalError("repository parent directory does not exist");
        if (::mkdir(absolute.c_str(), 0700) != 0) systemFailure("create repository root");
        const auto canonicalParent = std::filesystem::canonical(parent, error);
        if (error) throw JournalError("cannot resolve repository parent: " + error.message());
        FileDescriptor parentFd = openDirectory(canonicalParent);
        syncDirectory(parentFd.get());
    }
    auto canonical = std::filesystem::canonical(absolute, error);
    if (error) throw JournalError("cannot resolve repository root: " + error.message());
    return canonical;
}

ProjectMetadata parseProjectMetadata(std::string_view encoded) {
    try {
        const auto json = nlohmann::json::parse(encoded);
        const auto version = json.at("formatVersion").get<std::uint32_t>();
        if (version != kFormatVersion) throw JournalError("unknown or unsupported project metadata schema");
        ProjectMetadata result;
        result.projectId = json.at("projectId").get<std::string>();
        result.name = json.at("name").get<std::string>();
        result.schemaVersion = json.at("projectSchemaVersion").get<std::uint32_t>();
        result.defaultBranch = json.at("defaultBranch").get<std::string>();
        if (result.projectId.empty() || result.defaultBranch != "main" || result.schemaVersion != currentSchemaVersion) {
            throw JournalError("invalid or unsupported project metadata");
        }
        return result;
    } catch (const JournalError&) {
        throw;
    } catch (const std::exception& error) {
        throw JournalError("invalid project.json: " + std::string(error.what()));
    }
}

std::string encodeProjectMetadata(const Project& project) {
    nlohmann::json json{{"defaultBranch", "main"}, {"formatVersion", kFormatVersion},
                        {"name", project.name}, {"projectId", project.id},
                        {"projectSchemaVersion", project.schemaVersion}};
    return json.dump(2) + "\n";
}

} // namespace

struct Repository::Impl {
    std::filesystem::path rootPath;
    sqlite3* db{};
    FileDescriptor rootFd;
    FileDescriptor objectFd;
    FileDescriptor assetFd;
    FileDescriptor lockFd;
    ProjectMetadata metadata;
    RepositoryOptions options;
    std::thread::id owner{std::this_thread::get_id()};

    explicit Impl(std::filesystem::path root, RepositoryOptions suppliedOptions = {})
        : rootPath(std::move(root)), options(std::move(suppliedOptions)) {}

    ~Impl() { closeNative(); }

    void closeNative() noexcept {
        if (db) {
            (void)sqlite3_close_v2(db);
            db = nullptr;
        }
        if (lockFd.get() >= 0) (void)::flock(lockFd.get(), LOCK_UN);
        lockFd.reset();
        assetFd.reset();
        objectFd.reset();
        rootFd.reset();
    }

    void checkThread() const {
        if (owner != std::this_thread::get_id()) {
            throw JournalError("repository operation used from a non-owning control thread");
        }
    }

    void checkOpen() const {
        checkThread();
        if (!db || rootFd.get() < 0 || !metadata.projectId.size()) throw JournalError("repository is closed");
    }

    void validateRoot() const {
        struct stat status{};
        if (::fstat(rootFd.get(), &status) != 0) systemFailure("inspect repository root");
        if (!S_ISDIR(status.st_mode) || status.st_uid != ::geteuid() || (status.st_mode & 0022) != 0) {
            throw JournalError("repository root must be owned by the current user and not group/world writable");
        }
    }

    void acquireLock(bool create) {
        const int flags = O_RDWR | O_CLOEXEC | O_NOFOLLOW | (create ? O_CREAT : 0);
        lockFd.reset(::openat(rootFd.get(), ".writer.lock", flags, 0600));
        if (lockFd.get() < 0) systemFailure("open repository writer lock");
        struct stat status{};
        if (::fstat(lockFd.get(), &status) != 0) systemFailure("inspect repository writer lock");
        if (!S_ISREG(status.st_mode) || status.st_uid != ::geteuid() || (status.st_mode & 0077) != 0) {
            throw JournalError("repository writer lock must be a private regular file owned by the current user");
        }
        if (::flock(lockFd.get(), LOCK_EX | LOCK_NB) != 0) {
            if (errno == EWOULDBLOCK || errno == EAGAIN) throw JournalError("repository is already open for writing");
            systemFailure("lock repository writer lease");
        }
    }

    void openDatabase(bool create) {
        struct stat status{};
        const int found = ::fstatat(rootFd.get(), "history.sqlite", &status, AT_SYMLINK_NOFOLLOW);
        if (create) {
            if (found == 0) throw JournalError("history.sqlite already exists");
            if (errno != ENOENT) systemFailure("inspect history.sqlite");
        } else {
            if (found != 0) systemFailure("inspect history.sqlite");
            if (!S_ISREG(status.st_mode)) throw JournalError("history.sqlite must be a regular file, not a symlink");
        }
        const int flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX | SQLITE_OPEN_NOFOLLOW |
                          (create ? SQLITE_OPEN_CREATE : 0);
        if (sqlite3_open_v2((rootPath / "history.sqlite").c_str(), &db, flags, nullptr) != SQLITE_OK) {
            const std::string message = db ? sqlite3_errmsg(db) : "could not allocate SQLite handle";
            if (db) sqlite3_close_v2(db);
            db = nullptr;
            throw JournalError("open history.sqlite: " + message);
        }
        sqlite3_extended_result_codes(db, 1);
        sqlite3_busy_timeout(db, 5000);
        sqliteExec(db, "PRAGMA foreign_keys=ON");
        sqliteExec(db, "PRAGMA synchronous=FULL");
        sqliteExec(db, "PRAGMA trusted_schema=OFF");
        if (create) {
            sqliteExec(db, journal_detail::kCreateSchemaSql);
            syncDirectory(rootFd.get());
        } else {
            const int appId = readPragmaInt(db, "application_id");
            const int version = readPragmaInt(db, "user_version");
            if (appId != kApplicationId || version != kDatabaseVersion) {
                throw JournalError("unknown, missing, or unsupported history.sqlite schema; refusing to modify it");
            }
        }
    }

    void loadMetadata() {
        const std::string json = readFileAt(rootFd.get(), "project.json", 1024 * 1024);
        metadata = parseProjectMetadata(json);
    }

    void checkDatabaseMetadata() {
        Statement statement(db, "SELECT value FROM repository_meta WHERE key=?1");
        statement.text(1, "projectId");
        if (statement.step() != SQLITE_ROW || statement.string(0) != metadata.projectId) {
            throw JournalError("project.json and history.sqlite identify different projects");
        }
        Statement defaultBranch(db, "SELECT value FROM repository_meta WHERE key=?1");
        defaultBranch.text(1, "defaultBranch");
        if (defaultBranch.step() != SQLITE_ROW || defaultBranch.string(0) != metadata.defaultBranch) {
            throw JournalError("project.json and history.sqlite default branch metadata differ");
        }
        Statement schema(db, "SELECT value FROM repository_meta WHERE key=?1");
        schema.text(1, "schemaVersion");
        if (schema.step() != SQLITE_ROW || schema.string(0) != std::to_string(metadata.schemaVersion)) {
            throw JournalError("project.json and history.sqlite schema versions differ");
        }
    }

    void initializeNew(const Project& project) {
        rootFd = openDirectory(rootPath);
        validateRoot();
        objectFd = ensureDirectoryAt(rootFd.get(), "objects");
        assetFd = ensureDirectoryAt(rootFd.get(), "assets");
        (void)ensureDirectoryAt(rootFd.get(), "plugin-states");
        (void)ensureDirectoryAt(rootFd.get(), "notes");
        (void)ensureDirectoryAt(rootFd.get(), "scripts");
        (void)ensureDirectoryAt(rootFd.get(), "cache");
        (void)ensureDirectoryAt(rootFd.get(), "exports");
        syncDirectory(rootFd.get());
        acquireLock(true);
        const std::string metadataBytes = encodeProjectMetadata(project);
        publishBytes(rootFd.get(), "project.json", metadataBytes);
        metadata = ProjectMetadata{project.id, project.name, project.schemaVersion, "main"};
        openDatabase(true);
        Transaction transaction(db);
        Statement projectId(db, "INSERT INTO repository_meta(key,value) VALUES(?1,?2)");
        projectId.text(1, "projectId");
        projectId.text(2, metadata.projectId);
        (void)projectId.step();
        Statement branchDefault(db, "INSERT INTO repository_meta(key,value) VALUES(?1,?2)");
        branchDefault.text(1, "defaultBranch");
        branchDefault.text(2, metadata.defaultBranch);
        (void)branchDefault.step();
        Statement schema(db, "INSERT INTO repository_meta(key,value) VALUES(?1,?2)");
        schema.text(1, "schemaVersion");
        schema.text(2, std::to_string(metadata.schemaVersion));
        (void)schema.step();
        Statement branch(db, "INSERT INTO branches(name,head_revision,author,created_ms) VALUES('main',NULL,'',?1)");
        branch.integer(1, nowUnixMs());
        (void)branch.step();
        transaction.commit();
        syncDirectory(rootFd.get());
    }

    void openExisting() {
        rootFd = openDirectory(rootPath);
        validateRoot();
        objectFd = openDirectoryAt(rootFd.get(), "objects");
        assetFd = openDirectoryAt(rootFd.get(), "assets");
        acquireLock(false);
        loadMetadata();
        openDatabase(false);
        checkDatabaseMetadata();
        // Validate the schema with read-only table access before admitting writes.
        std::string headId;
        {
            Statement branch(db, "SELECT head_revision FROM branches WHERE name='main'");
            if (branch.step() != SQLITE_ROW || branch.isNull(0)) {
                throw JournalError("repository has no recoverable main-branch revision");
            }
            headId = normalizedHash(branch.string(0));
        }
        const RevisionInfo headRevision = revisionInfo(headId);
        const std::string snapshot = readAndVerifyBlob(objectFd.get(), headRevision.snapshotHash, ".json");
        Project project;
        try {
            project = decodeProjectSnapshot(snapshot);
        } catch (const std::exception& error) {
            throw JournalError("main-branch snapshot cannot be decoded: " + std::string(error.what()));
        }
        const auto validation = validate(project);
        const auto automationValidation = validate_catalog_automation(project);
        if (!validation.ok() || !automationValidation.empty() ||
            project.id != metadata.projectId || project.revisionId != headRevision.id ||
            project.parentRevisionId != (headRevision.parents.empty() ? std::string{} : headRevision.parents.front()) ||
            !revisionIdMatches(project, headRevision.parents, headRevision.author, headRevision.label,
                               headRevision.historyAction, headRevision.historyTarget, headRevision.id)) {
            throw JournalError("main-branch snapshot is inconsistent with its durable revision metadata");
        }
    }

    [[nodiscard]] bool verifyBlobAt(int directoryFd, const std::string& hash,
                                    std::string_view suffix, std::uint64_t* size = nullptr) const {
        try {
            const std::string safeHash = normalizedHash(hash);
            const std::string filename = safeHash + std::string(suffix);
            FileDescriptor file(::openat(directoryFd, filename.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
            if (file.get() < 0) return false;
            struct stat status{};
            if (::fstat(file.get(), &status) != 0 || !S_ISREG(status.st_mode) || status.st_size < 0) return false;
            DigestContext digest;
            std::array<unsigned char, 64 * 1024> buffer{};
            std::uint64_t total = 0;
            while (true) {
                const ssize_t count = ::read(file.get(), buffer.data(), buffer.size());
                if (count < 0 && errno == EINTR) continue;
                if (count < 0) return false;
                if (count == 0) break;
                digest.update(buffer.data(), static_cast<std::size_t>(count));
                total += static_cast<std::uint64_t>(count);
            }
            if (size) *size = total;
            return digest.finish() == safeHash;
        } catch (...) {
            return false;
        }
    }

    void publishObject(const std::string& bytes, const std::string& hash, bool& published) {
        published = false;
        if (sha256(bytes) != hash) throw JournalError("internal snapshot hash mismatch");
        const std::string name = hash + ".json";
        if (verifyBlobAt(objectFd.get(), hash, ".json")) return;
        // A pre-existing corrupt file must not be silently replaced.
        struct stat status{};
        if (::fstatat(objectFd.get(), name.c_str(), &status, AT_SYMLINK_NOFOLLOW) == 0) {
            throw JournalError("existing immutable snapshot object is corrupt: " + hash);
        }
        publishBytes(objectFd.get(), name, bytes, &published);
        maybeFail(options, FailurePoint::afterSnapshotPublished);
        if (!verifyBlobAt(objectFd.get(), hash, ".json")) {
            throw JournalError("published snapshot object failed SHA-256 verification");
        }
    }

    void removeUnreferencedObject(const std::string& hash) noexcept {
        try {
            Statement reference(db, "SELECT 1 FROM objects WHERE hash=?1");
            reference.text(1, hash);
            if (reference.step() == SQLITE_ROW || !verifyBlobAt(objectFd.get(), hash, ".json")) return;
            const std::string name = hash + ".json";
            if (::unlinkat(objectFd.get(), name.c_str(), 0) == 0) {
                (void)::fsync(objectFd.get());
            }
        } catch (...) {
            // A failed or ambiguous SQLite operation must never remove its snapshot.
        }
    }

    [[nodiscard]] std::optional<std::string> branchHead(std::string_view branchName) const {
        Statement query(db, "SELECT head_revision FROM branches WHERE name=?1");
        query.text(1, branchName);
        if (query.step() != SQLITE_ROW) throw JournalError("branch does not exist: " + std::string(branchName));
        if (query.isNull(0)) return std::nullopt;
        return normalizedHash(query.string(0));
    }

    [[nodiscard]] RevisionInfo revisionInfo(std::string_view revisionId) const {
        const std::string id = normalizedHash(revisionId);
        Statement query(db, "SELECT branch,author,label,snapshot_hash,created_ms FROM revisions WHERE revision_id=?1");
        query.text(1, id);
        if (query.step() != SQLITE_ROW) throw JournalError("revision does not exist: " + id);
        RevisionInfo result;
        result.id = id;
        result.branch = query.string(0);
        validateBranchName(result.branch);
        result.author = query.string(1);
        result.label = query.string(2);
        result.snapshotHash = normalizedHash(query.string(3));
        result.createdAtUnixMs = query.int64(4);
        Statement parents(db, "SELECT parent_revision_id FROM revision_parents WHERE revision_id=?1 ORDER BY ordinal");
        parents.text(1, id);
        while (parents.step() == SQLITE_ROW) result.parents.push_back(normalizedHash(parents.string(0)));
        const auto [action, target] = readHistoryMetadata(db, id);
        result.historyAction = action;
        result.historyTarget = target;
        return result;
    }

    [[nodiscard]] BranchInfo branchInfo(std::string_view branchName) const {
        Statement query(db, "SELECT head_revision,author,created_ms FROM branches WHERE name=?1");
        query.text(1, branchName);
        if (query.step() != SQLITE_ROW) throw JournalError("branch does not exist: " + std::string(branchName));
        if (query.isNull(0)) throw JournalError("branch has no committed revision: " + std::string(branchName));
        return BranchInfo{std::string(branchName), normalizedHash(query.string(0)), query.string(1), query.int64(2)};
    }
};

struct SnapshotReader::Impl {
    std::filesystem::path rootPath;
    sqlite3* db{};
    FileDescriptor rootFd;
    FileDescriptor objectFd;
    FileDescriptor assetFd;
    ProjectMetadata metadata;
    std::thread::id owner{std::this_thread::get_id()};

    explicit Impl(std::filesystem::path root) : rootPath(std::move(root)) {}
    ~Impl() { closeNative(); }

    void closeNative() noexcept {
        if (db) {
            (void)sqlite3_close_v2(db);
            db = nullptr;
        }
        assetFd.reset();
        objectFd.reset();
        rootFd.reset();
    }
    void checkThread() const {
        if (owner != std::this_thread::get_id()) {
            throw JournalError("snapshot reader used from a non-owning control thread");
        }
    }
    void checkOpen() const {
        checkThread();
        if (!db || rootFd.get() < 0 || metadata.projectId.empty()) throw JournalError("snapshot reader is closed");
    }
    void openExisting() {
        rootFd = openDirectory(rootPath);
        struct stat rootStatus{};
        if (::fstat(rootFd.get(), &rootStatus) != 0) systemFailure("inspect repository root");
        if (!S_ISDIR(rootStatus.st_mode) || rootStatus.st_uid != ::geteuid() || (rootStatus.st_mode & 0022) != 0) {
            throw JournalError("repository root must be owned by the current user and not group/world writable");
        }
        objectFd = openDirectoryAt(rootFd.get(), "objects");
        assetFd = openDirectoryAt(rootFd.get(), "assets");
        metadata = parseProjectMetadata(readFileAt(rootFd.get(), "project.json", 1024 * 1024));
        struct stat dbStatus{};
        if (::fstatat(rootFd.get(), "history.sqlite", &dbStatus, AT_SYMLINK_NOFOLLOW) != 0) {
            systemFailure("inspect history.sqlite");
        }
        if (!S_ISREG(dbStatus.st_mode)) throw JournalError("history.sqlite must be a regular file, not a symlink");
        const int flags = SQLITE_OPEN_READONLY | SQLITE_OPEN_FULLMUTEX | SQLITE_OPEN_NOFOLLOW;
        if (sqlite3_open_v2((rootPath / "history.sqlite").c_str(), &db, flags, nullptr) != SQLITE_OK) {
            const std::string message = db ? sqlite3_errmsg(db) : "could not allocate SQLite handle";
            if (db) sqlite3_close_v2(db);
            db = nullptr;
            throw JournalError("open history.sqlite read-only: " + message);
        }
        sqlite3_extended_result_codes(db, 1);
        sqlite3_busy_timeout(db, 5000);
        sqliteExec(db, "PRAGMA query_only=ON");
        sqliteExec(db, "PRAGMA foreign_keys=ON");
        sqliteExec(db, "PRAGMA trusted_schema=OFF");
        if (readPragmaInt(db, "application_id") != kApplicationId ||
            readPragmaInt(db, "user_version") != kDatabaseVersion) {
            throw JournalError("unknown, missing, or unsupported history.sqlite schema");
        }
        const auto checkMeta = [this](std::string_view key, std::string_view expected) {
            Statement query(db, "SELECT value FROM repository_meta WHERE key=?1");
            query.text(1, key);
            if (query.step() != SQLITE_ROW || query.string(0) != expected) {
                throw JournalError("project.json and history.sqlite metadata differ");
            }
        };
        checkMeta("projectId", metadata.projectId);
        checkMeta("defaultBranch", metadata.defaultBranch);
        checkMeta("schemaVersion", std::to_string(metadata.schemaVersion));
        Statement mainHead(db, "SELECT head_revision FROM branches WHERE name='main'");
        if (mainHead.step() != SQLITE_ROW || mainHead.isNull(0)) {
            throw JournalError("repository has no committed main-branch revision");
        }
        (void)normalizedHash(mainHead.string(0));
    }
    [[nodiscard]] FrozenRepositoryIndex freezeIndex(std::size_t maxRevisions) const {
        if (maxRevisions == 0 || maxRevisions > 1'000'000) {
            throw JournalError("frozen repository index limit is out of range");
        }
        ReadTransaction transaction(db);
        FrozenRepositoryIndex index;
        index.project = metadata;
        {
            Statement query(db, "SELECT name,head_revision,author,created_ms FROM branches ORDER BY name");
            while (query.step() == SQLITE_ROW) {
                if (query.isNull(1)) continue;
                if (index.branches.size() >= maxRevisions) throw JournalError("too many branches to freeze");
                const std::string name = query.string(0);
                validateBranchName(name);
                index.branches.push_back(
                    BranchInfo{name, normalizedHash(query.string(1)), query.string(2), query.int64(3)});
            }
        }
        std::unordered_map<std::string, std::size_t> revisionIndex;
        {
            Statement query(db,
                "SELECT revision_id,branch,author,label,snapshot_hash,created_ms FROM revisions ORDER BY revision_id");
            while (query.step() == SQLITE_ROW) {
                if (index.revisions.size() >= maxRevisions) throw JournalError("too many revisions to freeze");
                RevisionInfo info;
                info.id = normalizedHash(query.string(0));
                info.branch = query.string(1);
                validateBranchName(info.branch);
                info.author = query.string(2);
                info.label = query.string(3);
                info.snapshotHash = normalizedHash(query.string(4));
                info.createdAtUnixMs = query.int64(5);
                const auto [action, target] = readHistoryMetadata(db, info.id);
                info.historyAction = action;
                info.historyTarget = target;
                revisionIndex.emplace(info.id, index.revisions.size());
                index.revisions.push_back(std::move(info));
            }
        }
        {
            Statement query(db,
                "SELECT revision_id,parent_revision_id FROM revision_parents ORDER BY revision_id,ordinal");
            while (query.step() == SQLITE_ROW) {
                const std::string child = normalizedHash(query.string(0));
                const std::string parent = normalizedHash(query.string(1));
                const auto found = revisionIndex.find(child);
                if (found == revisionIndex.end() || !revisionIndex.contains(parent)) {
                    throw JournalError("revision graph contains a missing parent or child");
                }
                index.revisions[found->second].parents.push_back(parent);
            }
        }
        transaction.commit();
        return index;
    }

    [[nodiscard]] RevisionInfo revision(std::string_view revisionId) const {
        const std::string id = normalizedHash(revisionId);
        Statement query(db, "SELECT branch,author,label,snapshot_hash,created_ms FROM revisions WHERE revision_id=?1");
        query.text(1, id);
        if (query.step() != SQLITE_ROW) throw JournalError("revision does not exist: " + id);
        RevisionInfo info;
        info.id = id;
        info.branch = query.string(0);
        validateBranchName(info.branch);
        info.author = query.string(1);
        info.label = query.string(2);
        info.snapshotHash = normalizedHash(query.string(3));
        info.createdAtUnixMs = query.int64(4);
        const auto [action, target] = readHistoryMetadata(db, id);
        info.historyAction = action;
        info.historyTarget = target;
        Statement parents(db, "SELECT parent_revision_id FROM revision_parents WHERE revision_id=?1 ORDER BY ordinal");
        parents.text(1, id);
        while (parents.step() == SQLITE_ROW) info.parents.push_back(normalizedHash(parents.string(0)));
        return info;
    }

    [[nodiscard]] std::vector<BranchInfo> branches() const {
        Statement query(db, "SELECT name,head_revision,author,created_ms FROM branches ORDER BY name");
        std::vector<BranchInfo> result;
        while (query.step() == SQLITE_ROW) {
            if (query.isNull(1)) continue;
            const std::string name = query.string(0);
            validateBranchName(name);
            result.push_back(BranchInfo{name, normalizedHash(query.string(1)), query.string(2), query.int64(3)});
        }
        return result;
    }

    [[nodiscard]] BranchInfo head(std::string_view branchName) const {
        validateBranchName(branchName);
        Statement query(db, "SELECT head_revision,author,created_ms FROM branches WHERE name=?1");
        query.text(1, branchName);
        if (query.step() != SQLITE_ROW) throw JournalError("branch does not exist: " + std::string(branchName));
        if (query.isNull(0)) throw JournalError("branch has no committed revision: " + std::string(branchName));
        return BranchInfo{std::string(branchName), normalizedHash(query.string(0)), query.string(1), query.int64(2)};
    }

    [[nodiscard]] Project loadRevision(std::string_view revisionId) const {
        const std::string id = normalizedHash(revisionId);
        Statement query(db, "SELECT branch,author,label,snapshot_hash FROM revisions WHERE revision_id=?1");
        query.text(1, id);
        if (query.step() != SQLITE_ROW) throw JournalError("revision does not exist: " + id);
        RevisionInfo info;
        info.id = id;
        info.branch = query.string(0);
        validateBranchName(info.branch);
        info.author = query.string(1);
        info.label = query.string(2);
        info.snapshotHash = normalizedHash(query.string(3));
        const auto [action, target] = readHistoryMetadata(db, id);
        info.historyAction = action;
        info.historyTarget = target;
        Statement parents(db, "SELECT parent_revision_id FROM revision_parents WHERE revision_id=?1 ORDER BY ordinal");
        parents.text(1, id);
        while (parents.step() == SQLITE_ROW) info.parents.push_back(normalizedHash(parents.string(0)));
        const std::string bytes = readAndVerifyBlob(objectFd.get(), info.snapshotHash, ".json");
        Project project;
        try {
            project = decodeProjectSnapshot(bytes);
        } catch (const std::exception& error) {
            throw JournalError("snapshot JSON is invalid: " + std::string(error.what()));
        }
        const auto validation = validate(project);
        const auto automationValidation = validate_catalog_automation(project);
        if (!validation.ok() || !automationValidation.empty() ||
            project.id != metadata.projectId || project.schemaVersion != metadata.schemaVersion ||
            project.revisionId != id ||
            project.parentRevisionId != (info.parents.empty() ? std::string{} : info.parents.front()) ||
            !revisionIdMatches(project, info.parents, info.author, info.label,
                               info.historyAction, info.historyTarget, id)) {
            throw JournalError("snapshot metadata does not match its immutable revision record");
        }
        return project;
    }
};

SnapshotReader::SnapshotReader(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
SnapshotReader::SnapshotReader(SnapshotReader&&) noexcept = default;
SnapshotReader& SnapshotReader::operator=(SnapshotReader&&) noexcept = default;
SnapshotReader::~SnapshotReader() = default;

SnapshotReader SnapshotReader::open(const std::filesystem::path& root) {
    const auto canonicalRoot = checkedRootPath(root, true);
    auto impl = std::make_unique<Impl>(canonicalRoot);
    impl->openExisting();
    return SnapshotReader(std::move(impl));
}

void SnapshotReader::close() {
    if (!impl_) return;
    impl_->checkThread();
    impl_->closeNative();
    impl_->metadata = {};
}

bool SnapshotReader::isOpen() const noexcept { return impl_ && impl_->db && impl_->rootFd.get() >= 0; }
const std::filesystem::path& SnapshotReader::root() const noexcept {
    static const std::filesystem::path empty;
    return impl_ ? impl_->rootPath : empty;
}
ProjectMetadata SnapshotReader::projectMetadata() const {
    if (!impl_) throw JournalError("snapshot reader is moved from");
    impl_->checkOpen();
    return impl_->metadata;
}
BranchInfo SnapshotReader::head(std::string_view branchName) const {
    if (!impl_) throw JournalError("snapshot reader is moved from");
    impl_->checkOpen();
    return impl_->head(branchName);
}
RevisionInfo SnapshotReader::revision(std::string_view revisionId) const {
    if (!impl_) throw JournalError("snapshot reader is moved from");
    impl_->checkOpen();
    return impl_->revision(revisionId);
}
std::vector<BranchInfo> SnapshotReader::branches() const {
    if (!impl_) throw JournalError("snapshot reader is moved from");
    impl_->checkOpen();
    return impl_->branches();
}
FrozenRepositoryIndex SnapshotReader::freezeIndex(std::size_t maxRevisions) const {
    if (!impl_) throw JournalError("snapshot reader is moved from");
    impl_->checkOpen();
    return impl_->freezeIndex(maxRevisions);
}
Project SnapshotReader::loadRevision(std::string_view revisionId) const {
    if (!impl_) throw JournalError("snapshot reader is moved from");
    impl_->checkOpen();
    return impl_->loadRevision(revisionId);
}
PluginStateRead SnapshotReader::readPluginState(std::string_view sha256Hash) const {
    if (!impl_) throw JournalError("snapshot reader is moved from");
    impl_->checkOpen();
    return readPluginStateAt(impl_->rootFd.get(), normalizedHash(sha256Hash));
}

bool SnapshotReader::verifyPluginState(std::string_view sha256Hash) const {
    return readPluginState(sha256Hash).status == PluginStateStatus::available;
}

Project SnapshotReader::resolveSnapshot(std::string_view branchName, std::string_view revisionId) const {
    if (!impl_) throw JournalError("snapshot reader is moved from");
    impl_->checkOpen();
    if (!branchName.empty() && !revisionId.empty()) {
        throw JournalError("select either a branch or a revision, not both");
    }
    if (!revisionId.empty()) return impl_->loadRevision(revisionId);
    return impl_->loadRevision(impl_->head(branchName.empty() ? "main" : branchName).headRevision);
}

Repository::Repository(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
Repository::Repository(Repository&&) noexcept = default;
Repository& Repository::operator=(Repository&&) noexcept = default;
Repository::~Repository() = default;

Repository Repository::create(const std::filesystem::path& root, Project initialProject,
                              std::string author, std::string label, RepositoryOptions options) {
    if (initialProject.schemaVersion != currentSchemaVersion) {
        throw JournalError("cannot create repository with an unsupported project schema");
    }
    const auto validation = validate(initialProject);
    if (!validation.ok()) throw JournalError("cannot create repository from invalid project: " + validation.issues.front().message);
    const auto automationValidation = validate_catalog_automation(initialProject);
    if (!automationValidation.empty())
        throw JournalError("cannot create repository from invalid project: " +
                           automationValidation.front().message);
    if (initialProject.id.empty()) throw JournalError("project ID cannot be empty");
    if (author.empty()) throw JournalError("commit author cannot be empty");
    const auto canonicalRoot = checkedRootPath(root, false);
    auto impl = std::make_unique<Impl>(canonicalRoot, std::move(options));
    impl->initializeNew(initialProject);
    Repository repository(std::move(impl));
    const RevisionInfo first = repository.commit("main", "", std::move(initialProject), CommitInfo{std::move(author), std::move(label), {}});
    (void)first;
    return repository;
}

Repository Repository::open(const std::filesystem::path& root, RepositoryOptions options) {
    const auto canonicalRoot = checkedRootPath(root, true);
    auto impl = std::make_unique<Impl>(canonicalRoot, std::move(options));
    impl->openExisting();
    return Repository(std::move(impl));
}

void Repository::reopen() {
    if (!impl_) throw JournalError("repository is moved from");
    impl_->checkThread();
    const auto rootPath = impl_->rootPath;
    impl_->closeNative();
    impl_->metadata = {};
    impl_->rootPath = checkedRootPath(rootPath, true);
    impl_->openExisting();
}

void Repository::close() {
    if (!impl_) return;
    impl_->checkThread();
    impl_->closeNative();
    impl_->metadata = {};
}

bool Repository::isOpen() const noexcept { return impl_ && impl_->db && impl_->rootFd.get() >= 0; }
const std::filesystem::path& Repository::root() const noexcept {
    static const std::filesystem::path empty;
    return impl_ ? impl_->rootPath : empty;
}
ProjectMetadata Repository::projectMetadata() const {
    if (!impl_) throw JournalError("repository is moved from");
    impl_->checkOpen();
    return impl_->metadata;
}

BranchInfo Repository::head(std::string_view branchName) const {
    if (!impl_) throw JournalError("repository is moved from");
    impl_->checkOpen();
    validateBranchName(branchName);
    return impl_->branchInfo(branchName);
}

Project Repository::loadRevision(std::string_view revisionId) const {
    if (!impl_) throw JournalError("repository is moved from");
    impl_->checkOpen();
    const RevisionInfo info = impl_->revisionInfo(revisionId);
    const std::string bytes = readAndVerifyBlob(impl_->objectFd.get(), info.snapshotHash, ".json");
    Project project;
    try {
        project = decodeProjectSnapshot(bytes);
    } catch (const std::exception& error) {
        throw JournalError("snapshot JSON is invalid: " + std::string(error.what()));
    }
    const auto automationValidation = validate_catalog_automation(project);
    if (!automationValidation.empty())
        throw JournalError("snapshot automation is invalid: " + automationValidation.front().message);
    if (project.id != impl_->metadata.projectId || project.revisionId != info.id ||
        project.parentRevisionId != (info.parents.empty() ? std::string{} : info.parents.front())) {
        throw JournalError("snapshot metadata does not match its immutable revision record");
    }
    if (!revisionIdMatches(project, info.parents, info.author, info.label,
                           info.historyAction, info.historyTarget, info.id)) {
        throw JournalError("revision ID does not match its canonical snapshot and history metadata");
    }
    return project;
}

RevisionInfo Repository::revision(std::string_view revisionId) const {
    if (!impl_) throw JournalError("repository is moved from");
    impl_->checkOpen();
    return impl_->revisionInfo(revisionId);
}

std::vector<RevisionInfo> Repository::history(std::string_view branchName, std::size_t limit) const {
    if (!impl_) throw JournalError("repository is moved from");
    impl_->checkOpen();
    validateBranchName(branchName);
    if (limit > 100000) throw JournalError("history limit exceeds safety bound");
    std::vector<RevisionInfo> result;
    if (limit == 0) return result;
    std::string current = impl_->branchInfo(branchName).headRevision;
    while (!current.empty() && result.size() < limit) {
        RevisionInfo entry = impl_->revisionInfo(current);
        result.push_back(entry);
        current = entry.parents.empty() ? std::string{} : entry.parents.front();
    }
    return result;
}

std::vector<BranchInfo> Repository::branches() const {
    if (!impl_) throw JournalError("repository is moved from");
    impl_->checkOpen();
    Statement query(impl_->db, "SELECT name,head_revision,author,created_ms FROM branches ORDER BY name");
    std::vector<BranchInfo> result;
    while (query.step() == SQLITE_ROW) {
        if (query.isNull(1)) continue;
        const std::string name = query.string(0);
        validateBranchName(name);
        result.push_back(BranchInfo{name, normalizedHash(query.string(1)), query.string(2), query.int64(3)});
    }
    return result;
}

BranchInfo Repository::createBranch(std::string_view name, std::string_view fromRevision, std::string_view author) {
    if (!impl_) throw JournalError("repository is moved from");
    impl_->checkOpen();
    validateBranchName(name);
    if (author.empty()) throw JournalError("branch author cannot be empty");
    const std::string revisionId = normalizedHash(fromRevision);
    (void)impl_->revisionInfo(revisionId);
    Transaction transaction(impl_->db);
    Statement insert(impl_->db, "INSERT INTO branches(name,head_revision,author,created_ms) VALUES(?1,?2,?3,?4)");
    insert.text(1, name);
    insert.text(2, revisionId);
    insert.text(3, author);
    insert.integer(4, nowUnixMs());
    (void)insert.step();
    transaction.commit();
    return impl_->branchInfo(name);
}

RevisionInfo Repository::commit(std::string_view branchName, std::string_view expectedHead,
                                Project project, const CommitInfo& info) {
    if (!impl_) throw JournalError("repository is moved from");
    impl_->checkOpen();
    validateBranchName(branchName);
    if (info.author.empty()) throw JournalError("commit author cannot be empty");
    std::string historyTarget;
    if (info.historyAction == "edit") {
        if (!info.historyTarget.empty()) throw JournalError("edit commits cannot have a historyTarget");
    } else if (info.historyAction == "undo" || info.historyAction == "redo") {
        historyTarget = normalizedHash(info.historyTarget);
        const RevisionInfo target = impl_->revisionInfo(historyTarget);
        if (target.historyAction != "edit") throw JournalError("historyTarget must refer to an edit revision");
        historyTarget = target.id;
    } else {
        throw JournalError("historyAction must be 'edit', 'undo', or 'redo'");
    }
    const auto observedHead = impl_->branchHead(branchName);
    if ((observedHead ? *observedHead : std::string{}) != expectedHead) {
        throw JournalError("branch head compare-and-swap failed");
    }
    std::vector<std::string> parents;
    if (observedHead) parents.push_back(*observedHead);
    for (const auto& additional : info.additionalParents) {
        const auto parent = normalizedHash(additional);
        if (std::find(parents.begin(), parents.end(), parent) != parents.end()) {
            throw JournalError("commit parent list contains a duplicate");
        }
        (void)impl_->revisionInfo(parent);
        parents.push_back(parent);
    }
    if (project.id != impl_->metadata.projectId) throw JournalError("project ID cannot change inside a repository");
    if (project.schemaVersion != impl_->metadata.schemaVersion) throw JournalError("unsupported project schema in commit");
    const auto validation = validate(project);
    if (!validation.ok()) throw JournalError("cannot commit invalid project: " + validation.issues.front().message);
    const auto automationValidation = validate_catalog_automation(project);
    if (!automationValidation.empty())
        throw JournalError("cannot commit invalid project: " + automationValidation.front().message);

    const std::string id = makeRevisionId(project, parents, info.author, info.label,
                                          info.historyAction, historyTarget);
    project.revisionId = id;
    project.parentRevisionId = parents.empty() ? std::string{} : parents.front();
    const std::string snapshot = encodeProject(project);
    if (snapshot.size() > kMaximumSnapshotBytes) {
        throw JournalError("encoded snapshot exceeds the 64 MiB repository read limit");
    }
    const std::string objectHash = sha256(snapshot);
    struct SnapshotCleanup {
        std::unique_ptr<Impl>* owner{};
        Impl* repository{};
        const std::string& hash;
        bool shouldCleanup{};
        ~SnapshotCleanup() {
            if (shouldCleanup && owner->get() == repository &&
                repository->db && repository->objectFd.get() >= 0) {
                repository->removeUnreferencedObject(hash);
            }
        }
    } snapshotCleanup{&impl_, impl_.get(), objectHash};
    impl_->publishObject(snapshot, objectHash, snapshotCleanup.shouldCleanup);

    Transaction transaction(impl_->db);
    const auto currentHead = impl_->branchHead(branchName);
    if ((currentHead ? *currentHead : std::string{}) != expectedHead) {
        throw JournalError("branch head compare-and-swap failed");
    }
    if (info.historyAction != "edit" && !historyMetadataTableExists(impl_->db)) {
        sqliteExec(impl_->db,
            "CREATE TABLE revision_history_metadata("
            " revision_id TEXT PRIMARY KEY REFERENCES revisions(revision_id),"
            " history_action TEXT NOT NULL CHECK(history_action IN ('undo','redo')),"
            " history_target TEXT NOT NULL REFERENCES revisions(revision_id),"
            " CHECK(length(history_target)=64), CHECK(history_target<>revision_id))");
    }
    Statement object(impl_->db, "INSERT INTO objects(hash,size_bytes) VALUES(?1,?2) ON CONFLICT(hash) DO NOTHING");
    object.text(1, objectHash);
    object.integer(2, static_cast<std::int64_t>(snapshot.size()));
    (void)object.step();
    {
        Statement check(impl_->db, "SELECT size_bytes FROM objects WHERE hash=?1");
        check.text(1, objectHash);
        if (check.step() != SQLITE_ROW || check.int64(0) != static_cast<std::int64_t>(snapshot.size())) {
            throw JournalError("snapshot object index conflicts with immutable bytes");
        }
    }
    bool alreadyExists = false;
    {
        Statement existing(impl_->db, "SELECT branch,author,label,snapshot_hash FROM revisions WHERE revision_id=?1");
        existing.text(1, id);
        if (existing.step() == SQLITE_ROW) {
            alreadyExists = true;
            if (existing.string(1) != info.author || existing.string(2) != info.label || existing.string(3) != objectHash) {
                throw JournalError("deterministic revision ID collision");
            }
            Statement existingParents(impl_->db,
                "SELECT parent_revision_id FROM revision_parents WHERE revision_id=?1 ORDER BY ordinal");
            existingParents.text(1, id);
            std::vector<std::string> savedParents;
            while (existingParents.step() == SQLITE_ROW) savedParents.push_back(existingParents.string(0));
            if (savedParents != parents) throw JournalError("deterministic revision ID parent collision");
            const auto [storedAction, storedTarget] = readHistoryMetadata(impl_->db, id);
            if (storedAction != info.historyAction || storedTarget != historyTarget) {
                throw JournalError("revision history metadata collision");
            }
        }
    }
    if (!alreadyExists) {
        Statement revisionInsert(impl_->db,
            "INSERT INTO revisions(revision_id,branch,author,label,snapshot_hash,created_ms) VALUES(?1,?2,?3,?4,?5,?6)");
        revisionInsert.text(1, id);
        revisionInsert.text(2, branchName);
        revisionInsert.text(3, info.author);
        revisionInsert.text(4, info.label);
        revisionInsert.text(5, objectHash);
        revisionInsert.integer(6, nowUnixMs());
        (void)revisionInsert.step();
        for (std::size_t index = 0; index < parents.size(); ++index) {
            Statement parentInsert(impl_->db,
                "INSERT INTO revision_parents(revision_id,parent_revision_id,ordinal) VALUES(?1,?2,?3)");
            parentInsert.text(1, id);
            parentInsert.text(2, parents[index]);
            parentInsert.integer(3, static_cast<std::int64_t>(index));
            (void)parentInsert.step();
        }
    }
    if (info.historyAction != "edit") {
        Statement historyInsert(impl_->db,
            "INSERT INTO revision_history_metadata(revision_id,history_action,history_target) "
            "VALUES(?1,?2,?3) ON CONFLICT(revision_id) DO NOTHING");
        historyInsert.text(1, id);
        historyInsert.text(2, info.historyAction);
        historyInsert.text(3, historyTarget);
        (void)historyInsert.step();
        const auto [storedAction, storedTarget] = readHistoryMetadata(impl_->db, id);
        if (storedAction != info.historyAction || storedTarget != historyTarget) {
            throw JournalError("revision history metadata conflicts with existing history");
        }
    }
    Statement moveHead(impl_->db,
        "UPDATE branches SET head_revision=?1,author=CASE WHEN head_revision IS NULL THEN ?4 ELSE author END "
        "WHERE name=?2 AND ((head_revision IS NULL AND ?3='') OR head_revision=?3)");
    moveHead.text(1, id);
    moveHead.text(2, branchName);
    moveHead.text(3, expectedHead);
    moveHead.text(4, info.author);
    (void)moveHead.step();
    if (sqlite3_changes(impl_->db) != 1) throw JournalError("branch head compare-and-swap failed");
    maybeFail(impl_->options, FailurePoint::beforeSqliteCommit);
    transaction.commit();
    snapshotCleanup.shouldCleanup = false;
    maybeFail(impl_->options, FailurePoint::afterSqliteCommit);
    return impl_->revisionInfo(id);
}

AssetInfo Repository::importAsset(const std::filesystem::path& source) {
    if (!impl_) throw JournalError("repository is moved from");
    impl_->checkOpen();
    FileDescriptor input(::open(source.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
    if (input.get() < 0) systemFailure("open asset source without following symlink");
    struct stat sourceStatus{};
    if (::fstat(input.get(), &sourceStatus) != 0) systemFailure("inspect asset source");
    if (!S_ISREG(sourceStatus.st_mode)) throw JournalError("asset source must be a regular file");

    const std::string tempName = temporaryName();
    FileDescriptor output(::openat(impl_->assetFd.get(), tempName.c_str(),
                                   O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600));
    if (output.get() < 0) systemFailure("create temporary asset copy");
    bool tempExists = true;
    try {
        DigestContext digest;
        std::array<unsigned char, 128 * 1024> buffer{};
        std::uint64_t size = 0;
        while (true) {
            const ssize_t amount = ::read(input.get(), buffer.data(), buffer.size());
            if (amount < 0 && errno == EINTR) continue;
            if (amount < 0) systemFailure("read asset source");
            if (amount == 0) break;
            const auto count = static_cast<std::size_t>(amount);
            digest.update(buffer.data(), count);
            writeAll(output.get(), buffer.data(), count);
            size += static_cast<std::uint64_t>(count);
        }
        if (::fsync(output.get()) != 0) systemFailure("sync temporary asset copy");
        maybeFail(impl_->options, FailurePoint::afterAssetTempSync);
        output.closeChecked("close temporary asset copy");
        const std::string hash = digest.finish();
        if (::linkat(impl_->assetFd.get(), tempName.c_str(), impl_->assetFd.get(), hash.c_str(), 0) != 0) {
            if (errno != EEXIST) systemFailure("publish content-addressed asset");
            if (!impl_->verifyBlobAt(impl_->assetFd.get(), hash, "")) {
                throw JournalError("existing asset with the same hash is corrupt");
            }
        }
        if (::unlinkat(impl_->assetFd.get(), tempName.c_str(), 0) != 0) systemFailure("remove temporary asset copy");
        tempExists = false;
        syncDirectory(impl_->assetFd.get());
        std::uint64_t copiedSize = 0;
        if (!impl_->verifyBlobAt(impl_->assetFd.get(), hash, "", &copiedSize) || copiedSize != size) {
            throw JournalError("published asset failed SHA-256 verification");
        }
        maybeFail(impl_->options, FailurePoint::afterAssetPublished);
        Transaction transaction(impl_->db);
        Statement insert(impl_->db, "INSERT INTO assets(hash,size_bytes) VALUES(?1,?2) ON CONFLICT(hash) DO NOTHING");
        insert.text(1, hash);
        insert.integer(2, static_cast<std::int64_t>(size));
        (void)insert.step();
        Statement check(impl_->db, "SELECT size_bytes FROM assets WHERE hash=?1");
        check.text(1, hash);
        if (check.step() != SQLITE_ROW || check.int64(0) != static_cast<std::int64_t>(size)) {
            throw JournalError("asset index conflicts with immutable bytes");
        }
        transaction.commit();
        return AssetInfo{hash, size, impl_->rootPath / "assets" / hash};
    } catch (...) {
        if (tempExists) (void)::unlinkat(impl_->assetFd.get(), tempName.c_str(), 0);
        throw;
    }
}

bool Repository::verifyAsset(std::string_view sha256Hash) const {
    if (!impl_) throw JournalError("repository is moved from");
    impl_->checkOpen();
    const std::string hash = normalizedHash(sha256Hash);
    return impl_->verifyBlobAt(impl_->assetFd.get(), hash, "");
}

std::filesystem::path Repository::assetPath(std::string_view sha256Hash) const {
    if (!impl_) throw JournalError("repository is moved from");
    impl_->checkOpen();
    const std::string hash = normalizedHash(sha256Hash);
    return impl_->rootPath / "assets" / hash;
}
PluginStateInfo Repository::storePluginState(std::string_view bytes) {
    if (!impl_) throw JournalError("repository is moved from");
    impl_->checkOpen();
    if (bytes.size() > kMaximumPluginStateBytes) {
        throw JournalError("plugin-state blob exceeds the 64 MiB size limit");
    }
    const std::string hash = sha256(bytes);
    FileDescriptor directory = ensureDirectoryAt(impl_->rootFd.get(), "plugin-states");
    struct stat directoryStatus{};
    if (::fstat(directory.get(), &directoryStatus) != 0) {
        systemFailure("inspect plugin-states directory");
    }
    if (!S_ISDIR(directoryStatus.st_mode) || directoryStatus.st_uid != ::geteuid() ||
        (directoryStatus.st_mode & 0077) != 0) {
        throw JournalError("plugin-states directory is not trusted local storage");
    }
    publishBytes(directory.get(), hash, bytes);
    const auto stored = readPluginStateAt(impl_->rootFd.get(), hash);
    if (stored.status != PluginStateStatus::available || stored.bytes != bytes) {
        throw JournalError("existing or newly published plugin-state blob failed immutable verification: " + hash);
    }
    return PluginStateInfo{hash, static_cast<std::uint64_t>(bytes.size())};
}

PluginStateRead Repository::readPluginState(std::string_view sha256Hash) const {
    if (!impl_) throw JournalError("repository is moved from");
    impl_->checkOpen();
    return readPluginStateAt(impl_->rootFd.get(), normalizedHash(sha256Hash));
}

bool Repository::verifyPluginState(std::string_view sha256Hash) const {
    return readPluginState(sha256Hash).status == PluginStateStatus::available;
}


} // namespace divisi
