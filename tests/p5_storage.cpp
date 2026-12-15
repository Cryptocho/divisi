#include <divisi/journal.hpp>
#include <divisi/pack.hpp>
#include <divisi/session.hpp>

#include "p5_fixture.hpp"

#include <doctest/doctest.h>
#include <archive.h>
#include <archive_entry.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <iterator>
#include <stdexcept>
#include <functional>
#include <memory>
#include <vector>



#include <atomic>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>
#include <unistd.h>
#include <utility>
#include <tuple>


namespace {

struct StorageWorkspace {
    std::filesystem::path base;
    std::filesystem::path repository;
    std::filesystem::path pack;
    std::filesystem::path unpacked;
    std::filesystem::path clone;
    std::filesystem::path snapshotPack;
    std::filesystem::path snapshotUnpacked;

    StorageWorkspace() {
        static std::atomic<unsigned> sequence{};
        base = std::filesystem::temp_directory_path() /
            ("divisi-p5-storage-" + std::to_string(static_cast<long long>(::getpid())) + "-" +
             std::to_string(sequence.fetch_add(1)));
        std::filesystem::create_directories(base);
        repository = base / "source.divisi";
        pack = base / "source.divisipack";
        snapshotPack = base / "current.divisipack";
        unpacked = base / "unpacked.divisi";
        snapshotUnpacked = base / "current-unpacked.divisi";
        clone = base / "clone.divisi";
    }

    ~StorageWorkspace() {
        std::error_code ignored;
        std::filesystem::remove_all(base, ignored);
    }
};

void writeFile(const std::filesystem::path& path, std::string_view bytes) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    file.close();
    if (!file) throw std::runtime_error("could not write synthetic storage fixture");
}

std::string readFile(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}

divisi::RevisionInfo commitStateReference(divisi::Repository& repository,
                                          std::string hash,
                                          std::string label) {
    const auto head = repository.head();
    auto project = repository.loadRevision(head.headRevision);
    auto* device = divisi::findDevice(project, "device.p5.synthetic.effect");
    if (!device || !device->external) throw std::runtime_error("synthetic external binding is missing");
    if (hash.empty()) device->external->stateHash.reset();
    else device->external->stateHash = std::move(hash);
    return repository.commit("main", head.headRevision, std::move(project),
                             divisi::CommitInfo{"P5Storage", std::move(label), {}});
}

divisi::Project makeLegacyV2Project() {
    using namespace divisi;
    const auto pcm = test::p5::syntheticPcm();
    Project project;
    project.id = "project.p5.storage.legacy.v2";
    project.name = "Synthetic legacy freeze";
    project.sampleRate = test::p5::SyntheticPcm::sampleRate;

    Track source;
    source.id = "track.p5.storage.legacy.audio";
    source.name = "Synthetic legacy source";
    source.kind = TrackKind::audio;
    source.outputId = "track.p5.storage.legacy.master";
    Track master;
    master.id = "track.p5.storage.legacy.master";
    master.name = "Synthetic legacy master";
    master.kind = TrackKind::master;

    Asset frozenAsset;
    frozenAsset.id = "asset.p5.storage.legacy.freeze";
    frozenAsset.contentHash = pcm.contentHash;
    frozenAsset.mediaType = "audio/pcm;format=float32le";
    frozenAsset.uri = "assets/p5.storage.legacy.freeze";
    frozenAsset.sampleRate = test::p5::SyntheticPcm::sampleRate;
    frozenAsset.channels = test::p5::SyntheticPcm::channels;
    frozenAsset.frames = pcm.frames();

    TrackFreeze freeze;
    freeze.schemaVersion = legacyTrackFreezeSchemaVersion;
    freeze.assetId = frozenAsset.id;
    freeze.contentHash = pcm.contentHash;
    freeze.sourceRevision = "revision.p5.storage.legacy";
    freeze.dependencyHash = test::p5::sha256("synthetic legacy dependency identity");
    freeze.sampleRate = test::p5::SyntheticPcm::sampleRate;
    freeze.programEndFrame = pcm.frames();
    source.preFaderFreeze = freeze;
    project.tracks = {source, master};
    project.assets.push_back(frozenAsset);
    return project;
}

