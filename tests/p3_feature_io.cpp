#include <divisi/delivery.hpp>
#include <divisi/freeze.hpp>
#include <divisi/journal.hpp>
#include <divisi/media.hpp>
#include <divisi/pack.hpp>
#include <divisi/session.hpp>

#include <doctest/doctest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {
using namespace divisi;
using Json = nlohmann::json;

struct PrivateScratch {
    std::filesystem::path root;

    PrivateScratch() {
        static std::atomic_uint64_t sequence{0};
        const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
        const std::string prefix = "divisi-p3-feature-io-" +
            std::to_string(static_cast<long long>(::getpid())) + "-" + std::to_string(nonce) + "-";
        for (;;) {
            const auto name = prefix + std::to_string(sequence.fetch_add(1));
            auto candidate = std::filesystem::temp_directory_path() / name;
            std::error_code ec;
            if (std::filesystem::create_directory(candidate, ec)) {
                root = std::move(candidate);
                return;
            }
            if (ec) throw std::filesystem::filesystem_error("create private feature IO scratch", candidate, ec);
        }
    }

    ~PrivateScratch() {
        if (root.empty()) return;
        std::error_code ignored;
        std::filesystem::remove_all(root, ignored);
    }

    [[nodiscard]] std::filesystem::path project(std::string_view label) const {
        return root / (std::string(label) + ".divisi");
    }
};

constexpr std::uint32_t kSampleRate = 48'000;
constexpr std::uint64_t kFrames = 8;
const std::string kUnresolvedSourceRevision(64, 'e');
constexpr std::uint64_t kFixtureSeed = 17;

[[nodiscard]] std::filesystem::path writeSilentSource(const std::filesystem::path& path) {
    std::vector<Stereo> samples(kFrames, Stereo{});
    const auto written = write_wav(path, samples, kSampleRate, WavEncoding::float32);
    if (!written) throw std::runtime_error("could not write feature IO source audio: " + written.error().message);
    return path;
}

[[nodiscard]] Project emptyAudioProject() {
    Project project;
    project.id = "p3.feature.io.project";
    project.name = "Feature IO";
    project.schemaVersion = currentSchemaVersion;
    project.sampleRate = kSampleRate;
    project.tempoMap = {{MusicalTime{0}, 120.0}};
    project.timeSignatureMap = {{MusicalTime{0}, 4, 4}};

    Track audio;
    audio.id = "track.audio";
    audio.name = "Frozen audio";
    audio.kind = TrackKind::audio;
    audio.order = 0;

    Track master;
    master.id = "track.master";
    master.name = "Master";
    master.kind = TrackKind::master;
    master.order = 1;

    Track reference;
    reference.id = "track.reference";
    reference.name = "Reference";
    reference.kind = TrackKind::reference;
    reference.order = 2;
    project.tracks = {audio, master, reference};
    return project;
}

