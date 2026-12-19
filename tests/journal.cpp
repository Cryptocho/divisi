#include <divisi/demo.hpp>
#include <divisi/journal.hpp>

#include <doctest/doctest.h>
#include <sqlite3.h>

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <thread>
#include <unistd.h>
#include <sys/wait.h>

namespace {

struct TemporaryProject {
    std::filesystem::path base;
    std::filesystem::path root;
    TemporaryProject() {
        static std::atomic<unsigned> sequence{};
        base = std::filesystem::temp_directory_path() /
            ("divisi-journal-test-" + std::to_string(static_cast<long long>(::getpid())) + "-" +
             std::to_string(sequence.fetch_add(1)));
        root = base / "work.divisi";
        std::filesystem::create_directories(base);
    }
    ~TemporaryProject() {
        std::error_code ignored;
        std::filesystem::remove_all(base, ignored);
    }
};

divisi::RepositoryOptions failAt(divisi::FailurePoint target) {
    return divisi::RepositoryOptions{[target](divisi::FailurePoint point) {
        if (point == target) throw std::runtime_error("injected repository interruption");
    }};
}
void changeName(divisi::Project& project, std::string name);
std::size_t snapshotObjectCount(const std::filesystem::path& root) {
    std::size_t count = 0;
    for (const auto& entry : std::filesystem::directory_iterator(root / "objects")) {
        if (entry.path().extension() == ".json") ++count;
    }
    return count;
}

int abruptCommitExit(const std::filesystem::path& root, divisi::FailurePoint point,
                     std::string projectName) {
    const pid_t child = ::fork();
    if (child < 0) return -1;
    if (child == 0) {
        try {
            divisi::RepositoryOptions options{[point](divisi::FailurePoint reached) {
                if (point == reached) ::_exit(73);
            }};
            auto repository = divisi::Repository::open(root, std::move(options));
            const auto head = repository.head();
            auto project = repository.loadRevision(head.headRevision);
            changeName(project, std::move(projectName));
            (void)repository.commit("main", head.headRevision, std::move(project),
                divisi::CommitInfo{"CrashTest", "abrupt process termination", {}});
        } catch (...) {
            ::_exit(74);
        }
        ::_exit(75);
    }
    int status = 0;
    if (::waitpid(child, &status, 0) != child) return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

int abruptAssetExit(const std::filesystem::path& root, const std::filesystem::path& source,
                    divisi::FailurePoint point) {
    const pid_t child = ::fork();
    if (child < 0) return -1;
    if (child == 0) {
        try {
            divisi::RepositoryOptions options{[point](divisi::FailurePoint reached) {
                if (point == reached) ::_exit(73);
            }};
            auto repository = divisi::Repository::open(root, std::move(options));
            (void)repository.importAsset(source);
        } catch (...) {
            ::_exit(74);
        }
        ::_exit(75);
    }
    int status = 0;
    if (::waitpid(child, &status, 0) != child) return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}


void changeName(divisi::Project& project, std::string name) {
    project.name = std::move(name);
}

} // namespace

TEST_CASE("Journal rejects catalog-invalid automation before creating a repository") {
    TemporaryProject temporary;
    auto project = divisi::make_demo_project();
    const auto synth = std::find_if(project.devices.begin(), project.devices.end(),
        [](const divisi::Device& device) { return device.kind == "synth"; });
    REQUIRE(synth != project.devices.end());
    divisi::Automation lane;
    lane.id = "automation.invalid.discrete";
    lane.target = {synth->id, "unison"};
    lane.points = {{divisi::MusicalTime{0}, 3.5, {}}};
    project.automation.push_back(lane);
    CHECK_FALSE(divisi::validate(project).ok());

    CHECK_THROWS_AS((void)divisi::Repository::create(temporary.root, std::move(project)),
                    divisi::JournalError);
    CHECK_FALSE(std::filesystem::exists(temporary.root));

    TemporaryProject validTemporary;
    auto repository = divisi::Repository::create(
        validTemporary.root, divisi::make_demo_project());
    const auto head = repository.head();
    auto invalidCommit = repository.loadRevision(head.headRevision);
    const auto commitSynth = std::find_if(invalidCommit.devices.begin(), invalidCommit.devices.end(),
        [](const divisi::Device& device) { return device.kind == "synth"; });
    REQUIRE(commitSynth != invalidCommit.devices.end());
    divisi::Automation invalidLane;
    invalidLane.id = "automation.invalid.discrete.commit";
    invalidLane.target = {commitSynth->id, "unison"};
    invalidLane.points = {{divisi::MusicalTime{0}, 3.5, {}}};
    invalidCommit.automation.push_back(invalidLane);
    CHECK_THROWS_AS((void)repository.commit(
                        "main", head.headRevision, std::move(invalidCommit),
                        divisi::CommitInfo{"Alice", "Invalid automation", {}}),
                    divisi::JournalError);
    CHECK(repository.head().headRevision == head.headRevision);
}

TEST_CASE("Journal creates immutable revisions and atomically moves branch heads") {
    TemporaryProject temporary;
    auto repository = divisi::Repository::create(temporary.root, divisi::make_demo_project(), "Alice", "Start");
    const auto first = repository.head();
    CHECK(first.name == "main");
    CHECK(first.author == "Alice");
    CHECK(first.headRevision.size() == 64);
    CHECK(repository.projectMetadata().projectId == divisi::make_demo_project().id);
    CHECK(repository.root() == std::filesystem::canonical(temporary.root));

    auto project = repository.loadRevision(first.headRevision);
    CHECK(project.revisionId == first.headRevision);
    CHECK(project.parentRevisionId.empty());
    changeName(project, "Edited project");
    const auto second = repository.commit("main", first.headRevision, project,
                                          divisi::CommitInfo{"Agent", "Rename", {}});
    CHECK(second.parents == std::vector<std::string>{first.headRevision});
    CHECK(second.author == "Agent");
    CHECK(second.label == "Rename");
    CHECK(repository.head().headRevision == second.id);
    CHECK(repository.history("main", 10).size() == 2);
    CHECK(repository.loadRevision(first.headRevision).name != "Edited project");
    CHECK(repository.loadRevision(second.id).name == "Edited project");
    CHECK_THROWS((void)repository.commit("main", first.headRevision, project,
                                        divisi::CommitInfo{"Agent", "Stale", {}}));

    const auto feature = repository.createBranch("candidate-1", first.headRevision, "Bob");
    CHECK(feature.headRevision == first.headRevision);
    CHECK(feature.author == "Bob");
    auto candidate = repository.loadRevision(feature.headRevision);
    changeName(candidate, "Candidate project");
    const auto candidateRevision = repository.commit("candidate-1", feature.headRevision, candidate,
        divisi::CommitInfo{"Bob", "Candidate", {second.id}});
    CHECK(candidateRevision.parents.size() == 2);
    CHECK(candidateRevision.parents[0] == first.headRevision);
    CHECK(candidateRevision.parents[1] == second.id);
    CHECK(repository.branches().size() == 2);
    CHECK(repository.loadRevision(candidateRevision.id).parentRevisionId == first.headRevision);

    CHECK_THROWS((void)repository.assetPath("../project.json"));
    CHECK_THROWS((void)repository.verifyAsset("../project.json"));
    CHECK_THROWS((void)repository.createBranch("../escape", first.headRevision, "Alice"));
    CHECK_THROWS((void)divisi::Repository::open(temporary.root)); // single writer lease
    bool wrongThreadRejected = false;
    std::thread nonOwningThread([&] {
        try {
            (void)repository.head();
        } catch (const divisi::JournalError&) {
            wrongThreadRejected = true;
        }
    });
    nonOwningThread.join();
    CHECK(wrongThreadRejected);

    repository.close();
    CHECK_FALSE(repository.isOpen());
    repository.reopen();
    CHECK(repository.head().headRevision == second.id);
    repository.close();
    auto reopened = divisi::Repository::open(temporary.root);
    CHECK(reopened.loadRevision(candidateRevision.id).name == "Candidate project");
}

TEST_CASE("SnapshotReader resolves committed branch and revision snapshots while the writer stays open") {
    TemporaryProject temporary;
    auto writer = divisi::Repository::create(temporary.root, divisi::make_demo_project(), "User", "Initial");
    const auto initial = writer.head();
    auto reader = divisi::SnapshotReader::open(temporary.root);
    CHECK(reader.isOpen());
    CHECK(reader.root() == writer.root());
    CHECK(reader.projectMetadata().projectId == writer.projectMetadata().projectId);
    CHECK(reader.head().headRevision == initial.headRevision);
    CHECK(reader.resolveSnapshot().revisionId == initial.headRevision);
    CHECK(reader.resolveSnapshot("main", "").revisionId == initial.headRevision);
    CHECK(reader.resolveSnapshot("", initial.headRevision).revisionId == initial.headRevision);
    CHECK_THROWS((void)reader.resolveSnapshot("main", initial.headRevision));
    const std::string missingRevision(64, '0');
    CHECK_THROWS((void)reader.loadRevision(missingRevision));
    CHECK_THROWS((void)reader.resolveSnapshot("", missingRevision));

    const auto branch = writer.createBranch("preview", initial.headRevision, "Agent");
    auto candidate = writer.loadRevision(initial.headRevision);
    changeName(candidate, "Branch snapshot");
    const auto committed = writer.commit("preview", branch.headRevision, candidate,
                                         divisi::CommitInfo{"Agent", "Preview", {}});
    CHECK(reader.head("preview").headRevision == committed.id);
    CHECK(reader.resolveSnapshot("preview", "").name == "Branch snapshot");
    CHECK(reader.resolveSnapshot("", committed.id).name == "Branch snapshot");
    CHECK_THROWS((void)divisi::Repository::open(temporary.root));
}

TEST_CASE("Journal copies, content-addresses, and verifies regular-file assets safely") {
    TemporaryProject temporary;
    auto repository = divisi::Repository::create(temporary.root, divisi::make_demo_project());
    const auto source = temporary.base / "source.bin";
    {
        std::ofstream file(source, std::ios::binary);
        file.write("immutable asset bytes\0tail", 26);
    }
    const auto asset = repository.importAsset(source);
    CHECK(asset.sha256.size() == 64);
    CHECK(asset.sizeBytes > 0);
    CHECK(asset.path == repository.assetPath(asset.sha256));
    CHECK(repository.verifyAsset(asset.sha256));
    CHECK(repository.importAsset(source).sha256 == asset.sha256);

    std::filesystem::create_symlink(source, temporary.base / "symlink.bin");
    CHECK_THROWS((void)repository.importAsset(temporary.base / "symlink.bin"));
    {
        std::ofstream corrupt(asset.path, std::ios::binary | std::ios::trunc);
        corrupt << "tampered";
    }
    CHECK_FALSE(repository.verifyAsset(asset.sha256));
    CHECK_THROWS((void)repository.importAsset(source)); // Never replace a corrupt immutable name.
}

TEST_CASE("Structured undo/redo metadata round-trips independently of commit labels") {
    TemporaryProject temporary;
    auto repository = divisi::Repository::create(temporary.root, divisi::make_demo_project(), "User", "Initial");
    const auto initial = repository.head();

    auto ordinaryProject = repository.loadRevision(initial.headRevision);
    const auto ordinary = repository.commit("main", initial.headRevision, ordinaryProject,
        divisi::CommitInfo{"User", "Undo abc", {}});
    CHECK(repository.revision(ordinary.id).historyAction == "edit");
    CHECK(repository.revision(ordinary.id).historyTarget.empty());

    auto inverseProject = repository.loadRevision(ordinary.id);
    changeName(inverseProject, "Undone state");
    const auto undo = repository.commit("main", ordinary.id, inverseProject,
        divisi::CommitInfo{"User", "Undo abc", {}, "undo", ordinary.id});
    CHECK(undo.historyAction == "undo");
    CHECK(undo.historyTarget == ordinary.id);

    auto redoProject = repository.loadRevision(undo.id);
    changeName(redoProject, "Redone state");
    const auto redo = repository.commit("main", undo.id, redoProject,
        divisi::CommitInfo{"User", "Redo abc", {}, "redo", ordinary.id});
    CHECK(redo.historyAction == "redo");
    CHECK(redo.historyTarget == ordinary.id);
    CHECK(repository.history().front().historyAction == "redo");
    CHECK(repository.history().front().historyTarget == ordinary.id);

    const auto currentHead = repository.head().headRevision;
    auto invalidCandidate = repository.loadRevision(currentHead);
    CHECK_THROWS((void)repository.commit("main", currentHead, invalidCandidate,
        divisi::CommitInfo{"User", "Bad target", {}, "undo", std::string(64, 'f')}));
    CHECK_THROWS((void)repository.commit("main", currentHead, invalidCandidate,
        divisi::CommitInfo{"User", "Target is not an edit", {}, "redo", undo.id}));
    CHECK_THROWS((void)repository.commit("main", currentHead, invalidCandidate,
        divisi::CommitInfo{"User", "Edit target invalid", {}, "edit", ordinary.id}));
    CHECK_THROWS((void)repository.commit("main", currentHead, invalidCandidate,
        divisi::CommitInfo{"User", "Unknown action", {}, "revert", {}}));
    CHECK(repository.head().headRevision == currentHead);

    repository.close();
    auto reopened = divisi::Repository::open(temporary.root);
    CHECK(reopened.revision(undo.id).historyAction == "undo");
    CHECK(reopened.revision(undo.id).historyTarget == ordinary.id);
    CHECK(reopened.revision(redo.id).historyAction == "redo");
    CHECK(reopened.revision(redo.id).historyTarget == ordinary.id);
    CHECK(reopened.history().front().historyAction == "redo");
}

TEST_CASE("Journal opens v1 repositories without the optional history metadata table") {
    TemporaryProject temporary;
    std::string originalId;
    {
        auto repository = divisi::Repository::create(temporary.root, divisi::make_demo_project());
        originalId = repository.head().headRevision;
    }
    sqlite3* db = nullptr;
    REQUIRE(sqlite3_open((temporary.root / "history.sqlite").c_str(), &db) == SQLITE_OK);
    REQUIRE(sqlite3_exec(db, "DROP TABLE revision_history_metadata", nullptr, nullptr, nullptr) == SQLITE_OK);
    REQUIRE(sqlite3_close(db) == SQLITE_OK);

    auto repository = divisi::Repository::open(temporary.root);
    CHECK(repository.revision(originalId).historyAction == "edit");
    CHECK(repository.revision(originalId).historyTarget.empty());
    CHECK(repository.history().front().historyAction == "edit");
    auto project = repository.loadRevision(originalId);
    changeName(project, "Still v1");
    const auto next = repository.commit("main", originalId, project, divisi::CommitInfo{"User", "Normal", {}});
    CHECK(repository.revision(next.id).historyAction == "edit");
    repository.close();
    {
        auto interrupted = divisi::Repository::open(
            temporary.root, failAt(divisi::FailurePoint::beforeSqliteCommit));
        auto undoCandidate = interrupted.loadRevision(next.id);
        changeName(undoCandidate, "Uncommitted undo");
        CHECK_THROWS((void)interrupted.commit("main", next.id, undoCandidate,
            divisi::CommitInfo{"User", "Undo Normal", {}, "undo", originalId}));
        CHECK(interrupted.head().headRevision == next.id);
    }

    REQUIRE(sqlite3_open_v2((temporary.root / "history.sqlite").c_str(), &db, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
    sqlite3_stmt* query = nullptr;
    REQUIRE(sqlite3_prepare_v2(db,
        "SELECT count(*) FROM sqlite_master WHERE type='table' AND name='revision_history_metadata'",
        -1, &query, nullptr) == SQLITE_OK);
    REQUIRE(sqlite3_step(query) == SQLITE_ROW);
    CHECK(sqlite3_column_int(query, 0) == 0);
    sqlite3_finalize(query);
    CHECK(sqlite3_close(db) == SQLITE_OK);

    auto reader = divisi::SnapshotReader::open(temporary.root);
    CHECK(reader.resolveSnapshot().name == "Still v1");
}

TEST_CASE("Journal A13 recovery preserves the last committed head at each failure boundary") {
    TemporaryProject temporary;
    auto repository = divisi::Repository::create(temporary.root, divisi::make_demo_project(), "User", "Initial");
    const std::string originalHead = repository.head().headRevision;
    repository.close();

    const auto source = temporary.base / "asset.dat";
    {
        std::ofstream file(source, std::ios::binary);
        file << "asset payload";
    }
    {
        auto interrupted = divisi::Repository::open(temporary.root, failAt(divisi::FailurePoint::afterAssetTempSync));
        CHECK_THROWS((void)interrupted.importAsset(source));
    }
    {
        auto recovered = divisi::Repository::open(temporary.root);
        CHECK(recovered.head().headRevision == originalHead);
    }
    {
        auto interrupted = divisi::Repository::open(temporary.root, failAt(divisi::FailurePoint::afterAssetPublished));
        CHECK_THROWS((void)interrupted.importAsset(source));
    }
    {
        auto recovered = divisi::Repository::open(temporary.root);
        CHECK(recovered.head().headRevision == originalHead);
        const auto copied = recovered.importAsset(source);
        CHECK(recovered.verifyAsset(copied.sha256));
    }

    for (const auto point : {divisi::FailurePoint::afterSnapshotPublished,
                             divisi::FailurePoint::beforeSqliteCommit}) {
        auto interrupted = divisi::Repository::open(temporary.root, failAt(point));
        auto candidate = interrupted.loadRevision(originalHead);
        changeName(candidate, point == divisi::FailurePoint::afterSnapshotPublished ? "Snapshot only" : "Rolled back");
        CHECK_THROWS((void)interrupted.commit("main", originalHead, candidate,
                                              divisi::CommitInfo{"Agent", "Interrupted", {}}));
        interrupted.close();
        auto recovered = divisi::Repository::open(temporary.root);
        CHECK(recovered.head().headRevision == originalHead);
        CHECK(recovered.history().size() == 1);
        CHECK(snapshotObjectCount(temporary.root) == 1);
        CHECK(recovered.loadRevision(originalHead).revisionId == originalHead);
    }

    {
        auto interrupted = divisi::Repository::open(temporary.root, failAt(divisi::FailurePoint::afterSqliteCommit));
        auto candidate = interrupted.loadRevision(originalHead);
        changeName(candidate, "Committed before interruption");
        CHECK_THROWS((void)interrupted.commit("main", originalHead, candidate,
                                              divisi::CommitInfo{"Agent", "Committed", {}}));
    }
    {
        auto recovered = divisi::Repository::open(temporary.root);
        const auto committed = recovered.head();
        CHECK(committed.headRevision != originalHead);
        CHECK(recovered.revision(committed.headRevision).parents == std::vector<std::string>{originalHead});
        CHECK(recovered.loadRevision(committed.headRevision).name == "Committed before interruption");
        CHECK(snapshotObjectCount(temporary.root) == 2);
    }
}

TEST_CASE("Journal commit cleanup preserves reused snapshots and permits successful replay") {
    TemporaryProject temporary;
    std::string originalHead;
    std::string committedId;
    {
        auto repository = divisi::Repository::create(
            temporary.root, divisi::make_demo_project(), "User", "Initial");
        originalHead = repository.head().headRevision;
        auto project = repository.loadRevision(originalHead);
        changeName(project, "Shared snapshot");
        const auto committed = repository.commit(
            "main", originalHead, project, divisi::CommitInfo{"Agent", "Shared", {}});
        committedId = committed.id;
        REQUIRE(snapshotObjectCount(temporary.root) == 2);
        (void)repository.createBranch("replay", originalHead, "User");
    }

    {
        auto interrupted = divisi::Repository::open(
            temporary.root, failAt(divisi::FailurePoint::beforeSqliteCommit));
        auto replay = interrupted.loadRevision(originalHead);
        changeName(replay, "Shared snapshot");
        CHECK_THROWS((void)interrupted.commit(
            "replay", originalHead, replay, divisi::CommitInfo{"Agent", "Shared", {}}));
        CHECK(snapshotObjectCount(temporary.root) == 2);
        CHECK(interrupted.head("main").headRevision == committedId);
        CHECK(interrupted.loadRevision(committedId).name == "Shared snapshot");
    }

    {
        auto repository = divisi::Repository::open(temporary.root);
        auto replay = repository.loadRevision(originalHead);
        changeName(replay, "Shared snapshot");
        const auto replayed = repository.commit(
            "replay", originalHead, replay, divisi::CommitInfo{"Agent", "Shared", {}});
        CHECK(replayed.id == committedId);
        CHECK(repository.head("replay").headRevision == committedId);
        CHECK(repository.loadRevision(repository.head("replay").headRevision).name == "Shared snapshot");
        CHECK(snapshotObjectCount(temporary.root) == 2);
    }
}

TEST_CASE("Journal failed repair preserves an indexed non-head snapshot") {
    TemporaryProject temporary;
    std::string originalHead;
    divisi::RevisionInfo nonHead;
    divisi::RevisionInfo currentHead;
    {
        auto repository = divisi::Repository::create(
            temporary.root, divisi::make_demo_project(), "User", "Initial");
        originalHead = repository.head().headRevision;
        auto project = repository.loadRevision(originalHead);
        changeName(project, "Previously missing revision");
        nonHead = repository.commit(
            "main", originalHead, project, divisi::CommitInfo{"Agent", "Repair target", {}});
        auto headProject = repository.loadRevision(nonHead.id);
        changeName(headProject, "Current head");
        currentHead = repository.commit(
            "main", nonHead.id, headProject, divisi::CommitInfo{"Agent", "Current head", {}});
        (void)repository.createBranch("replay", originalHead, "User");
    }

    const auto missingObject = temporary.root / "objects" / (nonHead.snapshotHash + ".json");
    REQUIRE(std::filesystem::remove(missingObject));
    CHECK(snapshotObjectCount(temporary.root) == 2);

    auto interrupted = divisi::Repository::open(
        temporary.root, failAt(divisi::FailurePoint::afterSnapshotPublished));
    auto replay = interrupted.loadRevision(originalHead);
    changeName(replay, "Previously missing revision");
    CHECK_THROWS((void)interrupted.commit(
        "replay", originalHead, replay, divisi::CommitInfo{"Agent", "Repair target", {}}));

    CHECK(std::filesystem::exists(missingObject));
    CHECK(interrupted.head().headRevision == currentHead.id);
    CHECK(interrupted.loadRevision(nonHead.id).revisionId == nonHead.id);
    CHECK(interrupted.loadRevision(nonHead.id).name == "Previously missing revision");
    CHECK(snapshotObjectCount(temporary.root) == 3);
}

TEST_CASE("Journal compare-and-swap failure removes only its newly published snapshot") {
    TemporaryProject temporary;
    auto repository = divisi::Repository::create(
        temporary.root, divisi::make_demo_project(), "User", "Initial");
    const std::string originalHead = repository.head().headRevision;
    auto firstEdit = repository.loadRevision(originalHead);
    changeName(firstEdit, "Committed edit");
    const auto committed = repository.commit(
        "main", originalHead, firstEdit, divisi::CommitInfo{"Agent", "Committed", {}});
    REQUIRE(snapshotObjectCount(temporary.root) == 2);

    divisi::RepositoryOptions options{[&](divisi::FailurePoint point) {
        if (point != divisi::FailurePoint::afterSnapshotPublished) return;
        sqlite3* db = nullptr;
        if (sqlite3_open((temporary.root / "history.sqlite").c_str(), &db) != SQLITE_OK) {
            if (db) sqlite3_close(db);
            throw std::runtime_error("could not open journal database for CAS test");
        }
        sqlite3_stmt* update = nullptr;
        const int prepared = sqlite3_prepare_v2(
            db, "UPDATE branches SET head_revision=?1 WHERE name='main'", -1, &update, nullptr);
        const int bound = prepared == SQLITE_OK
            ? sqlite3_bind_text(update, 1, originalHead.c_str(), -1, SQLITE_TRANSIENT) : prepared;
        const int stepped = bound == SQLITE_OK ? sqlite3_step(update) : bound;
        if (update) sqlite3_finalize(update);
        const int closed = sqlite3_close(db);
        if (stepped != SQLITE_DONE || closed != SQLITE_OK) {
            throw std::runtime_error("could not move journal head for CAS test");
        }
    }};
    repository.close();
    auto interrupted = divisi::Repository::open(temporary.root, std::move(options));
    auto lostEdit = interrupted.loadRevision(committed.id);
    changeName(lostEdit, "CAS loser");
    CHECK_THROWS((void)interrupted.commit(
        "main", committed.id, lostEdit, divisi::CommitInfo{"Agent", "CAS loser", {}}));
    CHECK(interrupted.head().headRevision == originalHead);
    CHECK(interrupted.loadRevision(committed.id).name == "Committed edit");
    CHECK(snapshotObjectCount(temporary.root) == 2);
}

TEST_CASE("Journal A13 recovery survives abrupt process exit at asset, precommit, and postcommit boundaries") {
    TemporaryProject temporary;
    std::string originalHead;
    {
        auto repository = divisi::Repository::create(
            temporary.root, divisi::make_demo_project(), "User", "Initial");
        originalHead = repository.head().headRevision;
    }
    const auto source = temporary.base / "crashed-asset.bin";
    {
        std::ofstream file(source, std::ios::binary);
        file << "durable asset before writer transaction";
    }

    CHECK(abruptAssetExit(temporary.root, source, divisi::FailurePoint::afterAssetPublished) == 73);
    {
        auto recovered = divisi::Repository::open(temporary.root);
        CHECK(recovered.head().headRevision == originalHead);
        const auto asset = recovered.importAsset(source);
        CHECK(recovered.verifyAsset(asset.sha256));
    }

    CHECK(abruptCommitExit(temporary.root, divisi::FailurePoint::afterSnapshotPublished,
                           "crashed after snapshot publication") == 73);
    CHECK(snapshotObjectCount(temporary.root) == 2);
    {
        auto recovered = divisi::Repository::open(temporary.root);
        CHECK(recovered.head().headRevision == originalHead);
        CHECK(recovered.history().size() == 1);
        CHECK(recovered.loadRevision(originalHead).revisionId == originalHead);
        CHECK(snapshotObjectCount(temporary.root) == 2);
    }

    CHECK(abruptCommitExit(temporary.root, divisi::FailurePoint::beforeSqliteCommit,
                           "rolled back after process death") == 73);
    {
        auto recovered = divisi::Repository::open(temporary.root);
        CHECK(recovered.head().headRevision == originalHead);
        CHECK(recovered.history().size() == 1);
    }

    CHECK(abruptCommitExit(temporary.root, divisi::FailurePoint::afterSqliteCommit,
                           "durable after process death") == 73);
    {
        auto recovered = divisi::Repository::open(temporary.root);
        const auto head = recovered.head();
        CHECK(head.headRevision != originalHead);
        CHECK(recovered.revision(head.headRevision).parents == std::vector<std::string>{originalHead});
        CHECK(recovered.loadRevision(head.headRevision).name == "durable after process death");
    }
}


TEST_CASE("Journal refuses unknown and missing schemas without repairing them") {
    TemporaryProject temporary;
    {
        auto repository = divisi::Repository::create(temporary.root, divisi::make_demo_project());
    }
    sqlite3* db = nullptr;
    REQUIRE(sqlite3_open((temporary.root / "history.sqlite").c_str(), &db) == SQLITE_OK);
    REQUIRE(sqlite3_exec(db, "PRAGMA user_version=777", nullptr, nullptr, nullptr) == SQLITE_OK);
    REQUIRE(sqlite3_close(db) == SQLITE_OK);
    CHECK_THROWS((void)divisi::Repository::open(temporary.root));
    REQUIRE(sqlite3_open_v2((temporary.root / "history.sqlite").c_str(), &db, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
    sqlite3_stmt* statement = nullptr;
    REQUIRE(sqlite3_prepare_v2(db, "PRAGMA user_version", -1, &statement, nullptr) == SQLITE_OK);
    REQUIRE(sqlite3_step(statement) == SQLITE_ROW);
    CHECK(sqlite3_column_int(statement, 0) == 777);
    sqlite3_finalize(statement);
    REQUIRE(sqlite3_close(db) == SQLITE_OK);

    REQUIRE(sqlite3_open((temporary.root / "history.sqlite").c_str(), &db) == SQLITE_OK);
    REQUIRE(sqlite3_exec(db, "PRAGMA user_version=0; PRAGMA application_id=0", nullptr, nullptr, nullptr) == SQLITE_OK);
    REQUIRE(sqlite3_close(db) == SQLITE_OK);
    CHECK_THROWS((void)divisi::Repository::open(temporary.root));
}