using PackEntries = std::vector<std::pair<std::string, std::string>>;

PackEntries readPackEntries(const std::filesystem::path& path) {
    archive* raw = archive_read_new();
    if (!raw) throw std::runtime_error("could not allocate synthetic pack reader");
    std::unique_ptr<archive, decltype(&archive_read_free)> reader(raw, &archive_read_free);
    if (archive_read_support_filter_zstd(reader.get()) != ARCHIVE_OK ||
        archive_read_support_format_tar(reader.get()) != ARCHIVE_OK ||
        archive_read_open_filename(reader.get(), path.c_str(), 64 * 1024) != ARCHIVE_OK) {
        throw std::runtime_error("could not open synthetic pack archive");
    }
    PackEntries entries;
    archive_entry* entry = nullptr;
    for (;;) {
        const int status = archive_read_next_header(reader.get(), &entry);
        if (status == ARCHIVE_EOF) break;
        if (status != ARCHIVE_OK) throw std::runtime_error("could not read synthetic pack header");
        const char* name = archive_entry_pathname_utf8(entry);
        if (!name) name = archive_entry_pathname(entry);
        if (!name) throw std::runtime_error("synthetic pack member has no path");
        std::string bytes;
        char buffer[64 * 1024];
        for (;;) {
            const la_ssize_t count = archive_read_data(reader.get(), buffer, sizeof(buffer));
            if (count < 0) throw std::runtime_error("could not read synthetic pack member");
            if (count == 0) break;
            bytes.append(buffer, static_cast<std::size_t>(count));
        }
        entries.emplace_back(name, std::move(bytes));
    }
    if (archive_read_close(reader.get()) != ARCHIVE_OK) {
        throw std::runtime_error("could not close synthetic pack reader");
    }
    return entries;
}

void writePackEntries(const std::filesystem::path& path, const PackEntries& entries) {
    archive* raw = archive_write_new();
    if (!raw) throw std::runtime_error("could not allocate synthetic pack writer");
    std::unique_ptr<archive, decltype(&archive_write_free)> writer(raw, &archive_write_free);
    if (archive_write_add_filter_zstd(writer.get()) != ARCHIVE_OK ||
        archive_write_set_format_pax_restricted(writer.get()) != ARCHIVE_OK ||
        archive_write_set_format_option(writer.get(), "pax", "hdrcharset", "BINARY") != ARCHIVE_OK ||
        archive_write_open_filename(writer.get(), path.c_str()) != ARCHIVE_OK) {
        throw std::runtime_error("could not open synthetic pack writer");
    }
    for (const auto& [name, bytes] : entries) {
        archive_entry* entry = archive_entry_new();
        if (!entry) throw std::runtime_error("could not allocate synthetic pack entry");
        archive_entry_set_pathname(entry, name.c_str());
        archive_entry_set_filetype(entry, AE_IFREG);
        archive_entry_set_perm(entry, 0600);
        archive_entry_set_size(entry, static_cast<la_int64_t>(bytes.size()));
        if (archive_write_header(writer.get(), entry) != ARCHIVE_OK) {
            archive_entry_free(entry);
            throw std::runtime_error("could not write synthetic pack header");
        }
        std::size_t offset = 0;
        while (offset < bytes.size()) {
            const la_ssize_t count = archive_write_data(
                writer.get(), bytes.data() + offset, bytes.size() - offset);
            if (count <= 0) {
                archive_entry_free(entry);
                throw std::runtime_error("could not write synthetic pack member");
            }
            offset += static_cast<std::size_t>(count);
        }
        archive_entry_free(entry);
    }
    if (archive_write_close(writer.get()) != ARCHIVE_OK) {
        throw std::runtime_error("could not close synthetic pack writer");
    }
}

