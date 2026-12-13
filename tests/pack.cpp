#include <divisi/demo.hpp>
#include <divisi/journal.hpp>
#include <divisi/pack.hpp>

#include <archive.h>
#include <archive_entry.h>
#include <doctest/doctest.h>
#include <algorithm>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>
#include <unistd.h>

namespace {

struct PackWorkspace {
    std::filesystem::path base;
    std::filesystem::path source;
    std::filesystem::path pack;
    std::filesystem::path unpacked;
    std::filesystem::path clone;
    PackWorkspace() {
        static std::atomic<unsigned> sequence{};
        base = std::filesystem::temp_directory_path() /
            ("divisi-pack-test-" + std::to_string(static_cast<long long>(::getpid())) + "-" +
             std::to_string(sequence.fetch_add(1)));
        std::filesystem::create_directories(base);
        source = base / "source.divisi";
        pack = base / "song.divisipack";
        unpacked = base / "unpacked.divisi";
        clone = base / "clone.divisi";
    }
    ~PackWorkspace() {
        std::error_code ignored;
        std::filesystem::remove_all(base, ignored);
    }
};

std::filesystem::path writeAsset(const std::filesystem::path& path, std::string_view bytes) {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    file.close();
    return path;
}

divisi::RevisionInfo addAssetRevision(divisi::Repository& repository,
                                      const std::filesystem::path& assetSource,
                                      std::string name) {
    const auto head = repository.head();
    const auto copied = repository.importAsset(assetSource);
    auto project = repository.loadRevision(head.headRevision);
    divisi::Asset asset;
    asset.id = "pack.asset";
    asset.contentHash = copied.sha256;
    asset.mediaType = "audio/test";
    asset.uri = "assets/" + copied.sha256;
    asset.sampleRate = 44100;
    asset.channels = 1;
    asset.frames = 7;
    project.assets.push_back(asset);
    project.name = std::move(name);
    return repository.commit("main", head.headRevision, std::move(project),
                             divisi::CommitInfo{"PackTest", "Attach asset", {}});
}

void writeRawPackEntries(const std::filesystem::path& path,
                         const std::vector<std::pair<std::string, std::string>>& members) {
    archive* writer = archive_write_new();
    REQUIRE(writer != nullptr);
    REQUIRE(archive_write_add_filter_zstd(writer) == ARCHIVE_OK);
    REQUIRE(archive_write_set_format_pax_restricted(writer) == ARCHIVE_OK);
    REQUIRE(archive_write_open_filename(writer, path.c_str()) == ARCHIVE_OK);
    for (const auto& [name, bytes] : members) {
        archive_entry* entry = archive_entry_new();
        REQUIRE(entry != nullptr);
        archive_entry_set_pathname(entry, name.c_str());
        archive_entry_set_filetype(entry, AE_IFREG);
        archive_entry_set_perm(entry, 0600);
        archive_entry_set_size(entry, static_cast<la_int64_t>(bytes.size()));
        REQUIRE(archive_write_header(writer, entry) == ARCHIVE_OK);
        REQUIRE(archive_write_data(writer, bytes.data(), bytes.size()) == static_cast<la_ssize_t>(bytes.size()));
        archive_entry_free(entry);
    }
    REQUIRE(archive_write_close(writer) == ARCHIVE_OK);
    archive_write_free(writer);
}

void writeRawPack(const std::filesystem::path& path, std::string_view member, std::string_view bytes) {
    writeRawPackEntries(path, {{std::string(member), std::string(bytes)}});
}
std::vector<std::string> archivedNames(const std::filesystem::path& path) {
    archive* reader = archive_read_new();
    REQUIRE(reader != nullptr);
    REQUIRE(archive_read_support_filter_zstd(reader) == ARCHIVE_OK);
    REQUIRE(archive_read_support_format_tar(reader) == ARCHIVE_OK);
    REQUIRE(archive_read_open_filename(reader, path.c_str(), 64 * 1024) == ARCHIVE_OK);
    std::vector<std::string> names;
    archive_entry* entry = nullptr;
    for (;;) {
        const int status = archive_read_next_header(reader, &entry);
        if (status == ARCHIVE_EOF) break;
        REQUIRE(status == ARCHIVE_OK);
        names.emplace_back(archive_entry_pathname(entry));
        archive_read_data_skip(reader);
    }
    REQUIRE(archive_read_close(reader) == ARCHIVE_OK);
    archive_read_free(reader);
    return names;
}

} // namespace

