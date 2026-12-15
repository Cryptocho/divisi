#include <divisi/delivery.hpp>
#include <divisi/journal.hpp>
#include <divisi/live.hpp>
#include <divisi/model.hpp>

#include "p5_fixture.hpp"

#include <doctest/doctest.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {
using namespace divisi;

class ScratchDirectory final {
public:
    ScratchDirectory() {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = std::filesystem::temp_directory_path() /
            ("divisi-p5-recovery-" + std::to_string(stamp));
        std::filesystem::create_directories(path_);
    }
    ~ScratchDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }
    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }
private:
    std::filesystem::path path_;
};

[[nodiscard]] std::vector<Stereo> stereo_samples(const test::p5::SyntheticPcm& pcm) {
    std::vector<Stereo> result;
    result.reserve(static_cast<std::size_t>(pcm.frames()));
    for (std::size_t index = 0; index + 1 < pcm.interleaved.size(); index += 2)
        result.push_back({pcm.interleaved[index], pcm.interleaved[index + 1]});
    return result;
}

class RecoveryFixture final {
public:
    RecoveryFixture()
        : pcm(test::p5::syntheticPcm()), expected(stereo_samples(pcm)),
          projectRoot(scratch.path() / "project.divisi") {
        Project repositoryProject = test::p5::makeProject(true, false);
        Repository repository = Repository::create(
            projectRoot, std::move(repositoryProject), "test", "P5 synthetic recovery fixture");
        const auto sourcePath = scratch.path() / "synthetic-frozen-source.wav";
        const MediaResult<AudioStats> written = write_wav(
            sourcePath, expected, test::p5::SyntheticPcm::sampleRate, WavEncoding::float32);
        if (!written) throw std::runtime_error(written.error().message);
        const AssetInfo imported = repository.importAsset(sourcePath);
        if (!repository.verifyAsset(imported.sha256))
            throw std::runtime_error("imported synthetic P5 PCM did not verify");
        project = test::p5::makeProject(true, true);
        Device* external = findDevice(project, "device.p5.synthetic.effect");
        Track* audio = findTrack(project, "track.p5.synthetic.audio");
        if (external == nullptr || !external->external || audio == nullptr || !audio->preFaderFreeze)
            throw std::runtime_error("synthetic P5 frozen fixture is incomplete");
        external->external->fallbackPolicy = ExternalFallbackPolicy::frozenOnly;
        const FreezeCandidateInputs inputs = computeFreezeCandidateInputs(
            project, audio->id, 1, 0);
        if (!inputs.closure.supported || inputs.dependencyHash.empty())
            throw std::runtime_error("synthetic P5 freeze dependency identity is invalid");
        audio->preFaderFreeze->dependencyHash = inputs.dependencyHash;
        audio->preFaderFreeze->contentHash = imported.sha256;
        Asset& frozenAsset = project.assets.front();
        frozenAsset.contentHash = imported.sha256;
        frozenAsset.mediaType = "audio/wav";
        frozenAsset.uri = "assets/" + imported.sha256;
        if (!checkFreezeBinding(project, audio->id).current)
            throw std::runtime_error("synthetic P5 frozen binding is not current");
        repository.close();
    }

    ScratchDirectory scratch;
    test::p5::SyntheticPcm pcm;
    std::vector<Stereo> expected;
    std::filesystem::path projectRoot;
    Project project;
};

[[nodiscard]] ExportPlan approved_plan(const RecoveryFixture& fixture,
                                       std::string destination) {
    ExportPlan plan;
    plan.destination = fixture.projectRoot / std::move(destination);
    plan.startFrame = 0;
    plan.endFrame = fixture.pcm.frames();
    plan.sampleRate = test::p5::SyntheticPcm::sampleRate;
    plan.seed = 0;
    plan.blockFrames = 32;
    plan.useFrozenExternalSources = true;
    return plan;
}

[[nodiscard]] std::shared_ptr<const std::vector<Stereo>> pcm_owner(
    const RecoveryFixture& fixture) {
    return std::make_shared<const std::vector<Stereo>>(fixture.expected);
}