void writePackEntriesWithLargeDeclaredMember(const std::filesystem::path& path,
                                             const PackEntries& entries,
                                             std::string_view target,
                                             std::uint64_t declaredSize) {
    archive* raw = archive_write_new();
    if (!raw) throw std::runtime_error("could not allocate oversized synthetic pack writer");
    std::unique_ptr<archive, decltype(&archive_write_free)> writer(raw, &archive_write_free);
    if (archive_write_add_filter_zstd(writer.get()) != ARCHIVE_OK ||
        archive_write_set_format_pax_restricted(writer.get()) != ARCHIVE_OK ||
        archive_write_set_format_option(writer.get(), "pax", "hdrcharset", "BINARY") != ARCHIVE_OK ||
        archive_write_open_filename(writer.get(), path.c_str()) != ARCHIVE_OK) {
        throw std::runtime_error("could not open oversized synthetic pack writer");
    }
    for (const auto& [name, bytes] : entries) {
        archive_entry* entry = archive_entry_new();
        if (!entry) throw std::runtime_error("could not allocate oversized pack entry");
        archive_entry_set_pathname(entry, name.c_str());
        archive_entry_set_filetype(entry, AE_IFREG);
        archive_entry_set_perm(entry, 0600);
        const bool largeMember = std::string_view(name) == target;
        archive_entry_set_size(entry, static_cast<la_int64_t>(
            largeMember ? declaredSize : bytes.size()));
        if (archive_write_header(writer.get(), entry) != ARCHIVE_OK) {
            archive_entry_free(entry);
            throw std::runtime_error("could not write oversized pack header");
        }
        if (largeMember) {
            std::array<char, 64 * 1024> zeros{};
            std::uint64_t remaining = declaredSize;
            while (remaining > 0) {
                const std::size_t amount = static_cast<std::size_t>(
                    std::min<std::uint64_t>(remaining, zeros.size()));
                const la_ssize_t count = archive_write_data(writer.get(), zeros.data(), amount);
                if (count <= 0) {
                    archive_entry_free(entry);
                    throw std::runtime_error("could not write oversized pack payload");
                }
                remaining -= static_cast<std::uint64_t>(count);
            }
        } else {
            std::size_t offset = 0;
            while (offset < bytes.size()) {
                const la_ssize_t count = archive_write_data(
                    writer.get(), bytes.data() + offset, bytes.size() - offset);
                if (count <= 0) {
                    archive_entry_free(entry);
                    throw std::runtime_error("could not write oversized pack member");
                }
                offset += static_cast<std::size_t>(count);
            }
        }
        archive_entry_free(entry);
    }
    if (archive_write_close(writer.get()) != ARCHIVE_OK) {
        throw std::runtime_error("could not close oversized synthetic pack writer");
    }
}

void rewritePackManifest(const std::filesystem::path& path,
                         const std::function<void(nlohmann::json&)>& edit) {
    auto entries = readPackEntries(path);
    const auto manifest = std::find_if(entries.begin(), entries.end(), [](const auto& entry) {
        return entry.first == "manifest.json";
    });
    if (manifest == entries.end()) throw std::runtime_error("synthetic pack has no manifest");
    auto json = nlohmann::json::parse(manifest->second);
    edit(json);
    manifest->second = json.dump() + "\n";
    writePackEntries(path, entries);
}

} // namespace