TEST_CASE("Pack exports a fixed snapshot with managed media and atomically unpacks it") {
    PackWorkspace workspace;
    writeAsset(workspace.base / "kick.raw", std::string_view("kick\0sample", 11));
    auto source = divisi::Repository::create(workspace.source, divisi::make_demo_project());
    const std::string expectedProjectId = source.projectMetadata().projectId;
    const auto revision = addAssetRevision(source, workspace.base / "kick.raw", "Portable snapshot");

    divisi::PackOptions options;
    options.revisions = {revision.id};
    const auto packed = divisi::createPack(workspace.source, workspace.pack, options);
    CHECK(packed.portable);
    CHECK_FALSE(packed.includesHistory);
    CHECK(packed.sourceRevisions == std::vector<std::string>{revision.id});
    REQUIRE(packed.includedAssets.size() == 1);
    const auto members = archivedNames(workspace.pack);
    CHECK(std::find(members.begin(), members.end(), "history.sqlite") == members.end());
    CHECK(std::none_of(members.begin(), members.end(), [](const std::string& member) {
        return member.starts_with("notes/") || member.starts_with("scripts/") ||
               member.starts_with("cache/") || member.starts_with("exports/") ||
               member.starts_with("plugin-states/");
    }));

    source.close();
    CHECK(std::filesystem::remove_all(workspace.source) > 0);
    CHECK(std::filesystem::remove(workspace.base / "kick.raw"));

    const auto unpacked = divisi::unpackPack(workspace.pack, workspace.unpacked);
    CHECK(unpacked.portable);
    CHECK(unpacked.projectId == expectedProjectId);
    CHECK(unpacked.includedRevisions.size() == 1);
    CHECK(unpacked.includedRevisions.front() != revision.id); // Snapshot import is a new root commit.
    CHECK(std::filesystem::remove_all(workspace.unpacked / "cache") > 0);
    auto restored = divisi::Repository::open(workspace.unpacked);
    const auto project = restored.loadRevision(restored.head().headRevision);
    REQUIRE(project.assets.size() == 1);
    CHECK(project.name == "Portable snapshot");
    CHECK(project.assets.front().uri == "assets/" + packed.includedAssets.front());
    CHECK(restored.verifyAsset(packed.includedAssets.front()));
}