[[nodiscard]] LiveCommittedSnapshot live_snapshot(
    const Project& project, const std::shared_ptr<const std::vector<Stereo>>& pcm,
    ExternalDevicePolicy policy, std::string revision) {
    LiveCommittedSnapshot snapshot;
    snapshot.project = std::make_shared<const Project>(project);
    snapshot.branch = "main";
    snapshot.revision = std::move(revision);
    snapshot.compileOptions.engine.sampleRate = test::p5::SyntheticPcm::sampleRate;
    snapshot.compileOptions.engine.maxFrames = 64;
    snapshot.compileOptions.engine.seed = 0;
    snapshot.compileOptions.externalDevicePolicy = policy;
    snapshot.compileOptions.assets.push_back({
        snapshot.project->assets.front().id, pcm->data(), pcm->size(),
        test::p5::SyntheticPcm::sampleRate});
    snapshot.compileOptions.assetOwner = std::static_pointer_cast<const void>(pcm);
    return snapshot;
}

[[nodiscard]] bool wait_live_request(LiveRuntime& live, std::uint64_t request,
                                     std::string_view revision, bool& active) {
    std::array<float, 64> left{};
    std::array<float, 64> right{};
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    do {
        (void)live.process(left.data(), right.data(), 64, test::p5::SyntheticPcm::sampleRate);
        const LiveGraphStatus status = live.graph_status();
        if (status.request == request && status.activeRequest == request &&
            status.activeRevision == revision) {
            active = true;
            return true;
        }
        if (status.request == request && !status.compiling && !status.error.empty()) {
            active = false;
            return true;
        }
        std::this_thread::yield();
    } while (std::chrono::steady_clock::now() < deadline);
    return false;
}

void check_pcm_equal(const std::filesystem::path& path, const std::vector<Stereo>& expected) {
    const MediaResult<AudioBuffer> decoded = decode_audio_file(path);
    REQUIRE(decoded);
    REQUIRE(decoded->samples.size() == expected.size());
    for (std::size_t frame = 0; frame < expected.size(); ++frame) {
        CHECK(decoded->samples[frame].l == expected[frame].l);
        CHECK(decoded->samples[frame].r == expected[frame].r);
    }
}

} // namespace

