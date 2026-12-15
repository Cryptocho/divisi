#pragma once

#include <divisi/model.hpp>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <functional>

#include <vector>

namespace divisi {

enum class FailurePoint {
    afterAssetTempSync,
    afterAssetPublished,
    afterSnapshotPublished,
    beforeSqliteCommit,
    afterSqliteCommit,
};

struct RepositoryOptions {
    /// Optional deterministic failure hook used by recovery tests. A thrown
    /// exception simulates interruption at the named durable boundary.
    std::function<void(FailurePoint)> failureHook;
};

class JournalError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

struct CommitInfo {
    std::string author;
    std::string label;
    /// Additional parents for merge commits; the branch's current head is
    /// always recorded first. Every additional parent must already exist.
    std::vector<std::string> additionalParents;
    /// Structured history classification; labels are never inspected.
    std::string historyAction{"edit"};
    /// For undo/redo, the original edit revision being reversed/reapplied.
    std::string historyTarget;

    CommitInfo() = default;
    CommitInfo(std::string authorValue, std::string labelValue,
               std::vector<std::string> parents, std::string action = "edit",
               std::string target = {})
        : author(std::move(authorValue)), label(std::move(labelValue)),
          additionalParents(std::move(parents)), historyAction(std::move(action)),
          historyTarget(std::move(target)) {}
};

struct RevisionInfo {
    std::string id;
    std::vector<std::string> parents;
    std::string branch;
    std::string author;
    std::string label;
    std::string snapshotHash;
    std::int64_t createdAtUnixMs{};
    std::string historyAction{"edit"};
    std::string historyTarget;

    RevisionInfo() = default;
    RevisionInfo(std::string idValue, std::vector<std::string> parentValues,
                 std::string branchValue, std::string authorValue,
                 std::string labelValue, std::string snapshotHashValue,
                 std::int64_t createdAt, std::string action = "edit",
                 std::string target = {})
        : id(std::move(idValue)), parents(std::move(parentValues)),
          branch(std::move(branchValue)), author(std::move(authorValue)),
          label(std::move(labelValue)), snapshotHash(std::move(snapshotHashValue)),
          createdAtUnixMs(createdAt), historyAction(std::move(action)),
          historyTarget(std::move(target)) {}
};

struct BranchInfo {
    std::string name;
    std::string headRevision;
    std::string author;
    std::int64_t createdAtUnixMs{};
};

struct ProjectMetadata {
    std::string projectId;
    std::string name;
    std::uint32_t schemaVersion{};
    std::string defaultBranch;
};

struct AssetInfo {
    std::string sha256;
    std::uint64_t sizeBytes{};
    std::filesystem::path path;
};
enum class PluginStateStatus {
    available,
    missing,
    corrupt,
};
struct PluginStateInfo {
    std::string sha256;
    std::uint64_t sizeBytes{};
};
/// Opaque state bytes are returned only after regular-file, size, trust, and
/// SHA-256 checks. Missing/corrupt status is inspectable without replacing it.
struct PluginStateRead {
    std::string sha256;
    PluginStateStatus status{PluginStateStatus::missing};
    std::string bytes;
    std::string diagnostic;
};
struct FrozenRepositoryIndex {
    ProjectMetadata project;
    std::vector<BranchInfo> branches;
    std::vector<RevisionInfo> revisions;
};

/// Read-only view of a committed repository snapshot. It never acquires the
/// writer lease and opens SQLite in READONLY mode, so it can be used while a
/// Repository is actively committing. Instances are control-thread-affine.
class SnapshotReader final {
public:
    SnapshotReader(const SnapshotReader&) = delete;
    SnapshotReader& operator=(const SnapshotReader&) = delete;
    SnapshotReader(SnapshotReader&&) noexcept;
    SnapshotReader& operator=(SnapshotReader&&) noexcept;
    ~SnapshotReader();