TEST_CASE("P5 storage: v3 state binding survives durable open and structured undo") {
    using namespace divisi;
    StorageWorkspace workspace;
    const std::string bytes("\0\1saved\0state\377", 14);
    auto repository = Repository::create(workspace.repository, test::p5::makeProject(false, false));
    const auto stored = repository.storePluginState(bytes);
    CHECK(stored.sha256 == test::p5::sha256(bytes));
    CHECK(stored.sizeBytes == bytes.size());

    const auto stateRevision = commitStateReference(repository, stored.sha256, "Attach inert state");
    CHECK(snapshotSchemaVersion(repository.loadRevision(stateRevision.id)) == 3);
    const auto editHead = repository.head().headRevision;
    auto edited = repository.loadRevision(editHead);
    edited.name = "Synthetic binding after edit";
    const auto edit = repository.commit("main", editHead, std::move(edited),
                                        CommitInfo{"P5Storage", "Edit project name", {}});
    auto undoProject = repository.loadRevision(stateRevision.id);
    const auto undo = repository.commit("main", edit.id, std::move(undoProject),
        CommitInfo{"P5Storage", "Undo project name", {}, "undo", edit.id});
    CHECK(repository.revision(undo.id).historyAction == "undo");
    CHECK(repository.loadRevision(undo.id).devices.front().external->stateHash == stored.sha256);

    // The detached reader may inspect trusted local bytes while the writer is open.
    auto reader = SnapshotReader::open(workspace.repository);
    const auto readWhileWriting = reader.readPluginState(stored.sha256);
    CHECK(readWhileWriting.status == PluginStateStatus::available);
    CHECK(readWhileWriting.bytes == bytes);
    CHECK(reader.verifyPluginState(stored.sha256));
    reader.close();
    repository.close();

    auto session = Session::open(workspace.repository);
    const Project reopened = session->snapshot(ClientContext::trustedStudio());
    CHECK(snapshotSchemaVersion(reopened) == 3);
    REQUIRE(reopened.devices.size() == 1);
    REQUIRE(reopened.devices.front().external.has_value());
    CHECK(reopened.devices.front().external->stateHash == stored.sha256);
    session.reset();
    const auto reopenedRepository = Repository::open(workspace.repository);
    CHECK(reopenedRepository.loadRevision(undo.id).devices.front().external->stateHash == stored.sha256);
}