TEST_CASE("P5 recovery: export requires explicit approval and frozen PCM stays unchanged [p5_recovery]") {
    RecoveryFixture fixture;
    const std::string deviceId = "device.p5.synthetic.effect";
    const std::string trackId = "track.p5.synthetic.audio";

    const ExportExternalSourceReadiness readiness = inspect_external_frozen_source_readiness(
        fixture.project, fixture.projectRoot, test::p5::SyntheticPcm::sampleRate, 0,
        fixture.pcm.frames());
    CHECK(readiness.hasUnresolvedExternalDevices);
    CHECK(readiness.ready);
    CHECK(readiness.affectedDeviceIds == std::vector<std::string>{deviceId});
    CHECK(readiness.affectedTrackIds == std::vector<std::string>{trackId});
    Project refusedPolicy = fixture.project;
    Device* refusedDevice = findDevice(refusedPolicy, deviceId);
    Track* refusedTrack = findTrack(refusedPolicy, trackId);
    REQUIRE(refusedDevice != nullptr);
    REQUIRE(refusedDevice->external.has_value());
    REQUIRE(refusedTrack != nullptr);
    REQUIRE(refusedTrack->preFaderFreeze.has_value());
    refusedDevice->external->fallbackPolicy = ExternalFallbackPolicy::refuse;
    const FreezeCandidateInputs refusedInputs = computeFreezeCandidateInputs(
        refusedPolicy, trackId, 1, 0);
    REQUIRE(refusedInputs.closure.supported);
    REQUIRE_FALSE(refusedInputs.dependencyHash.empty());
    refusedTrack->preFaderFreeze->dependencyHash = refusedInputs.dependencyHash;
    REQUIRE(checkFreezeBinding(refusedPolicy, trackId).current);
    const auto refusedOwner = pcm_owner(fixture);
    const std::array<AudioAssetView, 1> refusedAssets{{
        {refusedPolicy.assets.front().id, refusedOwner->data(), refusedOwner->size(),
         test::p5::SyntheticPcm::sampleRate}}};
    EngineCompileOptions refusedEngineOptions;
    refusedEngineOptions.assets = refusedAssets;
    refusedEngineOptions.externalDevicePolicy = ExternalDevicePolicy::validatedFrozenSources;
    std::string refusedEngineError;
    CHECK_FALSE(Engine::compile(refusedPolicy,
        EngineConfig{test::p5::SyntheticPcm::sampleRate, 32, 0},
        refusedEngineOptions, &refusedEngineError));
    CHECK(refusedEngineError.find(deviceId) != std::string::npos);
    CHECK(refusedEngineError.find(trackId) != std::string::npos);
    CHECK(refusedEngineError.find("refuses") != std::string::npos);
    const ExportExternalSourceReadiness refusedReadiness = inspect_external_frozen_source_readiness(
        refusedPolicy, fixture.projectRoot, test::p5::SyntheticPcm::sampleRate, 0,
        fixture.pcm.frames());
    CHECK_FALSE(refusedReadiness.ready);
    CHECK(refusedReadiness.reason.find(deviceId) != std::string::npos);
    CHECK(refusedReadiness.reason.find(trackId) != std::string::npos);
    ExportPlan refusedPolicyPlan = approved_plan(fixture, "refused-fallback-policy");
    const ExportResultValue refusedPolicyResult = export_snapshot(
        refusedPolicy, fixture.projectRoot, refusedPolicyPlan);
    REQUIRE_FALSE(refusedPolicyResult);
    CHECK(refusedPolicyResult.error().message.find(deviceId) != std::string::npos);
    CHECK(refusedPolicyResult.error().message.find(trackId) != std::string::npos);
    CHECK(refusedPolicyResult.error().message.find("refuse") != std::string::npos);

    ExportPlan refused = approved_plan(fixture, "default-refused");
    refused.useFrozenExternalSources = false;
    const ExportResultValue defaultResult = export_snapshot(fixture.project, fixture.projectRoot, refused);
    REQUIRE_FALSE(defaultResult);
    CHECK(defaultResult.error().message.find(deviceId) != std::string::npos);
    CHECK(defaultResult.error().message.find(trackId) != std::string::npos);
    CHECK_FALSE(std::filesystem::exists(refused.destination));

    ExportPlan approved = approved_plan(fixture, "approved-frozen");
    const ExportResultValue exported = export_snapshot(fixture.project, fixture.projectRoot, approved);
    REQUIRE(exported);
    REQUIRE(exported->manifest.artifacts.size() == 1);
    CHECK(exported->manifest.audioRenderedFromOriginalSources == false);
    check_pcm_equal(exported->directory / "mix.wav", fixture.expected);

    ExportPlan wetStem = approved_plan(fixture, "approved-wet-stem");
    wetStem.stereoMix = false;
    wetStem.wetStems = true;
    wetStem.trackIds = {trackId};
    const ExportResultValue stemmed = export_snapshot(fixture.project, fixture.projectRoot, wetStem);
    REQUIRE(stemmed);
    REQUIRE(stemmed->manifest.artifacts.size() == 1);
    check_pcm_equal(stemmed->directory / stemmed->manifest.artifacts.front().fileName,
                    fixture.expected);

    ExportPlan dryStem = approved_plan(fixture, "dry-stem-rejected");
    dryStem.stereoMix = false;
    dryStem.dryStems = true;
    dryStem.trackIds = {trackId};
    const ExportResultValue dryResult = export_snapshot(fixture.project, fixture.projectRoot, dryStem);
    REQUIRE_FALSE(dryResult);
    CHECK(dryResult.error().message.find("original-source") != std::string::npos);
    CHECK(dryResult.error().message.find(deviceId) != std::string::npos);
    CHECK_FALSE(std::filesystem::exists(dryStem.destination));

    const auto owner = pcm_owner(fixture);
    const std::array<std::string_view, 1> soloTrackIds{trackId};
    const std::array<AudioAssetView, 1> assets{{
        {fixture.project.assets.front().id, owner->data(), owner->size(),
         test::p5::SyntheticPcm::sampleRate}}};
    EngineCompileOptions engineOptions;
    engineOptions.assets = assets;
    engineOptions.soloTrackIds = soloTrackIds;
    engineOptions.externalDevicePolicy = ExternalDevicePolicy::validatedFrozenSources;
    std::string engineError;
    auto engine = Engine::compile(fixture.project,
        EngineConfig{test::p5::SyntheticPcm::sampleRate, 32, 0}, engineOptions, &engineError);
    REQUIRE(engine);
    std::array<float, 16> left{};
    std::array<float, 16> right{};
    REQUIRE(engine->render(left.data(), right.data(), static_cast<std::uint32_t>(fixture.expected.size())));
    for (std::size_t frame = 0; frame < fixture.expected.size(); ++frame) {
        CHECK(left[frame] == fixture.expected[frame].l);
        CHECK(right[frame] == fixture.expected[frame].r);
    }

    engineOptions.renderOriginalSources = true;
    engineError.clear();
    CHECK_FALSE(Engine::compile(fixture.project,
        EngineConfig{test::p5::SyntheticPcm::sampleRate, 32, 0}, engineOptions, &engineError));
    CHECK(engineError.find(deviceId) != std::string::npos);
    CHECK(engineError.find("original-source") != std::string::npos);

    Project legacy = test::p5::makeProject(false, false);
    legacy.devices.clear();
    legacy.assets.clear();
    legacy.tracks.front().deviceIds.clear();
    ExportPlan legacyPlan;
    legacyPlan.destination = fixture.projectRoot / "legacy-export";
    legacyPlan.startFrame = 0;
    legacyPlan.endFrame = fixture.pcm.frames();
    legacyPlan.blockFrames = 32;
    CHECK(export_snapshot(legacy, fixture.projectRoot, legacyPlan));
}