    [[nodiscard]] static SnapshotReader open(const std::filesystem::path& root);
    void close();
    [[nodiscard]] bool isOpen() const noexcept;
    [[nodiscard]] const std::filesystem::path& root() const noexcept;
    [[nodiscard]] ProjectMetadata projectMetadata() const;
    [[nodiscard]] BranchInfo head(std::string_view branch = "main") const;
    [[nodiscard]] RevisionInfo revision(std::string_view revisionId) const;
    [[nodiscard]] std::vector<BranchInfo> branches() const;
    [[nodiscard]] Project loadRevision(std::string_view revisionId) const;
    /// Read-only, bounded hash verification for detached UI diagnostics; no
    /// writer lease or project-controlled path is used.
    [[nodiscard]] PluginStateRead readPluginState(std::string_view sha256) const;
    [[nodiscard]] bool verifyPluginState(std::string_view sha256) const;
    /// Copy branch/revision metadata under one short SQLite read snapshot. The
    /// returned value is detached and safe to hand to background work.
    [[nodiscard]] FrozenRepositoryIndex freezeIndex(std::size_t maxRevisions = 1'000'000) const;
    /// Empty selectors resolve the default `main` head. Exactly one nonempty
    /// selector is accepted; passing both is rejected.
    [[nodiscard]] Project resolveSnapshot(std::string_view branch = {},
                                          std::string_view revisionId = {}) const;

private:
    struct Impl;
    explicit SnapshotReader(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};


/// A durable, single-writer repository rooted at a .divisi directory.
/// Instances are control-thread-affine: all methods, including destruction,
/// must be called from the thread that created/opened the instance.
class Repository final {
public:
    Repository(const Repository&) = delete;
    Repository& operator=(const Repository&) = delete;
    Repository(Repository&&) noexcept;
    Repository& operator=(Repository&&) noexcept;
    ~Repository();

    /// Create a new repository and its initial revision on the `main` branch.
    [[nodiscard]] static Repository create(const std::filesystem::path& root,
                                           Project initialProject,
                                           std::string author = "user",
                                           std::string label = "Initial revision",
                                           RepositoryOptions options = {});
    /// Open an existing repository. Unknown/newer schemas and conflicting
    /// writers fail without modifying repository files.
    [[nodiscard]] static Repository open(const std::filesystem::path& root,
                                         RepositoryOptions options = {});

    /// Reopen this repository in place on its owning control thread, preserving
    /// the root path and revalidating its database/schema before use.
    void reopen();
    void close();
    [[nodiscard]] bool isOpen() const noexcept;
    [[nodiscard]] const std::filesystem::path& root() const noexcept;
    [[nodiscard]] ProjectMetadata projectMetadata() const;

    [[nodiscard]] BranchInfo head(std::string_view branch = "main") const;
    [[nodiscard]] Project loadRevision(std::string_view revisionId) const;
    [[nodiscard]] RevisionInfo revision(std::string_view revisionId) const;
    [[nodiscard]] std::vector<RevisionInfo> history(std::string_view branch = "main",
                                                     std::size_t limit = 100) const;
    [[nodiscard]] std::vector<BranchInfo> branches() const;
    [[nodiscard]] BranchInfo createBranch(std::string_view name,
                                          std::string_view fromRevision,
                                          std::string_view author);

    /// Compare-and-swap commit. Snapshot object is flushed and published before
    /// the SQLite transaction atomically records the revision and moves head.
    /// `expectedHead` must exactly match the current branch head; returns
    /// Journal-assigned immutable metadata.
    [[nodiscard]] RevisionInfo commit(std::string_view branch,
                                      std::string_view expectedHead,
                                      Project project,
                                      const CommitInfo& info);

    /// Copy external regular-file bytes into content-addressed project storage.
    /// Input is opened without following a final symlink. Re-import is idempotent.
    [[nodiscard]] AssetInfo importAsset(const std::filesystem::path& source);
    /// Verify a content-addressed asset using a strict 64-hex SHA-256 key.
    [[nodiscard]] bool verifyAsset(std::string_view sha256) const;
    /// Resolve a validated content hash to its managed path; never accepts paths.
    [[nodiscard]] std::filesystem::path assetPath(std::string_view sha256) const;
    /// Publish bounded opaque bytes under plugin-states/<sha256>. Existing
    /// objects are immutable; a mismatching object is never overwritten.
    [[nodiscard]] PluginStateInfo storePluginState(std::string_view bytes);
    /// Read a state by content hash. Malformed hash input is rejected; missing
    /// and mismatching managed files return explicit diagnostic status.
    [[nodiscard]] PluginStateRead readPluginState(std::string_view sha256) const;
    [[nodiscard]] bool verifyPluginState(std::string_view sha256) const;


private:
    struct Impl;
    explicit Repository(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

} // namespace divisi