TEST_CASE("P5 storage: immutable opaque state and historical references survive pack, unpack, and Save As") {
    using namespace divisi;
    StorageWorkspace workspace;
    std::string stateOne("\x7f" "ELF\0synthetic inert state", 26);
    const std::string stateTwo("second opaque state\0v2", 22);
    Project project = test::p5::makeProject(false, false);
    Automation automation;
    automation.id = "automation.p5.synthetic.wet";
    automation.target = ParameterAddress{"device.p5.synthetic.effect", "wet"};
    automation.points = {{MusicalTime{0, 1}, 0.25, {}}, {MusicalTime{1, 1}, 0.75, {}}};
    project.automation.push_back(automation);
    auto repository = Repository::create(workspace.repository, std::move(project));
    const auto firstBlob = repository.storePluginState(stateOne);
    const auto firstRevision = commitStateReference(repository, firstBlob.sha256, "Attach first state");
    const auto secondBlob = repository.storePluginState(stateTwo);
    auto secondProject = repository.loadRevision(firstRevision.id);
    secondProject.devices.front().external->stateHash = secondBlob.sha256;
    secondProject.devices.front().external->version = "fixture-2";
    const auto secondRevision = repository.commit("main", firstRevision.id, std::move(secondProject),
        CommitInfo{"P5Storage", "Replace inert state reference", {}});
    auto undoProject = repository.loadRevision(firstRevision.id);
    (void)repository.commit("main", secondRevision.id, std::move(undoProject),
        CommitInfo{"P5Storage", "Undo state-reference edit", {}, "undo", secondRevision.id});
    repository.close();

    writeFile(workspace.repository / "notes" / "项目" / "readme.txt", "M2 user note\n");
    writeFile(workspace.repository / "scripts" / "user-script.lua", "-- inert user sidecar\n");
    writeFile(workspace.repository / "plugin-states" / "user" / "state-notes.bin",
              std::string_view("user auxiliary bytes\0", 21));
    const auto currentOnly = createPack(workspace.repository, workspace.snapshotPack);
    CHECK_FALSE(currentOnly.includesHistory);
    CHECK(currentOnly.portable);
    (void)unpackPack(workspace.snapshotPack, workspace.snapshotUnpacked);
    auto currentReader = SnapshotReader::open(workspace.snapshotUnpacked);
    CHECK(currentReader.readPluginState(firstBlob.sha256).status == PluginStateStatus::available);
    CHECK(currentReader.readPluginState(secondBlob.sha256).status == PluginStateStatus::missing);
    currentReader.close();

    PackOptions packOptions;
    packOptions.completeHistory = true;
    const auto packed = createPack(workspace.repository, workspace.pack, packOptions);
    CHECK(packed.includesHistory);
    CHECK(packed.portable);
    const auto unpacked = unpackPack(workspace.pack, workspace.unpacked);
    CHECK(unpacked.includesHistory);
    auto restored = Repository::open(workspace.unpacked);
    const auto restoredFirst = restored.readPluginState(firstBlob.sha256);
    const auto restoredSecond = restored.readPluginState(secondBlob.sha256);
    REQUIRE(restoredFirst.status == PluginStateStatus::available);
    REQUIRE(restoredSecond.status == PluginStateStatus::available);
    CHECK(restoredFirst.bytes == stateOne);
    CHECK(restoredSecond.bytes == stateTwo);
    const auto restoredSecondRevision = restored.loadRevision(secondRevision.id);
    REQUIRE(restoredSecondRevision.devices.front().external.has_value());
    CHECK(restoredSecondRevision.devices.front().external->stateHash == secondBlob.sha256);
    CHECK(restoredSecondRevision.devices.front().external->version == "fixture-2");
    const auto restoredHead = restored.loadRevision(restored.head().headRevision);
    REQUIRE(restoredHead.automation.size() == 1);
    CHECK(restoredHead.automation.front().id == automation.id);
    CHECK(restoredHead.automation.front().target == automation.target);
    REQUIRE(restoredHead.automation.front().points.size() == 2);
    CHECK(restoredHead.automation.front().points[1].value == doctest::Approx(0.75));
    CHECK(readFile(workspace.unpacked / "notes" / "项目" / "readme.txt") == "M2 user note\n");
    CHECK(readFile(workspace.unpacked / "scripts" / "user-script.lua") == "-- inert user sidecar\n");
    CHECK(readFile(workspace.unpacked / "plugin-states" / "user" / "state-notes.bin") ==
          std::string("user auxiliary bytes\0", 21));
    restored.close();

    const std::string unexpectedBytes = "unreferenced synthetic plugin state";
    const std::string unexpectedHash = test::p5::sha256(unexpectedBytes);
    const auto maliciousPack = workspace.base / "unexpected-state.divisipack";
    auto maliciousEntries = readPackEntries(workspace.pack);
    const auto manifestEntry = std::find_if(maliciousEntries.begin(), maliciousEntries.end(),
        [](const auto& entry) { return entry.first == "manifest.json"; });
    REQUIRE(manifestEntry != maliciousEntries.end());
    auto manifestJson = nlohmann::json::parse(manifestEntry->second);
    manifestJson["project_files"].push_back({
        {"path", "plugin-states/" + unexpectedHash},
        {"sha256", unexpectedHash},
        {"size", unexpectedBytes.size()}});
    manifestEntry->second = manifestJson.dump() + "\n";
    maliciousEntries.emplace_back("project-files/plugin-states/" + unexpectedHash, unexpectedBytes);
    writePackEntries(maliciousPack, maliciousEntries);
    const auto unexpectedDestination = workspace.base / "unexpected-state.divisi";
    CHECK_THROWS_AS((void)unpackPack(maliciousPack, unexpectedDestination), JournalError);
    CHECK_FALSE(std::filesystem::exists(unexpectedDestination));


    auto session = Session::open(workspace.repository);
    const auto saveAs = session->saveAs(workspace.clone, ClientContext::trustedStudio(), true);
    REQUIRE(saveAs.ok);
    session.reset();
    auto cloneReader = SnapshotReader::open(workspace.clone);
    CHECK(cloneReader.readPluginState(firstBlob.sha256).bytes == stateOne);
    CHECK(cloneReader.readPluginState(secondBlob.sha256).bytes == stateTwo);
    const auto clonedHead = cloneReader.loadRevision(cloneReader.head().headRevision);
    const auto clonedSecondRevision = cloneReader.loadRevision(secondRevision.id);
    REQUIRE(clonedSecondRevision.devices.front().external.has_value());
    CHECK(clonedSecondRevision.devices.front().external->stateHash == secondBlob.sha256);
    CHECK(clonedSecondRevision.devices.front().external->version == "fixture-2");
    REQUIRE(clonedHead.automation.size() == 1);
    CHECK(clonedHead.automation.front().id == automation.id);
    CHECK(clonedHead.automation.front().target == automation.target);
    REQUIRE(clonedHead.automation.front().points.size() == 2);
    CHECK(clonedHead.automation.front().points[1].value == doctest::Approx(0.75));
    cloneReader.close();
    CHECK(readFile(workspace.clone / "notes" / "项目" / "readme.txt") == "M2 user note\n");
    CHECK(readFile(workspace.clone / "scripts" / "user-script.lua") == "-- inert user sidecar\n");
    CHECK(readFile(workspace.clone / "plugin-states" / "user" / "state-notes.bin") ==
          std::string("user auxiliary bytes\0", 21));
}