[[nodiscard]] Project featureProject(const Project& base, const AssetInfo& imported) {
    Project project = base;

    Asset freezeAsset;
    freezeAsset.id = "asset.frozen.audio";
    freezeAsset.contentHash = imported.sha256;
    freezeAsset.mediaType = "audio/wav";
    freezeAsset.uri = (std::filesystem::path("assets") / imported.sha256).generic_string();
    freezeAsset.sampleRate = kSampleRate;
    freezeAsset.channels = 2;
    freezeAsset.frames = kFrames;

    Asset maskAsset = freezeAsset;
    maskAsset.id = "asset.mask.audio";

    Asset referenceAsset;
    referenceAsset.id = "asset.reference.only";
    referenceAsset.contentHash = imported.sha256;
    referenceAsset.mediaType = "audio/wav";
    referenceAsset.uri = (std::filesystem::path("assets") / imported.sha256).generic_string();
    referenceAsset.sampleRate = kSampleRate;
    referenceAsset.channels = 2;
    referenceAsset.frames = kFrames;
    project.assets = {freezeAsset, maskAsset, referenceAsset};

    Track* audio = findTrack(project, "track.audio");
    if (!audio) throw std::runtime_error("feature IO fixture lost its audio track");
    TrackFreeze freeze;
    freeze.schemaVersion = currentTrackFreezeSchemaVersion;
    freeze.assetId = freezeAsset.id;
    freeze.contentHash = imported.sha256;
    freeze.sourceRevision = kUnresolvedSourceRevision;
    freeze.sampleRate = kSampleRate;
    freeze.seed = kFixtureSeed;
    freeze.programEndFrame = kFrames;
    freeze.tailFrames = 0;

    Clip clip;
    clip.id = "clip.audio.masked";
    clip.trackId = audio->id;
    clip.length = MusicalTime{1};
    clip.timebase = ClipTimebase::absolute;
    clip.assetId = maskAsset.id;
    clip.sourceStartFrame = 0;
    clip.sourceEndFrame = kFrames;
    clip.absoluteFrameAnchor = 0;
    clip.absoluteDurationFrames = kFrames;
    clip.playbackMask.push_back(makeClipPlaybackMask(
        project, clip, "take.feature.io", {{2, 4}}));
    project.clips.push_back(std::move(clip));
    const auto dependency = computeFreezeCandidateInputs(project, audio->id, freeze.algorithmVersion, freeze.seed);
    if (!dependency.closure.supported)
        throw std::runtime_error("feature IO freeze dependency unsupported: " + dependency.closure.failureReason);
    freeze.dependencyHash = dependency.dependencyHash;
    audio->preFaderFreeze = freeze;
    return project;
}

struct FrozenRepository {
    Project initial;
    Project frozen;
    std::string initialRevision;
    RevisionInfo freezeRevision;
    AssetInfo asset;
};

[[nodiscard]] FrozenRepository createFrozenRepository(
    const std::filesystem::path& root, const std::filesystem::path& sourceAudio) {
    auto repository = Repository::create(root, emptyAudioProject(), "FeatureIO", "Initial");
    const std::string initialRevision = repository.head().headRevision;
    const Project initial = repository.loadRevision(initialRevision);
    const AssetInfo imported = repository.importAsset(sourceAudio);
    Project frozen = featureProject(initial, imported);
    const RevisionInfo freezeRevision = repository.commit(
        "main", initialRevision, frozen, CommitInfo{"FeatureIO", "Attach frozen media", {}});
    frozen = repository.loadRevision(freezeRevision.id);
    repository.close();
    return {initial, std::move(frozen), initialRevision, freezeRevision, imported};
}

[[nodiscard]] std::size_t snapshotObjectCount(const std::filesystem::path& root) {
    std::size_t result = 0;
    for (const auto& entry : std::filesystem::directory_iterator(root / "objects")) {
        if (entry.is_regular_file() && entry.path().extension() == ".json") ++result;
    }
    return result;
}

