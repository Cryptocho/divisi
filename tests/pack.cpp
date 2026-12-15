#include <divisi/demo.hpp>
#include <divisi/journal.hpp>
#include <divisi/pack.hpp>
#include <divisi/session.hpp>

#include <archive.h>
#include <archive_entry.h>
#include <openssl/evp.h>
#include <sqlite3.h>
#include <doctest/doctest.h>
#include <nlohmann/json.hpp>
#include <algorithm>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>
#include <iterator>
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

std::string peImageWithHeaderAt(std::uint32_t offset) {
    std::string bytes(static_cast<std::size_t>(offset) + 4, '\0');
    bytes[0] = 'M';
    bytes[1] = 'Z';
    bytes[0x3c] = static_cast<char>(offset & 0xffU);
    bytes[0x3d] = static_cast<char>((offset >> 8) & 0xffU);
    bytes[0x3e] = static_cast<char>((offset >> 16) & 0xffU);
    bytes[0x3f] = static_cast<char>((offset >> 24) & 0xffU);
    const auto signatureOffset = static_cast<std::size_t>(offset);
    bytes[signatureOffset] = 'P';
    bytes[signatureOffset + 1] = 'E';
    return bytes;
}

std::string sha256Hex(std::string_view bytes) {
    unsigned char digest[EVP_MAX_MD_SIZE]{};
    unsigned int size = 0;
    REQUIRE(EVP_Digest(bytes.data(), bytes.size(), digest, &size, EVP_sha256(), nullptr) == 1);
    REQUIRE(size == 32);
    static constexpr char hex[] = "0123456789abcdef";
    std::string result;
    result.reserve(64);
    for (unsigned int index = 0; index < size; ++index) {
        result.push_back(hex[digest[index] >> 4]);
        result.push_back(hex[digest[index] & 0x0f]);
    }
    return result;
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

void removeBranchForTest(const std::filesystem::path& repositoryRoot, std::string_view branchName) {
    sqlite3* database = nullptr;
    REQUIRE(sqlite3_open_v2((repositoryRoot / "history.sqlite").c_str(), &database,
                            SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
    sqlite3_stmt* statement = nullptr;
    REQUIRE(sqlite3_prepare_v2(database, "DELETE FROM branches WHERE name=?1", -1,
                               &statement, nullptr) == SQLITE_OK);
    REQUIRE(sqlite3_bind_text(statement, 1, branchName.data(), static_cast<int>(branchName.size()),
                              SQLITE_TRANSIENT) == SQLITE_OK);
    REQUIRE(sqlite3_step(statement) == SQLITE_DONE);
    CHECK(sqlite3_changes(database) == 1);
    REQUIRE(sqlite3_finalize(statement) == SQLITE_OK);
    REQUIRE(sqlite3_close(database) == SQLITE_OK);
}

void writeRawPackEntries(const std::filesystem::path& path,
                         const std::vector<std::pair<std::string, std::string>>& members) {
    archive* writer = archive_write_new();
    REQUIRE(writer != nullptr);
    REQUIRE(archive_write_add_filter_zstd(writer) == ARCHIVE_OK);
    REQUIRE(archive_write_set_format_pax_restricted(writer) == ARCHIVE_OK);
    REQUIRE(archive_write_set_format_option(writer, "pax", "hdrcharset", "BINARY") == ARCHIVE_OK);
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
const char* archivePathname(archive_entry* entry) {
    const char* path = archive_entry_pathname_utf8(entry);
    return path ? path : archive_entry_pathname(entry);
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
        names.emplace_back(archivePathname(entry));
        archive_read_data_skip(reader);
    }
    REQUIRE(archive_read_close(reader) == ARCHIVE_OK);
    archive_read_free(reader);
    return names;
}

std::vector<std::pair<std::string, std::string>> rawPackEntries(const std::filesystem::path& path) {
    archive* reader = archive_read_new();
    REQUIRE(reader != nullptr);
    REQUIRE(archive_read_support_filter_zstd(reader) == ARCHIVE_OK);
    REQUIRE(archive_read_support_format_tar(reader) == ARCHIVE_OK);
    REQUIRE(archive_read_open_filename(reader, path.c_str(), 64 * 1024) == ARCHIVE_OK);
    std::vector<std::pair<std::string, std::string>> members;
    archive_entry* entry = nullptr;
    for (;;) {
        const int status = archive_read_next_header(reader, &entry);
        if (status == ARCHIVE_EOF) break;
        REQUIRE(status == ARCHIVE_OK);
        const char* rawName = archivePathname(entry);
        REQUIRE(rawName != nullptr);
        std::string contents;
        char buffer[4096];
        la_ssize_t count = 0;
        while ((count = archive_read_data(reader, buffer, sizeof(buffer))) > 0) {
            contents.append(buffer, static_cast<std::size_t>(count));
        }
        REQUIRE(count == 0);
        members.emplace_back(rawName, std::move(contents));
    }
    REQUIRE(archive_read_close(reader) == ARCHIVE_OK);
    archive_read_free(reader);
    return members;
}

std::string archivedText(const std::filesystem::path& path, std::string_view targetName) {
    archive* reader = archive_read_new();
    REQUIRE(reader != nullptr);
    REQUIRE(archive_read_support_filter_zstd(reader) == ARCHIVE_OK);
    REQUIRE(archive_read_support_format_tar(reader) == ARCHIVE_OK);
    REQUIRE(archive_read_open_filename(reader, path.c_str(), 64 * 1024) == ARCHIVE_OK);
    std::string contents;
    archive_entry* entry = nullptr;
    for (;;) {
        const int status = archive_read_next_header(reader, &entry);
        if (status == ARCHIVE_EOF) break;
        REQUIRE(status == ARCHIVE_OK);
        if (targetName == archivePathname(entry)) {
            char buffer[4096];
            la_ssize_t size = 0;
            while ((size = archive_read_data(reader, buffer, sizeof(buffer))) > 0) {
                contents.append(buffer, static_cast<std::size_t>(size));
            }
            REQUIRE(size == 0);
            break;
        }
        archive_read_data_skip(reader);
    }
    REQUIRE(archive_read_close(reader) == ARCHIVE_OK);
    archive_read_free(reader);
    return contents;
}
std::string readFileBytes(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}

void rewriteArchiveMember(const std::filesystem::path& path, std::string_view target,
                          std::string_view replacement) {
    archive* reader = archive_read_new();
    REQUIRE(reader != nullptr);
    REQUIRE(archive_read_support_filter_zstd(reader) == ARCHIVE_OK);
    REQUIRE(archive_read_support_format_tar(reader) == ARCHIVE_OK);
    REQUIRE(archive_read_open_filename(reader, path.c_str(), 64 * 1024) == ARCHIVE_OK);
    std::vector<std::pair<std::string, std::string>> members;
    bool changed = false;
    archive_entry* entry = nullptr;
    for (;;) {
        const int status = archive_read_next_header(reader, &entry);
        if (status == ARCHIVE_EOF) break;
        REQUIRE(status == ARCHIVE_OK);
        const char* rawName = archivePathname(entry);
        REQUIRE(rawName != nullptr);
        const std::string name(rawName);
        std::string contents;
        char buffer[4096];
        la_ssize_t count = 0;
        while ((count = archive_read_data(reader, buffer, sizeof(buffer))) > 0) {
            contents.append(buffer, static_cast<std::size_t>(count));
        }
        REQUIRE(count == 0);
        if (name == target) {
            contents.assign(replacement.data(), replacement.size());
            changed = true;
        }
        members.emplace_back(name, std::move(contents));
    }
    REQUIRE(changed);
    REQUIRE(archive_read_close(reader) == ARCHIVE_OK);
    archive_read_free(reader);
    writeRawPackEntries(path, members);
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
TEST_CASE("Snapshot/history packs and Save As preserve nested Unicode project files byte-for-byte") {
    PackWorkspace workspace;
    auto source = divisi::Repository::create(workspace.source, divisi::make_demo_project());
    source.close();

    const std::vector<std::pair<std::string, std::string>> files = {
        {"notes/项目/规划.md", std::string("标题\0正文\n", 14)},
        {"notes/MZ.txt", "MZ"},
        {"scripts/脚本/导出.lua", "-- inert source\nreturn 17\n"},
        {"plugin-states/合成器/状态.bin", std::string("\0\1\200\377", 4)},
    };
    for (const auto& [relative, bytes] : files) {
        const auto path = workspace.source / relative;
        std::filesystem::create_directories(path.parent_path());
        writeAsset(path, bytes);
    }
    std::filesystem::create_directories(workspace.source / "cache");
    writeAsset(workspace.source / "cache" / "discard-me", "derived cache");

    const auto packed = divisi::createPack(workspace.source, workspace.pack);
    CHECK(packed.portable);
    REQUIRE(packed.unbundledFiles.empty());
    const auto names = archivedNames(workspace.pack);
    for (const auto& [relative, bytes] : files) {
        const std::string member = "project-files/" + relative;
        CHECK(std::find(names.begin(), names.end(), member) != names.end());
        CHECK(archivedText(workspace.pack, member) == bytes);
    }
    CHECK(std::find(names.begin(), names.end(), "cache/discard-me") == names.end());

    (void)divisi::unpackPack(workspace.pack, workspace.unpacked);
    for (const auto& [relative, bytes] : files) {
        CHECK(readFileBytes(workspace.unpacked / relative) == bytes);
    }

    const auto historyPack = workspace.base / "nested-history.divisipack";
    divisi::PackOptions historyOptions;
    historyOptions.completeHistory = true;
    const auto historyReport = divisi::createPack(workspace.source, historyPack, historyOptions);
    CHECK(historyReport.includesHistory);
    const auto historyRoot = workspace.base / "nested-history.divisi";
    (void)divisi::unpackPack(historyPack, historyRoot);
    for (const auto& [relative, bytes] : files) {
        CHECK(readFileBytes(historyRoot / relative) == bytes);
    }

    const std::string privateConversation = "local-only private conversation";
    writeAsset(workspace.source / "notes" / "private_conversation.md", privateConversation);
    auto session = divisi::Session::open(workspace.source);
    const auto saved = session->saveAs(workspace.clone, divisi::ClientContext::trustedStudio(), true);
    REQUIRE(saved.ok);
    session.reset();
    for (const auto& [relative, bytes] : files) {
        CHECK(readFileBytes(workspace.clone / relative) == bytes);
    }
    CHECK(readFileBytes(workspace.clone / "notes" / "private_conversation.md") == privateConversation);

    const auto damaged = workspace.base / "damaged.divisi";
    rewriteArchiveMember(workspace.pack, "project-files/notes/项目/规划.md", "tampered");
    CHECK_THROWS((void)divisi::unpackPack(workspace.pack, damaged));
    CHECK_FALSE(std::filesystem::exists(damaged));
}

TEST_CASE("Unpack rejects nested plugin bundles and credential content in sidecar members") {
    PackWorkspace workspace;
    auto source = divisi::Repository::create(workspace.source, divisi::make_demo_project());
    source.close();
    std::filesystem::create_directories(workspace.source / "notes");
    writeAsset(workspace.source / "notes" / "shareable.txt", "ordinary");
    (void)divisi::createPack(workspace.source, workspace.pack);
    const auto originalMembers = rawPackEntries(workspace.pack);

    const auto rewriteSidecar = [&](std::string_view replacementPath,
                                    std::string_view replacementBytes,
                                    const std::filesystem::path& output) {
        auto members = originalMembers;
        auto manifest = std::find_if(members.begin(), members.end(), [](const auto& member) {
            return member.first == "manifest.json";
        });
        REQUIRE(manifest != members.end());
        auto json = nlohmann::json::parse(manifest->second);
        REQUIRE(json.at("project_files").size() == 1);
        const std::string oldPath = "project-files/notes/shareable.txt";
        auto sidecar = std::find_if(members.begin(), members.end(), [&](const auto& member) {
            return member.first == oldPath;
        });
        REQUIRE(sidecar != members.end());
        sidecar->first = "project-files/" + std::string(replacementPath);
        sidecar->second.assign(replacementBytes.data(), replacementBytes.size());
        json["project_files"][0]["path"] = std::string(replacementPath);
        manifest->second = json.dump() + "\n";
        writeRawPackEntries(output, members);
    };

    const auto bundledPath = workspace.base / "nested-bundle.divisipack";
    rewriteSidecar("notes/Evil.vst3/Contents/Info.plist", "ordinary", bundledPath);
    const auto bundleDestination = workspace.base / "nested-bundle.divisi";
    CHECK_THROWS((void)divisi::unpackPack(bundledPath, bundleDestination));
    CHECK_FALSE(std::filesystem::exists(bundleDestination));

    std::string deepPath = "notes";
    for (int depth = 0; depth < 257; ++depth) deepPath += "/d";
    deepPath += "/file.txt";
    const auto deepArchive = workspace.base / "deep-sidecar.divisipack";
    rewriteSidecar(deepPath, "ordinary", deepArchive);
    const auto deepDestination = workspace.base / "deep-sidecar.divisi";
    CHECK_THROWS((void)divisi::unpackPack(deepArchive, deepDestination));
    CHECK_FALSE(std::filesystem::exists(deepDestination));

    const auto credentialPath = workspace.base / "credential-sidecar.divisipack";
    rewriteSidecar("notes/shareable.txt", "token=xy", credentialPath);
    const auto credentialDestination = workspace.base / "credential-sidecar.divisi";
    bool rejectedForCredential = false;
    try {
        (void)divisi::unpackPack(credentialPath, credentialDestination);
    } catch (const divisi::JournalError& error) {
        rejectedForCredential = std::string(error.what()).find("credential") != std::string::npos;
    }
    CHECK(rejectedForCredential);
    CHECK_FALSE(std::filesystem::exists(credentialDestination));

    const std::string largeOffsetPe = peImageWithHeaderAt(70'000);
    auto largePeMembers = originalMembers;
    auto largePeManifest = std::find_if(largePeMembers.begin(), largePeMembers.end(),
        [](const auto& member) { return member.first == "manifest.json"; });
    REQUIRE(largePeManifest != largePeMembers.end());
    auto largePeJson = nlohmann::json::parse(largePeManifest->second);
    REQUIRE(largePeJson.at("project_files").size() == 1);
    largePeJson["project_files"][0]["sha256"] = sha256Hex(largeOffsetPe);
    largePeJson["project_files"][0]["size"] = largeOffsetPe.size();
    largePeManifest->second = largePeJson.dump() + "\n";
    auto largePeMember = std::find_if(largePeMembers.begin(), largePeMembers.end(),
        [](const auto& member) { return member.first == "project-files/notes/shareable.txt"; });
    REQUIRE(largePeMember != largePeMembers.end());
    largePeMember->second = largeOffsetPe;
    const auto largePeArchive = workspace.base / "large-offset-pe.divisipack";
    writeRawPackEntries(largePeArchive, largePeMembers);
    const auto largePeDestination = workspace.base / "large-offset-pe.divisi";
    bool rejectedLargePe = false;
    try {
        (void)divisi::unpackPack(largePeArchive, largePeDestination);
    } catch (const divisi::JournalError& error) {
        rejectedLargePe = std::string(error.what()).find("plugin executable") != std::string::npos;
    }
    CHECK(rejectedLargePe);
    CHECK_FALSE(std::filesystem::exists(largePeDestination));
}

TEST_CASE("Project-file nesting limit permits a 256-directory pack and unpack roundtrip") {
    PackWorkspace workspace;
    auto source = divisi::Repository::create(workspace.source, divisi::make_demo_project());
    source.close();
    std::filesystem::path nested = workspace.source / "notes";
    for (int depth = 0; depth < 256; ++depth) nested /= "d";
    std::filesystem::create_directories(nested);
    const auto sourceFile = nested / "deep.txt";
    writeAsset(sourceFile, "depth boundary");
    REQUIRE(std::filesystem::exists(sourceFile));
    CHECK(readFileBytes(sourceFile) == "depth boundary");

    CHECK(divisi::createPack(workspace.source, workspace.pack).portable);
    const auto destination = workspace.base / "deep-valid.divisi";
    CHECK(divisi::unpackPack(workspace.pack, destination).portable);
    std::filesystem::path relative = "notes";
    for (int depth = 0; depth < 256; ++depth) relative /= "d";
    CHECK(readFileBytes(destination / relative / "deep.txt") == "depth boundary");
}

TEST_CASE("Pack omits credentials and plugin binaries explicitly, and rejects symlinks") {
    PackWorkspace workspace;
    auto source = divisi::Repository::create(workspace.source, divisi::make_demo_project());
    source.close();
    std::filesystem::create_directories(workspace.source / "notes");
    std::filesystem::create_directories(workspace.source / "scripts");
    std::filesystem::create_directories(workspace.source / "plugin-states");
    writeAsset(workspace.source / "notes" / "private_conversation.md", "private message");
    writeAsset(workspace.source / "scripts" / ".env", "API_KEY=do-not-share");
    writeAsset(workspace.source / "notes" / "config.md", "refresh_token=must-not-share\n");
    writeAsset(workspace.source / "plugin-states" / "plugin.so", std::string("\x7f" "ELF\0binary", 10));
    std::string peImage = peImageWithHeaderAt(70'000);
    writeAsset(workspace.source / "notes" / "loader.data", peImage);
    const auto privateTree = workspace.source / "notes" / "private" / "nested";
    std::filesystem::create_directories(privateTree);
    writeAsset(privateTree / "first.md", "nested private payload one");
    writeAsset(privateTree / "second.md", "nested private payload two");
    const auto pluginBundle = workspace.source / "plugin-states" / "Plugin.vst3" / "Contents";
    std::filesystem::create_directories(pluginBundle);
    writeAsset(pluginBundle / "realfile", "bundle payload");
    writeAsset(workspace.source / "notes" / "shareable.md", "public project note");

    CHECK_THROWS((void)divisi::createPack(workspace.source, workspace.pack));
    CHECK_FALSE(std::filesystem::exists(workspace.pack));
    divisi::PackOptions allowOmissions;
    allowOmissions.allowMissingAssets = true;
    const auto omitted = divisi::createPack(workspace.source, workspace.pack, allowOmissions);
    CHECK_FALSE(omitted.portable);
    REQUIRE(omitted.unbundledFiles.size() == 2);
    const auto privateOmission = std::find_if(omitted.unbundledFiles.begin(), omitted.unbundledFiles.end(),
        [](const divisi::PackFileOmission& item) { return item.reason == "private-or-credential"; });
    REQUIRE(privateOmission != omitted.unbundledFiles.end());
    CHECK(privateOmission->count == 5);
    const auto binaryOmission = std::find_if(omitted.unbundledFiles.begin(), omitted.unbundledFiles.end(),
        [](const divisi::PackFileOmission& item) { return item.reason == "plugin-binary"; });
    REQUIRE(binaryOmission != omitted.unbundledFiles.end());
    CHECK(binaryOmission->count == 3);
    const auto members = archivedNames(workspace.pack);
    CHECK(std::find(members.begin(), members.end(),
                    "project-files/notes/private_conversation.md") == members.end());
    CHECK(std::find(members.begin(), members.end(), "project-files/scripts/.env") == members.end());
    CHECK(std::find(members.begin(), members.end(), "project-files/notes/config.md") == members.end());
    CHECK(std::find(members.begin(), members.end(), "project-files/plugin-states/plugin.so") == members.end());
    CHECK(std::find(members.begin(), members.end(), "project-files/notes/loader.data") == members.end());
    CHECK(std::find(members.begin(), members.end(),
                    "project-files/notes/private/nested/first.md") == members.end());
    CHECK(std::find(members.begin(), members.end(),
                    "project-files/notes/private/nested/second.md") == members.end());
    CHECK(std::find(members.begin(), members.end(),
                    "project-files/plugin-states/Plugin.vst3/Contents/realfile") == members.end());
    const std::string manifest = archivedText(workspace.pack, "manifest.json");
    CHECK(manifest.find("private_conversation") == std::string::npos);
    CHECK(manifest.find("do-not-share") == std::string::npos);
    CHECK(manifest.find("must-not-share") == std::string::npos);
    CHECK(manifest.find("plugin.so") == std::string::npos);
    CHECK(manifest.find("notes/private/nested") == std::string::npos);
    CHECK(manifest.find("plugin-states/Plugin.vst3") == std::string::npos);
    CHECK(manifest.find("nested private payload") == std::string::npos);
    CHECK(manifest.find("bundle payload") == std::string::npos);
    CHECK(std::find(members.begin(), members.end(), "project-files/notes/shareable.md") != members.end());
    CHECK(archivedText(workspace.pack, "project-files/notes/shareable.md") == "public project note");

    divisi::PackOptions noProjectFiles;
    noProjectFiles.includeProjectFiles = false;
    const auto noProjectFilesPath = workspace.base / "explicit-no-sidecars.divisipack";
    const auto noProjectFilesPack =
        divisi::createPack(workspace.source, noProjectFilesPath, noProjectFiles);
    CHECK_FALSE(noProjectFilesPack.portable);
    REQUIRE(noProjectFilesPack.unbundledFiles.size() == 3);
    const auto privateSuppression = std::find_if(
        noProjectFilesPack.unbundledFiles.begin(), noProjectFilesPack.unbundledFiles.end(),
        [](const divisi::PackFileOmission& item) {
            return item.reason == "private-or-credential";
        });
    REQUIRE(privateSuppression != noProjectFilesPack.unbundledFiles.end());
    CHECK(privateSuppression->count == 5);
    const auto binarySuppression = std::find_if(
        noProjectFilesPack.unbundledFiles.begin(), noProjectFilesPack.unbundledFiles.end(),
        [](const divisi::PackFileOmission& item) { return item.reason == "plugin-binary"; });
    REQUIRE(binarySuppression != noProjectFilesPack.unbundledFiles.end());
    CHECK(binarySuppression->count == 3);
    const auto explicitOmission = std::find_if(
        noProjectFilesPack.unbundledFiles.begin(), noProjectFilesPack.unbundledFiles.end(),
        [](const divisi::PackFileOmission& item) {
            return item.reason == "project-files-not-included";
        });
    REQUIRE(explicitOmission != noProjectFilesPack.unbundledFiles.end());
    CHECK(explicitOmission->count == 1);
    const auto noProjectMembers = archivedNames(noProjectFilesPath);
    CHECK(std::none_of(noProjectMembers.begin(), noProjectMembers.end(), [](const std::string& member) {
        return member.starts_with("project-files/");
    }));
    const std::string noProjectManifest = archivedText(noProjectFilesPath, "manifest.json");
    CHECK(noProjectManifest.find("private_conversation") == std::string::npos);
    CHECK(noProjectManifest.find("must-not-share") == std::string::npos);
    CHECK(noProjectManifest.find("do-not-share") == std::string::npos);

    CHECK_THROWS((void)divisi::cloneRepository(workspace.source, workspace.clone));
    CHECK_FALSE(std::filesystem::exists(workspace.clone));
    CHECK_THROWS((void)divisi::unpackPack(workspace.pack, workspace.unpacked));
    CHECK_FALSE(std::filesystem::exists(workspace.unpacked));
    divisi::UnpackOptions allowNonPortable;
    allowNonPortable.allowMissingAssets = true;
    const auto unpacked = divisi::unpackPack(workspace.pack, workspace.unpacked, allowNonPortable);
    CHECK_FALSE(unpacked.portable);
    CHECK(unpacked.unbundledFiles.size() == 2);
    CHECK_FALSE(std::filesystem::exists(workspace.unpacked / "notes" / "private_conversation.md"));
    CHECK_FALSE(std::filesystem::exists(workspace.unpacked / "scripts" / ".env"));
    CHECK(readFileBytes(workspace.unpacked / "notes" / "shareable.md") == "public project note");
    CHECK_FALSE(std::filesystem::exists(workspace.unpacked / "notes" / "private" / "nested" / "first.md"));
    CHECK_FALSE(std::filesystem::exists(workspace.unpacked / "notes" / "private" / "nested" / "second.md"));
    CHECK_FALSE(std::filesystem::exists(workspace.unpacked / "plugin-states" / "Plugin.vst3"));

    const auto outside = writeAsset(workspace.base / "outside.txt", "must not be followed");
    std::filesystem::create_symlink(outside, workspace.source / "notes" / "link.txt");
    const auto symlinkPack = workspace.base / "symlink.divisipack";
    CHECK_THROWS((void)divisi::createPack(workspace.source, symlinkPack, allowOmissions));
    CHECK_FALSE(std::filesystem::exists(symlinkPack));
    std::filesystem::remove(workspace.source / "notes" / "link.txt");
    std::filesystem::create_hard_link(outside, workspace.source / "notes" / "hardlink.txt");
    const auto hardlinkPack = workspace.base / "hardlink.divisipack";
    CHECK_THROWS((void)divisi::createPack(workspace.source, hardlinkPack, allowOmissions));
    CHECK_FALSE(std::filesystem::exists(hardlinkPack));
}
TEST_CASE("Legacy packs without project-file manifest fields remain readable") {
    PackWorkspace workspace;
    auto source = divisi::Repository::create(workspace.source, divisi::make_demo_project());
    source.close();
    (void)divisi::createPack(workspace.source, workspace.pack);
    auto manifest = nlohmann::json::parse(archivedText(workspace.pack, "manifest.json"));
    manifest.erase("project_files");
    manifest.erase("unbundled_files");
    rewriteArchiveMember(workspace.pack, "manifest.json", manifest.dump() + "\n");

    const auto report = divisi::unpackPack(workspace.pack, workspace.unpacked);
    CHECK(report.portable);
    auto restored = divisi::Repository::open(workspace.unpacked);
    CHECK(restored.loadRevision(restored.head().headRevision).name ==
          divisi::make_demo_project().name);
}
TEST_CASE("Save As keeps strict managed-media validation and publishes no clone on corruption") {
    PackWorkspace workspace;
    const auto sourceAsset = workspace.base / "sample.raw";
    writeAsset(sourceAsset, "same-length-original");
    auto source = divisi::Repository::create(workspace.source, divisi::make_demo_project());
    const auto revision = addAssetRevision(source, sourceAsset, "Save As asset");
    const std::string assetHash = source.loadRevision(revision.id).assets.front().contentHash;
    source.close();
    std::filesystem::create_directories(workspace.source / "notes");
    writeAsset(workspace.source / "notes" / "PROJECT.md", "ordinary sidecar");
    writeAsset(workspace.source / "assets" / assetHash, "same-length-tampered");

    CHECK_THROWS((void)divisi::cloneRepository(workspace.source, workspace.clone));
    CHECK_FALSE(std::filesystem::exists(workspace.clone));

    auto session = divisi::Session::open(workspace.source);
    const auto failedSave = workspace.base / "save-as-failed.divisi";
    const auto result = session->saveAs(failedSave, divisi::ClientContext::trustedStudio(), true);
    CHECK_FALSE(result.ok);
    CHECK(result.code == "SAVE_AS_FAILED");
    CHECK(session->projectRoot().lexically_normal() == workspace.source.lexically_normal());
    CHECK_FALSE(std::filesystem::exists(failedSave));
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
    const auto mainAlias = source.createBranch("main-alias", mainEdit.id, "User");
    CHECK(mainAlias.headRevision == mainEdit.id);

    divisi::PackOptions options;
    options.completeHistory = true;
    const auto packed = divisi::createPack(workspace.source, workspace.pack, options);
    REQUIRE(packed.sourceRevisions.size() == 2);
    CHECK(packed.sourceRevisions[0] != packed.sourceRevisions[1]);
    CHECK(std::find(packed.sourceRevisions.begin(), packed.sourceRevisions.end(), mainEdit.id) !=
          packed.sourceRevisions.end());
    CHECK(std::find(packed.sourceRevisions.begin(), packed.sourceRevisions.end(), undo.id) !=
          packed.sourceRevisions.end());
    REQUIRE(packed.includedRevisions.size() == 5);
    CHECK(std::find(packed.includedRevisions.begin(), packed.includedRevisions.end(), initial.headRevision) !=
          packed.includedRevisions.end());
    CHECK(std::find(packed.includedRevisions.begin(), packed.includedRevisions.end(), assetRevision.id) !=
          packed.includedRevisions.end());
    CHECK(std::find(packed.includedRevisions.begin(), packed.includedRevisions.end(), mainEdit.id) !=
          packed.includedRevisions.end());
    CHECK(std::find(packed.includedRevisions.begin(), packed.includedRevisions.end(), candidateEdit.id) !=
          packed.includedRevisions.end());
    CHECK(std::find(packed.includedRevisions.begin(), packed.includedRevisions.end(), undo.id) !=
          packed.includedRevisions.end());
    CHECK(packed.includesHistory);
    CHECK(packed.portable);
    const std::string historyAssetHash = source.loadRevision(mainEdit.id).assets.front().contentHash;
    CHECK(std::find(packed.includedAssets.begin(), packed.includedAssets.end(), historyAssetHash) !=
          packed.includedAssets.end());
    const auto unpacked = divisi::unpackPack(workspace.pack, workspace.unpacked);
    CHECK(unpacked.portable);
    CHECK(unpacked.sourceRevisions == packed.sourceRevisions);
    CHECK(unpacked.includedRevisions == packed.includedRevisions);

    auto restored = divisi::Repository::open(workspace.unpacked);
    CHECK(restored.branches().size() == source.branches().size());
    CHECK(restored.head("main").headRevision == source.head().headRevision);
    CHECK(restored.head("candidate").headRevision == source.head("candidate").headRevision);
    CHECK(restored.head("main-alias").headRevision == mainEdit.id);
    CHECK(restored.revision(undo.id).historyAction == "undo");
    CHECK(restored.revision(undo.id).historyTarget == candidateEdit.id);
    CHECK(restored.loadRevision(mainEdit.id).name == "Main edit");
    CHECK(restored.verifyAsset(historyAssetHash));
    divisi::PackOptions excludedHistory = options;
    excludedHistory.allowMissingAssets = true;
    excludedHistory.excludedAssetHashes = {historyAssetHash};
    const auto excludedHistoryPath = workspace.base / "complete-history-reference-only.divisipack";
    const auto excludedHistoryPack = divisi::createPack(workspace.source, excludedHistoryPath, excludedHistory);
    CHECK(excludedHistoryPack.sourceRevisions == packed.sourceRevisions);
    CHECK(excludedHistoryPack.includedRevisions == packed.includedRevisions);
    CHECK(excludedHistoryPack.includedAssets.empty());
    CHECK(excludedHistoryPack.excludedAssetHashes == std::vector<std::string>{historyAssetHash});
    REQUIRE(excludedHistoryPack.unbundledAssets.size() == 1);
    CHECK(excludedHistoryPack.unbundledAssets.front().reason == "excluded-reference-only");
    divisi::UnpackOptions allowMissingHistory;
    allowMissingHistory.allowMissingAssets = true;
    const auto excludedHistoryDestination = workspace.base / "complete-history-reference-only.divisi";
    const auto excludedHistoryReport = divisi::unpackPack(
        excludedHistoryPath, excludedHistoryDestination, allowMissingHistory);
    CHECK(excludedHistoryReport.sourceRevisions == excludedHistoryPack.sourceRevisions);
    CHECK(excludedHistoryReport.includedRevisions == excludedHistoryPack.includedRevisions);
    CHECK(excludedHistoryReport.excludedAssetHashes == excludedHistoryPack.excludedAssetHashes);
    auto excludedHistoryRepository = divisi::Repository::open(excludedHistoryDestination);
    CHECK(excludedHistoryRepository.branches().size() == source.branches().size());
    CHECK(excludedHistoryRepository.history("main").size() == source.history("main").size());
    CHECK_FALSE(excludedHistoryRepository.verifyAsset(historyAssetHash));
    CHECK(source.verifyAsset(historyAssetHash));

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
    CHECK(cloned.head("main-alias").headRevision == mainEdit.id);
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
    CHECK(reopened.head("main-alias").headRevision == mainEdit.id);
    CHECK(reopened.verifyAsset(historyAssetHash));
}
TEST_CASE("Selected branch pack closes over cross-branch undo targets and excludes every ID by hash") {
    PackWorkspace workspace;
    const auto assetSource = workspace.base / "target-branch.raw";
    writeAsset(assetSource, "asset reachable only through historyTarget");
    auto source = divisi::Repository::create(workspace.source, divisi::make_demo_project());
    const auto initial = source.head();
    const auto targetEdit = addAssetRevision(source, assetSource, "Original media edit");
    const std::string assetHash = source.loadRevision(targetEdit.id).assets.front().contentHash;
    auto targetWithAlias = source.loadRevision(targetEdit.id);
    auto alias = targetWithAlias.assets.front();
    alias.id = "pack.asset.alias";
    targetWithAlias.assets.push_back(alias);
    targetWithAlias.name = "Target edit with two references";
    const auto aliasedTarget = source.commit("main", targetEdit.id, std::move(targetWithAlias),
        divisi::CommitInfo{"Agent", "Add alias reference", {}});
    const auto branch = source.createBranch("cross", initial.headRevision, "Agent");
    auto inverse = source.loadRevision(branch.headRevision);
    inverse.name = "Cross-branch inverse";
    const auto undo = source.commit("cross", branch.headRevision, inverse,
        divisi::CommitInfo{"Agent", "Undo main edit", {}, "undo", aliasedTarget.id});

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
    CHECK(restored.revision(undo.id).historyTarget == aliasedTarget.id);
    CHECK(restored.loadRevision(aliasedTarget.id).assets.size() == 2);
    CHECK(restored.verifyAsset(assetHash));
    divisi::PackOptions noReferenceOnlyConsent = options;
    noReferenceOnlyConsent.excludedAssetHashes = {assetHash};
    const auto unconfirmedArtifact = workspace.base / "unconfirmed-reference-only.divisipack";
    CHECK_THROWS((void)divisi::createPack(workspace.source, unconfirmedArtifact, noReferenceOnlyConsent));
    CHECK_FALSE(std::filesystem::exists(unconfirmedArtifact));
    divisi::PackOptions unrelatedExclusion = options;
    unrelatedExclusion.allowMissingAssets = true;
    unrelatedExclusion.excludedAssetHashes = {std::string(64, '0')};
    const auto unrelatedArtifact = workspace.base / "unrelated-reference-only.divisipack";
    CHECK_THROWS((void)divisi::createPack(workspace.source, unrelatedArtifact, unrelatedExclusion));
    CHECK_FALSE(std::filesystem::exists(unrelatedArtifact));
    divisi::PackOptions duplicateExclusion = options;
    duplicateExclusion.allowMissingAssets = true;
    duplicateExclusion.excludedAssetHashes = {assetHash, assetHash};
    const auto duplicateArtifact = workspace.base / "duplicate-reference-only.divisipack";
    CHECK_THROWS((void)divisi::createPack(workspace.source, duplicateArtifact, duplicateExclusion));
    CHECK_FALSE(std::filesystem::exists(duplicateArtifact));
    divisi::PackOptions pathExclusion = options;
    pathExclusion.allowMissingAssets = true;
    pathExclusion.excludedAssetHashes = {(workspace.base / "untrusted-path.wav").string()};
    const auto pathArtifact = workspace.base / "path-reference-only.divisipack";
    CHECK_THROWS((void)divisi::createPack(workspace.source, pathArtifact, pathExclusion));
    CHECK_FALSE(std::filesystem::exists(pathArtifact));


    divisi::PackOptions referenceOnly = options;
    referenceOnly.allowMissingAssets = true;
    referenceOnly.excludedAssetHashes = {assetHash};
    const auto omittedArtifact = workspace.base / "cross-reference-only.divisipack";
    const auto omitted = divisi::createPack(workspace.source, omittedArtifact, referenceOnly);
    CHECK_FALSE(omitted.portable);
    CHECK(omitted.excludedAssetHashes == std::vector<std::string>{assetHash});
    CHECK(std::find(omitted.includedAssets.begin(), omitted.includedAssets.end(), assetHash) ==
          omitted.includedAssets.end());
    REQUIRE(omitted.unbundledAssets.size() == 2);
    CHECK(std::all_of(omitted.unbundledAssets.begin(), omitted.unbundledAssets.end(),
                      [](const divisi::PackDependency& dependency) {
                          return dependency.reason == "excluded-reference-only";
                      }));
    CHECK(std::any_of(omitted.unbundledAssets.begin(), omitted.unbundledAssets.end(),
                      [](const divisi::PackDependency& dependency) {
                          return dependency.assetId == "pack.asset";
                      }));
    CHECK(std::any_of(omitted.unbundledAssets.begin(), omitted.unbundledAssets.end(),
                      [](const divisi::PackDependency& dependency) {
                          return dependency.assetId == "pack.asset.alias";
                      }));
    const auto names = archivedNames(omittedArtifact);
    CHECK(std::find(names.begin(), names.end(), "assets/" + assetHash) == names.end());
    const auto omittedDestination = workspace.base / "cross-reference-only.divisi";
    CHECK_THROWS((void)divisi::unpackPack(omittedArtifact, omittedDestination));
    CHECK_FALSE(std::filesystem::exists(omittedDestination));
    divisi::UnpackOptions allowMissing;
    allowMissing.allowMissingAssets = true;
    const auto imported = divisi::unpackPack(omittedArtifact, omittedDestination, allowMissing);
    CHECK(imported.excludedAssetHashes == std::vector<std::string>{assetHash});
    auto omittedRestored = divisi::Repository::open(omittedDestination);
    CHECK(omittedRestored.loadRevision(aliasedTarget.id).assets.size() == 2);
    CHECK_FALSE(omittedRestored.verifyAsset(assetHash));

    divisi::PackOptions snapshotOnly;
    snapshotOnly.revisions = {aliasedTarget.id};
    snapshotOnly.allowMissingAssets = true;
    snapshotOnly.excludedAssetHashes = {assetHash};
    const auto snapshotArtifact = workspace.base / "snapshot-reference-only.divisipack";
    const auto snapshotOmitted = divisi::createPack(workspace.source, snapshotArtifact, snapshotOnly);
    CHECK_FALSE(snapshotOmitted.includesHistory);
    CHECK(snapshotOmitted.excludedAssetHashes == std::vector<std::string>{assetHash});
    const auto snapshotNames = archivedNames(snapshotArtifact);
    CHECK(std::find(snapshotNames.begin(), snapshotNames.end(), "assets/" + assetHash) == snapshotNames.end());
    const auto snapshotDestination = workspace.base / "snapshot-reference-only.divisi";
    const auto snapshotImport = divisi::unpackPack(snapshotArtifact, snapshotDestination, allowMissing);
    CHECK(snapshotImport.excludedAssetHashes == std::vector<std::string>{assetHash});
    auto snapshotRestored = divisi::Repository::open(snapshotDestination);
    const auto snapshotProject = snapshotRestored.loadRevision(snapshotRestored.head().headRevision);
    REQUIRE(snapshotProject.assets.size() == 2);
    CHECK(std::all_of(snapshotProject.assets.begin(), snapshotProject.assets.end(),
                      [](const divisi::Asset& asset) { return asset.uri.empty(); }));
    CHECK_FALSE(snapshotRestored.verifyAsset(assetHash));
}

TEST_CASE("Pinned branch heads preserve same-head aliases and omit branches added after preview") {
    PackWorkspace workspace;
    auto source = divisi::Repository::create(workspace.source, divisi::make_demo_project());
    const auto main = source.head();
    const auto alias = source.createBranch("alias", main.headRevision, "PackTest");
    CHECK(alias.headRevision == main.headRevision);

    std::vector<divisi::PinnedBranch> pins;
    {
        auto reader = divisi::SnapshotReader::open(workspace.source);
        const auto frozen = reader.freezeIndex();
        REQUIRE(frozen.branches.size() == 2);
        for (const auto& branch : frozen.branches) {
            pins.push_back(divisi::PinnedBranch{branch.name, branch.headRevision});
        }
    }
    (void)source.createBranch("late-branch", main.headRevision, "PackTest");
    divisi::PackOptions options;
    options.includeHistory = true;
    options.pinnedBranches = pins;

    divisi::PackOptions noHistory = options;
    noHistory.includeHistory = false;
    const auto noHistoryPack = workspace.base / "pinned-no-history.divisipack";
    CHECK_THROWS((void)divisi::createPack(workspace.source, noHistoryPack, noHistory));
    CHECK_FALSE(std::filesystem::exists(noHistoryPack));
    divisi::PackOptions dynamicMix = options;
    dynamicMix.branches = {"late-branch"};
    const auto dynamicMixPack = workspace.base / "pinned-dynamic-mix.divisipack";
    CHECK_THROWS((void)divisi::createPack(workspace.source, dynamicMixPack, dynamicMix));
    CHECK_FALSE(std::filesystem::exists(dynamicMixPack));
    divisi::PackOptions fullHistoryMix = options;
    fullHistoryMix.completeHistory = true;
    const auto fullHistoryMixPack = workspace.base / "pinned-complete-mix.divisipack";
    CHECK_THROWS((void)divisi::createPack(workspace.source, fullHistoryMixPack, fullHistoryMix));
    CHECK_FALSE(std::filesystem::exists(fullHistoryMixPack));

    const auto packed = divisi::createPack(workspace.source, workspace.pack, options);
    CHECK(packed.includedRevisions == std::vector<std::string>{main.headRevision});
    const auto restoredPath = workspace.base / "pinned-branches.divisi";
    (void)divisi::unpackPack(workspace.pack, restoredPath);
    auto restored = divisi::Repository::open(restoredPath);
    const auto branches = restored.branches();
    REQUIRE(branches.size() == 2);
    CHECK(std::any_of(branches.begin(), branches.end(), [&](const divisi::BranchInfo& branch) {
        return branch.name == "main" && branch.headRevision == main.headRevision;
    }));
    CHECK(std::any_of(branches.begin(), branches.end(), [&](const divisi::BranchInfo& branch) {
        return branch.name == "alias" && branch.headRevision == main.headRevision;
    }));
    CHECK(std::none_of(branches.begin(), branches.end(), [](const divisi::BranchInfo& branch) {
        return branch.name == "late-branch";
    }));
}

TEST_CASE("Pinned branch heads reject changed and deleted branches without publishing") {
    PackWorkspace workspace;
    auto source = divisi::Repository::create(workspace.source, divisi::make_demo_project());
    const auto initial = source.head();
    const auto moving = source.createBranch("moving", initial.headRevision, "PackTest");
    const auto removed = source.createBranch("removed", initial.headRevision, "PackTest");

    std::vector<divisi::PinnedBranch> frozenPins;
    {
        auto reader = divisi::SnapshotReader::open(workspace.source);
        const auto frozen = reader.freezeIndex();
        for (const auto& branch : frozen.branches) {
            if (branch.name == "moving" || branch.name == "removed") {
                frozenPins.push_back(divisi::PinnedBranch{branch.name, branch.headRevision});
            }
        }
    }
    REQUIRE(frozenPins.size() == 2);
    auto movedProject = source.loadRevision(moving.headRevision);
    movedProject.name = "Moved branch head";
    const auto advanced = source.commit("moving", moving.headRevision, std::move(movedProject),
        divisi::CommitInfo{"PackTest", "Advance moving head", {}});
    CHECK(advanced.id != moving.headRevision);
    const auto movingPin = std::find_if(frozenPins.begin(), frozenPins.end(),
        [](const divisi::PinnedBranch& pin) { return pin.name == "moving"; });
    REQUIRE(movingPin != frozenPins.end());
    divisi::PackOptions changedOptions;
    changedOptions.includeHistory = true;
    changedOptions.pinnedBranches = {*movingPin};
    const auto changedPack = workspace.base / "changed-head.divisipack";
    CHECK_THROWS((void)divisi::createPack(workspace.source, changedPack, changedOptions));
    CHECK_FALSE(std::filesystem::exists(changedPack));

    source.close();
    removeBranchForTest(workspace.source, "removed");
    const auto removedPin = std::find_if(frozenPins.begin(), frozenPins.end(),
        [](const divisi::PinnedBranch& pin) { return pin.name == "removed"; });
    REQUIRE(removedPin != frozenPins.end());
    divisi::PackOptions deletedOptions;
    deletedOptions.includeHistory = true;
    deletedOptions.pinnedBranches = {*removedPin};
    const auto deletedPack = workspace.base / "deleted-branch.divisipack";
    CHECK_THROWS((void)divisi::createPack(workspace.source, deletedPack, deletedOptions));
    CHECK_FALSE(std::filesystem::exists(deletedPack));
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
    const auto manifestText = archivedText(workspace.pack, "manifest.json");
    CHECK_FALSE(manifestText.empty());
    CHECK(manifestText.find(external.uri) == std::string::npos);
    CHECK(manifestText.find(workspace.source.string()) == std::string::npos);
    CHECK(manifestText.find(workspace.base.string()) == std::string::npos);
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
    writeRawPack(workspace.pack, "project-files/notes/../../escape", "payload");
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