TEST_CASE("P5 storage: share packs ignore opaque state outside the selected snapshot and cap state blobs") {
    using namespace divisi;
    StorageWorkspace workspace;
    auto repository = Repository::create(workspace.repository, test::p5::makeProject(false, false));
    const std::string stateBytes = "state referenced only from another branch";
    const auto stored = repository.storePluginState(stateBytes);
    const auto mainHead = repository.head();
    const auto other = repository.createBranch("other", mainHead.headRevision, "P5Storage");
    auto otherProject = repository.loadRevision(other.headRevision);
    otherProject.devices.front().external->stateHash = stored.sha256;
    (void)repository.commit("other", other.headRevision, std::move(otherProject),
        CommitInfo{"P5Storage", "Reference state from other branch", {}});
    repository.close();

    PackOptions omitSidecars;
    omitSidecars.includeProjectFiles = false;
    const auto packed = createPack(workspace.repository, workspace.pack, omitSidecars);
    CHECK(packed.portable);
    CHECK(packed.unbundledFiles.empty());
    const auto members = readPackEntries(workspace.pack);
    CHECK(std::none_of(members.begin(), members.end(), [](const auto& entry) {
        return entry.first.starts_with("project-files/");
    }));

    StorageWorkspace oversizedWorkspace;
    Project oversizedProject = test::p5::makeProject(false, false);
    const std::string oversizedHash(64, 'a');
    oversizedProject.devices.front().external->stateHash = oversizedHash;
    auto oversizedRepository = Repository::create(
        oversizedWorkspace.repository, std::move(oversizedProject));
    oversizedRepository.close();
    const auto oversizedState = oversizedWorkspace.repository / "plugin-states" / oversizedHash;
    writeFile(oversizedState, "");
    std::filesystem::permissions(oversizedState,
        std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
        std::filesystem::perm_options::replace);
    std::filesystem::resize_file(oversizedState, 64ULL * 1024 * 1024 + 1);
    bool rejectedForStateSize = false;
    try {
        (void)createPack(oversizedWorkspace.repository,
            oversizedWorkspace.base / "oversized.divisipack");
    } catch (const JournalError& error) {
        rejectedForStateSize =
            std::string(error.what()).find("plugin-state blob exceeds its configured size limit") !=
            std::string::npos;
    }
    CHECK(rejectedForStateSize);

    StorageWorkspace unpackWorkspace;
    auto unpackRepository = Repository::create(
        unpackWorkspace.repository, test::p5::makeProject(false, false));
    const auto smallState = unpackRepository.storePluginState("small referenced state");
    (void)commitStateReference(unpackRepository, smallState.sha256, "Attach small state");
    unpackRepository.close();
    (void)createPack(unpackWorkspace.repository, unpackWorkspace.pack);
    auto maliciousEntries = readPackEntries(unpackWorkspace.pack);
    auto manifestEntry = std::find_if(maliciousEntries.begin(), maliciousEntries.end(),
        [](const auto& entry) { return entry.first == "manifest.json"; });
    REQUIRE(manifestEntry != maliciousEntries.end());
    auto manifestJson = nlohmann::json::parse(manifestEntry->second);
    const std::string statePath = "plugin-states/" + smallState.sha256;
    auto stateRecord = std::find_if(manifestJson["project_files"].begin(),
                                    manifestJson["project_files"].end(),
        [&](const auto& entry) { return entry.at("path") == statePath; });
    REQUIRE(stateRecord != manifestJson["project_files"].end());
    constexpr std::uint64_t tooLargeState = 64ULL * 1024 * 1024 + 1;
    stateRecord->at("size") = tooLargeState;
    manifestEntry->second = manifestJson.dump() + "\n";
    const auto stateMember = "project-files/" + statePath;
    const auto oversizedPack = unpackWorkspace.base / "oversized-unpack.divisipack";
    writePackEntriesWithLargeDeclaredMember(
        oversizedPack, maliciousEntries, stateMember, tooLargeState);
    bool rejectedUnpackForStateSize = false;
    try {
        (void)unpackPack(oversizedPack, unpackWorkspace.unpacked);
    } catch (const JournalError& error) {
        rejectedUnpackForStateSize =
            std::string(error.what()).find("configured per-entry size limit") !=
            std::string::npos;
    }
    CHECK(rejectedUnpackForStateSize);
    CHECK_FALSE(std::filesystem::exists(unpackWorkspace.unpacked));

    StorageWorkspace saveAsWorkspace;
    auto saveAsRepository = Repository::create(
        saveAsWorkspace.repository, test::p5::makeProject(false, false));
    saveAsRepository.close();
    const std::string orphanHash(64, 'b');
    const auto orphanState = saveAsWorkspace.repository / "plugin-states" / orphanHash;
    writeFile(orphanState, "");
    std::filesystem::permissions(orphanState,
        std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
        std::filesystem::perm_options::replace);
    std::filesystem::resize_file(orphanState, 64ULL * 1024 * 1024 + 1);
    cloneRepository(saveAsWorkspace.repository, saveAsWorkspace.clone);
    CHECK_FALSE(std::filesystem::exists(saveAsWorkspace.clone / "plugin-states" / orphanHash));
}