[[nodiscard]] Json readJson(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("could not open test JSON: " + path.string());
    return Json::parse(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
}

[[nodiscard]] Json inspectSummary(Session& session) {
    const auto response = session.dispatch(
        {{"jsonrpc", "2.0"}, {"id", "p3-feature-io-inspect"}, {"method", "inspect"},
         {"params", {{"branch", "main"}, {"object", "summary"}}}},
        ClientContext::trustedStudio());
    if (!response.contains("result") || !response.at("result").contains("data")) {
        throw std::runtime_error("inspect summary did not return data");
    }
    return response.at("result").at("data");
}

void moveWithoutCache(const std::filesystem::path& source,
                      const std::filesystem::path& destination) {
    std::error_code ignored;
    std::filesystem::remove_all(source / "cache", ignored);
    CHECK_FALSE(std::filesystem::exists(source / "cache"));
    std::filesystem::rename(source, destination);
    CHECK(std::filesystem::is_directory(destination));
    CHECK_FALSE(std::filesystem::exists(destination / "cache"));
}

void damageManagedAsset(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("could not read managed test asset");
    std::vector<char> bytes{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    if (bytes.size() < 64) throw std::runtime_error("test WAV is unexpectedly short");
    bytes[bytes.size() / 2U] ^= 1;
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    if (!output) throw std::runtime_error("could not tamper with managed test asset");
}

} // namespace

TEST_CASE("feature IO projection retains freeze-only media and inspect/export report snapshot schema") {
    PrivateScratch scratch;
    const auto sourceAudio = writeSilentSource(scratch.root / "source.wav");
    const auto root = scratch.project("feature-project");
    auto fixture = createFrozenRepository(root, sourceAudio);

    CHECK(fixture.frozen.schemaVersion == currentSchemaVersion);
    CHECK(snapshotSchemaVersion(fixture.initial) == 1);
    CHECK(snapshotSchemaVersion(fixture.frozen) == 2);

    const auto projection = make_non_reference_audio_projection(fixture.frozen);
    REQUIRE(projection.project.has_value());
    const Track* referenceShell = findTrack(*projection.project, "track.reference");
    REQUIRE(referenceShell != nullptr);
    CHECK(referenceShell->kind == TrackKind::reference);
    CHECK(referenceShell->deviceIds.empty());
    CHECK(std::none_of(projection.project->clips.begin(), projection.project->clips.end(),
        [](const Clip& clip) { return clip.trackId == "track.reference"; }));
    CHECK(projection.project->tracks.size() == fixture.frozen.tracks.size());
    REQUIRE(projection.assets.size() == 2);
    CHECK(std::any_of(projection.assets.begin(), projection.assets.end(),
        [](const Asset& asset) { return asset.id == "asset.frozen.audio"; }));
    CHECK(std::any_of(projection.assets.begin(), projection.assets.end(),
        [](const Asset& asset) { return asset.id == "asset.mask.audio"; }));
    CHECK(std::none_of(projection.assets.begin(), projection.assets.end(),
        [](const Asset& asset) { return asset.id == "asset.reference.only"; }));
    const auto loaded = load_project_assets(projection.assets, root);
    REQUIRE(loaded);
    REQUIRE(loaded->contains("asset.frozen.audio"));
    CHECK(loaded->at("asset.frozen.audio").samples.size() == kFrames);
    REQUIRE(loaded->contains("asset.mask.audio"));

    Project withoutFreeze = fixture.frozen;
    findTrack(withoutFreeze, "track.audio")->preFaderFreeze.reset();
    const auto noFreezeProjection = make_non_reference_audio_projection(withoutFreeze);
    REQUIRE(noFreezeProjection.assets.size() == 1);
    CHECK(noFreezeProjection.assets.front().id == "asset.mask.audio");

    Project withoutReference = fixture.frozen;
    withoutReference.tracks.erase(std::remove_if(
        withoutReference.tracks.begin(), withoutReference.tracks.end(),
        [](const Track& track) { return track.kind == TrackKind::reference; }),
        withoutReference.tracks.end());
    const auto noReferenceProjection = make_non_reference_audio_projection(withoutReference);
    CHECK_FALSE(noReferenceProjection.project.has_value());
    REQUIRE(noReferenceProjection.assets.size() == 2);
    CHECK(std::any_of(noReferenceProjection.assets.begin(), noReferenceProjection.assets.end(),
        [](const Asset& asset) { return asset.id == "asset.frozen.audio"; }));
    CHECK(std::any_of(noReferenceProjection.assets.begin(), noReferenceProjection.assets.end(),
        [](const Asset& asset) { return asset.id == "asset.mask.audio"; }));

    SessionOptions sessionOptions;
    sessionOptions.compileCandidate = [](const Project&) -> std::optional<std::string> {
        return std::nullopt;
    };
    auto session = Session::open(root, std::move(sessionOptions));
    const Json summary = inspectSummary(*session);
    CHECK(summary.at("schema_version") == 2);
    CHECK(summary.at("revision") == fixture.freezeRevision.id);
    session.reset();

    ExportPlan plan;
    plan.startFrame = 0;
    plan.endFrame = kFrames;
    plan.seed = kFixtureSeed;
    plan.groupName = "feature-io-export";
    const auto exported = export_snapshot(fixture.frozen, root, plan);
    REQUIRE_MESSAGE(exported.has_value(), (exported ? "" : exported.error().message));
    CHECK(exported->manifest.projectSchemaVersion == 2);
    CHECK_FALSE(exported->manifest.audioRenderedFromOriginalSources);
    REQUIRE(exported->manifest.assets.size() == 2);
    CHECK(std::any_of(exported->manifest.assets.begin(), exported->manifest.assets.end(),
        [](const ExportAssetTrace& asset) { return asset.id == "asset.frozen.audio"; }));
    const Json manifest = readJson(exported->directory / "manifest.json");
    CHECK(manifest.at("project_schema_version") == 2);
    CHECK(manifest.at("snapshot_schema_version") == 2);
}

TEST_CASE("feature snapshot downgraded to v1 raw JSON is rejected") {
    PrivateScratch scratch;
    const auto sourceAudio = writeSilentSource(scratch.root / "source.wav");
    const auto root = scratch.project("downgrade-project");
    auto fixture = createFrozenRepository(root, sourceAudio);

    const Json featureJson = toJson(fixture.frozen);
    REQUIRE(featureJson.at("schema_version") == 2);
    Json freezeDowngrade = featureJson;
    freezeDowngrade["schema_version"] = 1;
    CHECK_THROWS_AS(decodeProject(freezeDowngrade.dump()), ModelError);
    Project freezeOnly = fixture.frozen;
    findClip(freezeOnly, "clip.audio.masked")->playbackMask.clear();
    Json freezeOnlyDowngrade = toJson(freezeOnly);
    REQUIRE(freezeOnlyDowngrade.at("schema_version") == 2);
    freezeOnlyDowngrade["schema_version"] = 1;
    CHECK_THROWS_AS(decodeProject(freezeOnlyDowngrade.dump()), ModelError);

    Project maskOnly = fixture.frozen;
    findTrack(maskOnly, "track.audio")->preFaderFreeze.reset();
    Json maskDowngrade = toJson(maskOnly);
    REQUIRE(maskDowngrade.at("schema_version") == 2);
    maskDowngrade["schema_version"] = 1;
    CHECK_THROWS_AS(fromJson(maskDowngrade), ModelError);
}

TEST_CASE("current-only and full-history feature packs reopen after relocation without cache") {
    PrivateScratch scratch;
    const auto sourceAudio = writeSilentSource(scratch.root / "source.wav");
    const auto source = scratch.project("source-project");
    const auto fixture = createFrozenRepository(source, sourceAudio);

    const auto currentPack = scratch.root / "current.divisipack";
    PackOptions currentOptions;
    currentOptions.revisions = {fixture.freezeRevision.id};
    const auto currentReport = createPack(source, currentPack, currentOptions);
    CHECK_FALSE(currentReport.includesHistory);
    REQUIRE(currentReport.sourceRevisions.size() == 1);
    CHECK(currentReport.sourceRevisions.front() == fixture.freezeRevision.id);
    CHECK(currentReport.includedRevisions.empty());

    const auto historyPack = scratch.root / "history.divisipack";
    PackOptions historyOptions;
    historyOptions.completeHistory = true;
    const auto historyReport = createPack(source, historyPack, historyOptions);
    CHECK(historyReport.includesHistory);
    CHECK(std::find(historyReport.includedRevisions.begin(), historyReport.includedRevisions.end(),
                    fixture.initialRevision) != historyReport.includedRevisions.end());
    CHECK(std::find(historyReport.includedRevisions.begin(), historyReport.includedRevisions.end(),
                    fixture.freezeRevision.id) != historyReport.includedRevisions.end());

    const auto currentUnpacked = scratch.project("current-unpacked");
    const auto historyUnpacked = scratch.project("history-unpacked");
    (void)unpackPack(currentPack, currentUnpacked);
    (void)unpackPack(historyPack, historyUnpacked);
    moveWithoutCache(currentUnpacked, scratch.project("current-relocated"));
    moveWithoutCache(historyUnpacked, scratch.project("history-relocated"));
    CHECK(std::filesystem::remove_all(source) > 0);

    const auto currentRoot = scratch.project("current-relocated");
    const auto historyRoot = scratch.project("history-relocated");
    auto currentRepository = Repository::open(currentRoot);
    const std::string currentHead = currentRepository.head().headRevision;
    Project current = currentRepository.loadRevision(currentHead);
    CHECK(snapshotSchemaVersion(current) == 2);
    REQUIRE(findTrack(current, "track.audio")->preFaderFreeze.has_value());
    const auto& currentFreeze = *findTrack(current, "track.audio")->preFaderFreeze;
    CHECK(currentFreeze.sourceRevision == kUnresolvedSourceRevision);
    CHECK(currentFreeze.sourceRevision != currentHead);
    CHECK(currentFreeze.sourceRevision != fixture.freezeRevision.id);
    CHECK_THROWS((void)currentRepository.revision(currentFreeze.sourceRevision));
    CHECK(currentRepository.verifyAsset(fixture.asset.sha256));
    const auto projection = make_non_reference_audio_projection(current);
    const auto loaded = load_project_assets(projection.assets, currentRoot);
    REQUIRE(loaded);
    CHECK(loaded->contains("asset.frozen.audio"));

    const auto managedPath = currentRepository.assetPath(fixture.asset.sha256);
    currentRepository.close();
    REQUIRE(std::filesystem::remove(managedPath));
    const auto missingMedia = load_project_assets(projection.assets, currentRoot);
    CHECK_FALSE(missingMedia.has_value());
    if (!missingMedia.has_value()) {
        CHECK(missingMedia.error().message.find("asset.frozen.audio") != std::string::npos);
    }

    auto assetRepair = Repository::open(currentRoot);
    CHECK(assetRepair.importAsset(sourceAudio).sha256 == fixture.asset.sha256);
    assetRepair.close();
    damageManagedAsset(managedPath);
    const auto tamperedMedia = load_project_assets(projection.assets, currentRoot);
    CHECK_FALSE(tamperedMedia.has_value());
    if (!tamperedMedia.has_value()) {
        CHECK(tamperedMedia.error().message.find("asset.frozen.audio") != std::string::npos);
    }

    auto historyRepository = Repository::open(historyRoot);
    SnapshotReader historyReader = SnapshotReader::open(historyRoot);
    Project original = historyReader.loadRevision(fixture.initialRevision);
    CHECK(snapshotSchemaVersion(original) == 1);
    CHECK_FALSE(findTrack(original, "track.audio")->preFaderFreeze.has_value());
    Project restored = historyRepository.loadRevision(historyRepository.head().headRevision);
    REQUIRE(findTrack(restored, "track.audio")->preFaderFreeze.has_value());
    CHECK(findTrack(restored, "track.audio")->preFaderFreeze->sourceRevision ==
          kUnresolvedSourceRevision);
    CHECK(historyRepository.verifyAsset(fixture.asset.sha256));
    CHECK_THROWS((void)historyRepository.revision(kUnresolvedSourceRevision));
}

TEST_CASE("Journal refuses a snapshot larger than its 64 MiB read limit before publication") {
    PrivateScratch scratch;
    const auto root = scratch.project("snapshot-bound");
    auto repository = Repository::create(root, emptyAudioProject(), "FeatureIO", "Initial");
    const auto initial = repository.head();
    Project oversized = repository.loadRevision(initial.headRevision);
    oversized.name.assign(64U * 1024U * 1024U + 1U, 'x');
    const std::size_t objectsBefore = snapshotObjectCount(root);

    CHECK_THROWS_AS(repository.commit("main", initial.headRevision, std::move(oversized),
        CommitInfo{"FeatureIO", "Oversized snapshot", {}}), JournalError);
    CHECK(repository.head().headRevision == initial.headRevision);
    CHECK(repository.history("main", 10).size() == 1);
    CHECK(snapshotObjectCount(root) == objectsBefore);
}