TEST_CASE("P5 recovery: stale binding, missing PCM and absent freeze all fail closed [p5_recovery]") {
    const std::string deviceId = "device.p5.synthetic.effect";
    const std::string trackId = "track.p5.synthetic.audio";
    RecoveryFixture fixture;

    Project stale = fixture.project;
    findDevice(stale, deviceId)->parameters["wet"] = 0.75;
    const ExportExternalSourceReadiness staleReadiness = inspect_external_frozen_source_readiness(
        stale, fixture.projectRoot, test::p5::SyntheticPcm::sampleRate, 0, fixture.pcm.frames());
    CHECK_FALSE(staleReadiness.ready);
    CHECK(staleReadiness.reason.find(deviceId) != std::string::npos);
    ExportPlan stalePlan = approved_plan(fixture, "stale-freeze");
    const ExportResultValue staleResult = export_snapshot(stale, fixture.projectRoot, stalePlan);
    REQUIRE_FALSE(staleResult);
    CHECK(staleResult.error().message.find(deviceId) != std::string::npos);
    CHECK(staleResult.error().message.find(trackId) != std::string::npos);

    const std::filesystem::path frozenPath = fixture.projectRoot / "assets" /
        fixture.project.assets.front().contentHash;
    REQUIRE(std::filesystem::exists(frozenPath));
    std::filesystem::remove(frozenPath);
    const ExportExternalSourceReadiness missingReadiness = inspect_external_frozen_source_readiness(
        fixture.project, fixture.projectRoot, test::p5::SyntheticPcm::sampleRate, 0,
        fixture.pcm.frames());
    CHECK_FALSE(missingReadiness.ready);
    CHECK(missingReadiness.reason.find("PCM") != std::string::npos);
    ExportPlan missingPlan = approved_plan(fixture, "missing-frozen-pcm");
    const ExportResultValue missingResult = export_snapshot(fixture.project, fixture.projectRoot, missingPlan);
    REQUIRE_FALSE(missingResult);
    CHECK(missingResult.error().message.find(deviceId) != std::string::npos);
    CHECK(missingResult.error().message.find(trackId) != std::string::npos);

    Project noFreeze = test::p5::makeProject(true, false);
    findDevice(noFreeze, deviceId)->external->fallbackPolicy = ExternalFallbackPolicy::frozenOnly;
    ExportPlan noFreezePlan = approved_plan(fixture, "no-frozen-device");
    const ExportExternalSourceReadiness noFreezeReadiness = inspect_external_frozen_source_readiness(
        noFreeze, fixture.projectRoot, test::p5::SyntheticPcm::sampleRate, 0,
        fixture.pcm.frames());
    CHECK_FALSE(noFreezeReadiness.ready);
    CHECK(noFreezeReadiness.reason.find(trackId) != std::string::npos);
    const ExportResultValue noFreezeResult = export_snapshot(noFreeze, fixture.projectRoot, noFreezePlan);
    REQUIRE_FALSE(noFreezeResult);
    CHECK(noFreezeResult.error().message.find(deviceId) != std::string::npos);
    CHECK(noFreezeResult.error().message.find(trackId) != std::string::npos);
}