TEST_CASE("History pack and Save As clone preserve branches, revision IDs, parents, and metadata") {
    PackWorkspace workspace;
    const auto sourceAsset = workspace.base / "history.raw";
    writeAsset(sourceAsset, "asset retained by history clone");
    auto source = divisi::Repository::create(workspace.source, divisi::make_demo_project(), "User", "Initial");
    const auto initial = source.head();
    const auto assetRevision = addAssetRevision(source, sourceAsset, "Main asset");
    auto mainProject = source.loadRevision(assetRevision.id);
    mainProject.name = "Main edit";
    const auto mainEdit = source.commit("main", assetRevision.id, mainProject,
                                        divisi::CommitInfo{"User", "Main edit", {}});
    const auto side = source.createBranch("candidate", initial.headRevision, "Agent");
    auto candidate = source.loadRevision(side.headRevision);
    candidate.name = "Candidate";
    const auto candidateEdit = source.commit("candidate", side.headRevision, candidate,
                                             divisi::CommitInfo{"Agent", "Candidate", {}});
    auto undoProject = source.loadRevision(candidateEdit.id);
    undoProject.name = "Candidate inverse";
    const auto undo = source.commit("candidate", candidateEdit.id, undoProject,
        divisi::CommitInfo{"Agent", "Undo candidate", {}, "undo", candidateEdit.id});
    CHECK(undo.historyAction == "undo");

    divisi::PackOptions options;
    options.completeHistory = true;
    const auto packed = divisi::createPack(workspace.source, workspace.pack, options);
    CHECK(packed.includesHistory);
    CHECK(packed.portable);
    const std::string historyAssetHash = source.loadRevision(mainEdit.id).assets.front().contentHash;
    CHECK(std::find(packed.includedAssets.begin(), packed.includedAssets.end(), historyAssetHash) !=
          packed.includedAssets.end());
    const auto unpacked = divisi::unpackPack(workspace.pack, workspace.unpacked);
    CHECK(unpacked.portable);

    auto restored = divisi::Repository::open(workspace.unpacked);
    CHECK(restored.branches().size() == source.branches().size());
    CHECK(restored.head("main").headRevision == source.head().headRevision);
    CHECK(restored.head("candidate").headRevision == source.head("candidate").headRevision);
    CHECK(restored.revision(undo.id).historyAction == "undo");
    CHECK(restored.revision(undo.id).historyTarget == candidateEdit.id);
    CHECK(restored.loadRevision(mainEdit.id).name == "Main edit");
    CHECK(restored.verifyAsset(historyAssetHash));

    divisi::PackOptions selectedHistory;
    selectedHistory.branches = {"candidate"};
    selectedHistory.includeHistory = true;
    const auto selectedPackPath = workspace.base / "candidate.divisipack";
    const auto selectedDestination = workspace.base / "candidate.divisi";
    const auto selectedPack = divisi::createPack(workspace.source, selectedPackPath, selectedHistory);
    CHECK(selectedPack.includesHistory);
    auto selectedUnpack = divisi::unpackPack(selectedPackPath, selectedDestination);
    CHECK(selectedUnpack.portable);
    auto selected = divisi::Repository::open(selectedDestination);
    CHECK(selected.head("candidate").headRevision == undo.id);
    CHECK(selected.head("main").headRevision == undo.id);
    CHECK(selected.history("candidate").size() == source.history("candidate").size());
    CHECK_THROWS((void)selected.loadRevision(mainEdit.id));

    divisi::cloneRepository(workspace.source, workspace.clone);
    auto cloned = divisi::Repository::open(workspace.clone);
    CHECK(cloned.head("main").headRevision == source.head().headRevision);
    CHECK(cloned.head("candidate").headRevision == source.head("candidate").headRevision);
    CHECK(cloned.history("candidate").size() == source.history("candidate").size());
    CHECK(cloned.revision(undo.id).historyTarget == candidateEdit.id);
    CHECK(cloned.verifyAsset(historyAssetHash));
    restored.close();
    cloned.close();
    source.close();
    std::filesystem::remove_all(workspace.source);
    std::filesystem::remove_all(workspace.clone / "cache");
    CHECK_FALSE(std::filesystem::exists(workspace.clone / "history.sqlite-wal"));
    auto reopened = divisi::Repository::open(workspace.clone);
    CHECK(reopened.head("main").headRevision == mainEdit.id);
    CHECK(reopened.verifyAsset(historyAssetHash));
}
TEST_CASE("Selected branch pack closes over a cross-branch undo target and its media") {
    PackWorkspace workspace;
    const auto assetSource = workspace.base / "target-branch.raw";
    writeAsset(assetSource, "asset reachable only through historyTarget");
    auto source = divisi::Repository::create(workspace.source, divisi::make_demo_project());
    const auto initial = source.head();
    const auto targetEdit = addAssetRevision(source, assetSource, "Original media edit");
    const std::string assetHash = source.loadRevision(targetEdit.id).assets.front().contentHash;
    const auto branch = source.createBranch("cross", initial.headRevision, "Agent");
    auto inverse = source.loadRevision(branch.headRevision);
    inverse.name = "Cross-branch inverse";
    const auto undo = source.commit("cross", branch.headRevision, inverse,
        divisi::CommitInfo{"Agent", "Undo main edit", {}, "undo", targetEdit.id});

    divisi::PackOptions options;
    options.branches = {"cross"};
    options.includeHistory = true;
    const auto artifact = workspace.base / "cross.divisipack";
    const auto packed = divisi::createPack(workspace.source, artifact, options);
    CHECK(packed.portable);
    CHECK(std::find(packed.includedRevisions.begin(), packed.includedRevisions.end(), targetEdit.id) !=
          packed.includedRevisions.end());
    CHECK(std::find(packed.includedAssets.begin(), packed.includedAssets.end(), assetHash) !=
          packed.includedAssets.end());
    const auto destination = workspace.base / "cross-restored.divisi";
    (void)divisi::unpackPack(artifact, destination);
    auto restored = divisi::Repository::open(destination);
    CHECK(restored.head("cross").headRevision == undo.id);
    CHECK(restored.revision(undo.id).historyTarget == targetEdit.id);
    CHECK(restored.loadRevision(targetEdit.id).assets.front().contentHash == assetHash);
    CHECK(restored.verifyAsset(assetHash));
}