TEST_CASE("P5 storage: legacy pack manifest sidecar extensions remain optional") {
    using namespace divisi;
    StorageWorkspace workspace;
    Project legacy;
    legacy.id = "project.p5.storage.legacy-pack";
    legacy.name = "Legacy optional sidecar manifest";
    auto repository = Repository::create(workspace.repository, legacy);
    repository.close();
    (void)createPack(workspace.repository, workspace.pack);
    rewritePackManifest(workspace.pack, [](nlohmann::json& manifest) {
        manifest.erase("project_files");
        manifest.erase("unbundled_files");
    });
    const auto report = unpackPack(workspace.pack, workspace.unpacked);
    CHECK(report.portable);
    auto restored = Repository::open(workspace.unpacked);
    CHECK(restored.loadRevision(restored.head().headRevision).name == legacy.name);
    restored.close();
}

TEST_CASE("P5 storage: missing and corrupt blobs are diagnostics, not replacements") {
    using namespace divisi;
    StorageWorkspace workspace;
    auto repository = Repository::create(workspace.repository, test::p5::makeProject(true, false));
    const auto referencedHash = *repository.loadRevision(repository.head().headRevision)
                                     .devices.front().external->stateHash;
    const auto missing = repository.readPluginState(referencedHash);
    CHECK(missing.status == PluginStateStatus::missing);
    CHECK_FALSE(missing.diagnostic.empty());
    repository.close();

    CHECK_THROWS((void)createPack(workspace.repository, workspace.pack));
    PackOptions allowMissing;
    allowMissing.allowMissingAssets = true;
    const auto report = createPack(workspace.repository, workspace.pack, allowMissing);
    CHECK_FALSE(report.portable);
    REQUIRE(std::find_if(report.unbundledFiles.begin(), report.unbundledFiles.end(),
        [](const PackFileOmission& item) { return item.reason == "missing-plugin-state" && item.count == 1; }) !=
        report.unbundledFiles.end());
    CHECK_THROWS((void)unpackPack(workspace.pack, workspace.unpacked));
    UnpackOptions unpackMissing;
    unpackMissing.allowMissingAssets = true;
    (void)unpackPack(workspace.pack, workspace.unpacked, unpackMissing);
    auto restored = SnapshotReader::open(workspace.unpacked);
    const auto restoredMissing = restored.readPluginState(referencedHash);
    CHECK(restoredMissing.status == PluginStateStatus::missing);
    CHECK_FALSE(restoredMissing.diagnostic.empty());
    restored.close();

    StorageWorkspace corruptWorkspace;
    auto corruptRepository = Repository::create(corruptWorkspace.repository,
                                                 test::p5::makeProject(false, false));
    const std::string originalBytes = "original immutable state bytes";
    const auto original = corruptRepository.storePluginState(originalBytes);
    (void)commitStateReference(corruptRepository, original.sha256, "Attach corruptible fixture state");
    corruptRepository.close();
    writeFile(corruptWorkspace.repository / "plugin-states" / original.sha256,
              "tampered state bytes of another size");
    auto damagedRepository = Repository::open(corruptWorkspace.repository);
    const auto damaged = damagedRepository.readPluginState(original.sha256);
    CHECK(damaged.status == PluginStateStatus::corrupt);
    CHECK_FALSE(damaged.diagnostic.empty());
    CHECK_THROWS((void)damagedRepository.storePluginState(originalBytes));
    CHECK(damagedRepository.readPluginState(original.sha256).status == PluginStateStatus::corrupt);
    damagedRepository.close();
    CHECK_THROWS((void)createPack(corruptWorkspace.repository, corruptWorkspace.pack));
    CHECK(readFile(corruptWorkspace.repository / "plugin-states" / original.sha256) ==
          "tampered state bytes of another size");
}