TEST_CASE("P5 recovery: Live refuses unresolved externals unless validated frozen playback is chosen [p5_recovery]") {
    RecoveryFixture fixture;
    const auto owner = pcm_owner(fixture);

    LiveRuntime refused;
    LiveCommittedSnapshot unresolved = live_snapshot(
        fixture.project, owner, ExternalDevicePolicy::rejectUnresolved, "p5-live-refused");
    REQUIRE(refused.publish_committed_snapshot(std::move(unresolved)));
    const std::uint64_t refusedRequest = refused.graph_status().request;
    bool active = false;
    REQUIRE(wait_live_request(refused, refusedRequest, "p5-live-refused", active));
    CHECK_FALSE(active);
    const LiveGraphStatus refusedStatus = refused.graph_status();
    CHECK(refusedStatus.error.find("device.p5.synthetic.effect") != std::string::npos);
    CHECK(refusedStatus.error.find("track.p5.synthetic.audio") != std::string::npos);

    LiveRuntime frozen;
    LiveCommittedSnapshot approved = live_snapshot(
        fixture.project, owner, ExternalDevicePolicy::validatedFrozenSources, "p5-live-frozen");
    REQUIRE(frozen.publish_committed_snapshot(std::move(approved)));
    const std::uint64_t frozenRequest = frozen.graph_status().request;
    REQUIRE(wait_live_request(frozen, frozenRequest, "p5-live-frozen", active));
    const LiveGraphStatus frozenStatus = frozen.graph_status();
    INFO("Live graph active/requested: " << frozenStatus.activeRequest << "/"
         << frozenStatus.request << ", active revision: " << frozenStatus.activeRevision
         << ", error: " << frozenStatus.error);
    CHECK(active);
    CHECK_FALSE(frozenStatus.renderingOriginalSources);
    REQUIRE(frozen.play());
    std::array<float, 64> liveLeft{};
    std::array<float, 64> liveRight{};
    bool audible = false;
    const auto playbackDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    do {
        liveLeft.fill(0.0F);
        liveRight.fill(0.0F);
        REQUIRE(frozen.process(liveLeft.data(), liveRight.data(), 64,
                               test::p5::SyntheticPcm::sampleRate));
        if (frozen.transport().state == LiveTransportSnapshot::State::playing) {
            for (std::size_t frame = 0; frame < liveLeft.size(); ++frame) {
                if (liveLeft[frame] != 0.0F || liveRight[frame] != 0.0F) {
                    audible = true;
                    break;
                }
            }
        }
        std::this_thread::yield();
    } while (!audible && std::chrono::steady_clock::now() < playbackDeadline);
    CHECK(frozen.transport().state == LiveTransportSnapshot::State::playing);
    CHECK(audible);
}