TEST_CASE("Pack detects same-length asset corruption and requires explicit non-portable consent") {
    PackWorkspace workspace;
    const auto assetPath = workspace.base / "sample.raw";
    writeAsset(assetPath, "same-length-original");
    auto source = divisi::Repository::create(workspace.source, divisi::make_demo_project());
    const auto revision = addAssetRevision(source, assetPath, "Corrupt asset fixture");
    const auto assetHash = source.loadRevision(revision.id).assets.front().contentHash;
    source.close();

    writeAsset(workspace.source / "assets" / assetHash, "same-length-tampered");
    divisi::PackOptions strict;
    strict.revisions = {revision.id};
    CHECK_THROWS((void)divisi::createPack(workspace.source, workspace.pack, strict));
    CHECK_FALSE(std::filesystem::exists(workspace.pack));
    std::filesystem::remove(workspace.source / "assets" / assetHash);
    const auto missingPack = workspace.base / "missing.divisipack";
    CHECK_THROWS((void)divisi::createPack(workspace.source, missingPack, strict));
    CHECK_FALSE(std::filesystem::exists(missingPack));

    strict.allowMissingAssets = true;
    const auto nonPortable = divisi::createPack(workspace.source, workspace.pack, strict);
    CHECK_FALSE(nonPortable.portable);
    REQUIRE(nonPortable.unbundledAssets.size() == 1);
    CHECK(nonPortable.unbundledAssets.front().reason == "missing-or-sha256-mismatch");
    CHECK_THROWS((void)divisi::unpackPack(workspace.pack, workspace.unpacked));
    CHECK_FALSE(std::filesystem::exists(workspace.unpacked));

    divisi::UnpackOptions allow;
    allow.allowMissingAssets = true;
    const auto imported = divisi::unpackPack(workspace.pack, workspace.unpacked, allow);
    CHECK_FALSE(imported.portable);
    auto restored = divisi::Repository::open(workspace.unpacked);
    CHECK_FALSE(restored.verifyAsset(assetHash));
}

TEST_CASE("Pack never follows external asset URIs and reports unhashable dependencies") {
    PackWorkspace workspace;
    auto source = divisi::Repository::create(workspace.source, divisi::make_demo_project());
    auto project = source.loadRevision(source.head().headRevision);
    divisi::Asset external;
    external.id = "external.asset";
    external.uri = (workspace.base / "outside-user-file.wav").string();
    external.mediaType = "audio/wav";
    project.assets.push_back(external);
    const auto committed = source.commit("main", source.head().headRevision, project,
                                         divisi::CommitInfo{"User", "External", {}});
    divisi::PackOptions options;
    options.revisions = {committed.id};
    CHECK_THROWS((void)divisi::createPack(workspace.source, workspace.pack, options));
    CHECK_FALSE(std::filesystem::exists(workspace.pack));
    options.allowMissingAssets = true;
    const auto packed = divisi::createPack(workspace.source, workspace.pack, options);
    CHECK_FALSE(packed.portable);
    REQUIRE(packed.unbundledAssets.size() == 1);
    CHECK(packed.unbundledAssets.front().reason == "external-or-unhashed-reference");
    divisi::UnpackOptions allow;
    allow.allowMissingAssets = true;
    (void)divisi::unpackPack(workspace.pack, workspace.unpacked, allow);
    auto restored = divisi::Repository::open(workspace.unpacked);
    CHECK(restored.loadRevision(restored.head().headRevision).assets.front().uri.empty());
}

TEST_CASE("Unpack rejects unknown formats, unsafe TAR members, and expansion over limits atomically") {
    PackWorkspace workspace;
    writeRawPack(workspace.pack, "manifest.json", "not a valid pack manifest");
    CHECK_THROWS((void)divisi::unpackPack(workspace.pack, workspace.unpacked));
    CHECK_FALSE(std::filesystem::exists(workspace.unpacked));

    std::filesystem::remove(workspace.pack);
    writeRawPackEntries(workspace.pack, {
        {"manifest.json", R"({"format":"divisipack","format_version":999})"},
        {"project.json", R"({"formatVersion":1,"projectId":"demo","name":"Unknown","projectSchemaVersion":1,"defaultBranch":"main"})"},
    });
    CHECK_THROWS((void)divisi::unpackPack(workspace.pack, workspace.unpacked));
    CHECK_FALSE(std::filesystem::exists(workspace.unpacked));

    std::filesystem::remove(workspace.pack);
    writeRawPack(workspace.pack, "../escape", "payload");
    CHECK_THROWS((void)divisi::unpackPack(workspace.pack, workspace.unpacked));
    CHECK_FALSE(std::filesystem::exists(workspace.unpacked));
    CHECK_FALSE(std::filesystem::exists(workspace.base / "escape"));

    std::filesystem::remove(workspace.pack);
    auto source = divisi::Repository::create(workspace.source, divisi::make_demo_project());
    divisi::PackOptions packOptions;
    (void)divisi::createPack(workspace.source, workspace.pack, packOptions);
    divisi::UnpackOptions limits;
    limits.limits.maxEntryBytes = 8;
    CHECK_THROWS((void)divisi::unpackPack(workspace.pack, workspace.unpacked, limits));
    CHECK_FALSE(std::filesystem::exists(workspace.unpacked));
}