TEST_CASE("P5 storage: traversal keys are rejected while bytes remain opaque and legacy wire is passthrough") {
    using namespace divisi;
    StorageWorkspace workspace;
    auto repository = Repository::create(workspace.repository, test::p5::makeProject(false, false));
    CHECK_THROWS_AS((void)repository.readPluginState("../outside"), JournalError);
    const std::string hostileBytes = "../../outside/should-remain-data";
    const auto stored = repository.storePluginState(hostileBytes);
    CHECK(repository.readPluginState(stored.sha256).bytes == hostileBytes);
    CHECK_FALSE(std::filesystem::exists(workspace.base / "outside"));
    const auto outside = workspace.base / "outside";
    std::filesystem::create_directories(outside);
    std::filesystem::rename(workspace.repository / "plugin-states",
                            workspace.repository / "plugin-states-saved");
    std::filesystem::create_directory_symlink(outside, workspace.repository / "plugin-states");
    CHECK(repository.readPluginState(stored.sha256).status == PluginStateStatus::corrupt);
    const std::string blockedBytes = "must not follow the plugin-states symlink";
    CHECK_THROWS_AS((void)repository.storePluginState(blockedBytes), JournalError);
    CHECK_FALSE(std::filesystem::exists(outside / test::p5::sha256(blockedBytes)));
    repository.close();
    std::filesystem::remove(workspace.repository / "plugin-states");
    std::filesystem::rename(workspace.repository / "plugin-states-saved",
                            workspace.repository / "plugin-states");

    Project legacyV1;
    legacyV1.id = "project.p5.storage.legacy.v1";
    const std::string v1Bytes = encodeProject(legacyV1);
    CHECK(snapshotSchemaVersion(legacyV1) == 1);
    CHECK(encodeProject(decodeProject(v1Bytes)) == v1Bytes);

    Project legacyV2 = makeLegacyV2Project();
    const std::string v2Bytes = encodeProject(legacyV2);
    CHECK(snapshotSchemaVersion(legacyV2) == 2);
    CHECK(encodeProject(decodeProject(v2Bytes)) == v2Bytes);
    for (const auto& [name, project, expectedVersion] : {
             std::tuple<std::string, Project, std::uint32_t>{"legacy-v1", legacyV1, 1},
             std::tuple<std::string, Project, std::uint32_t>{"legacy-v2", legacyV2, 2}}) {
        const auto root = workspace.base / (name + ".divisi");
        auto legacy = Repository::create(root, project);
        const auto durable = encodeProject(legacy.loadRevision(legacy.head().headRevision));
        legacy.close();
        auto reopened = Repository::open(root);
        const Project roundtrip = reopened.loadRevision(reopened.head().headRevision);
        CHECK(snapshotSchemaVersion(roundtrip) == expectedVersion);
        CHECK(encodeProject(roundtrip) == durable);
        reopened.close();
    }
}
