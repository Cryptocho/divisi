#pragma once

#include <divisi/journal.hpp>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace divisi {

struct PackOptions {
    /// Selected branch heads and/or immutable revision IDs. Both empty selects
    /// main. Branches and revisions are treated as a union.
    std::vector<std::string> branches;
    std::vector<std::string> revisions;
    /// Include each selected ref's complete parent closure. Required for a
    /// multi-ref package and implied by completeHistory.
    bool includeHistory{false};
    /// Override selectors and include every branch and reachable revision.
    bool completeHistory{false};
    /// Explicitly permit missing/corrupt/external media references. This always
    /// makes the report non-portable; no external path is ever followed.
    bool allowMissingAssets{false};
};

struct UnpackLimits {
    std::uint64_t maxArchiveBytes{8ULL * 1024 * 1024 * 1024};
    std::uint64_t maxEntryBytes{4ULL * 1024 * 1024 * 1024};
    std::uint64_t maxExpandedBytes{16ULL * 1024 * 1024 * 1024};
    std::size_t maxEntries{200'000};
};

struct UnpackOptions {
    /// Required for explicitly non-portable packs with absent/corrupt media.
    bool allowMissingAssets{false};
    UnpackLimits limits{};
};

struct PackDependency {
    std::string assetId;
    std::string contentHash;
    std::string reason;
};

struct PackReport {
    std::filesystem::path artifact;
    std::string projectId;
    std::vector<std::string> sourceRevisions;
    std::vector<std::string> includedRevisions;
    std::vector<std::string> includedAssets;
    std::vector<PackDependency> unbundledAssets;
    bool includesHistory{};
    bool portable{true};
};

/// Create a deterministic TAR+Zstandard .divisipack from immutable repository
/// objects and managed SHA-256 assets. This path-only API opens a short-lived
/// SnapshotReader on the calling thread and never accepts a live Repository.
[[nodiscard]] PackReport createPack(const std::filesystem::path& repositoryRoot,
                                    const std::filesystem::path& destination,
                                    const PackOptions& options = {});

/// Verify and atomically unpack into a fresh .divisi destination. Unknown pack
/// formats, unsafe members, hash failures, or missing media fail before publish.
[[nodiscard]] PackReport unpackPack(const std::filesystem::path& packFile,
                                    const std::filesystem::path& destination,
                                    const UnpackOptions& options = {});

/// Clone all branches, revisions, history metadata, and managed assets. This is
/// the complete-history Save As path and never copies an active SQLite/WAL file.
void cloneRepository(const std::filesystem::path& sourceRoot,
                     const std::filesystem::path& freshDestination);

} // namespace divisi
