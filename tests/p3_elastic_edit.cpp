#include <divisi/demo.hpp>
#include <divisi/engine.hpp>
#include <divisi/elastic_edit.hpp>
#include <divisi/media.hpp>
#include <divisi/pack.hpp>
#include <divisi/session.hpp>

#include <doctest/doctest.h>
#include <nlohmann/json.hpp>

#include <array>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <stop_token>
#include <utility>
#include <type_traits>
#include <unistd.h>
#include <vector>
static_assert(!std::is_copy_constructible_v<divisi::PreparedElasticEdit>);
static_assert(std::is_move_constructible_v<divisi::PreparedElasticEdit>);

namespace {

using Json = nlohmann::json;

struct ElasticWorkspace {
    std::filesystem::path base;
    std::filesystem::path repository;
    std::filesystem::path source;
    std::filesystem::path pack;
    std::filesystem::path unpacked;

    bool ownsBase{false};

    explicit ElasticWorkspace(std::string_view label) {
        const std::string suffix = std::string(label) + "-XXXXXX";
        std::string pattern = (std::filesystem::current_path() /
                               ("divisi-p3-elastic-edit-" + suffix)).string();
        std::vector<char> writable(pattern.begin(), pattern.end());
        writable.push_back('\0');
        char* created = ::mkdtemp(writable.data());
        if (created == nullptr) throw std::runtime_error("could not create an owned elastic test directory");
        base = created;
        ownsBase = true;
        repository = base / "project.divisi";
        source = base / "trim-source.wav";
        pack = base / "project.divisipack";
        unpacked = base / "unpacked.divisi";
    }

    ~ElasticWorkspace() {
        std::error_code ignored;
        if (ownsBase) std::filesystem::remove_all(base, ignored);
    }
};

[[nodiscard]] std::vector<divisi::Stereo> makeSignal(std::size_t frames,
                                                     std::uint32_t sampleRate) {
    std::vector<divisi::Stereo> samples(frames);
    for (std::size_t frame = 0; frame < frames; ++frame) {
        const float value = static_cast<float>(0.3 * std::sin(
            2.0 * 3.14159265358979323846 * 440.0 * static_cast<double>(frame) / sampleRate));
        samples[frame] = {value, -value * 0.75F};
    }
    return samples;
}

[[nodiscard]] divisi::Project testProject(std::uint32_t sampleRate = 48'000) {
    using namespace divisi;
    Project project = make_demo_project(DemoVariant::dry);
    project.name = "P3 elastic edit fixture";
    project.sampleRate = sampleRate;
    project.tempoMap = {
        {MusicalTime{0}, 120.0, {}},
        {MusicalTime{4}, 90.0, {}},
        {MusicalTime{7}, 150.0, {}},
    };
    project.timeSignatureMap = {
        {MusicalTime{0}, 4, 4, {}},
        {MusicalTime{4}, 3, 4, {}},
        {MusicalTime{7}, 7, 8, {}},
    };
    return project;
}

[[nodiscard]] divisi::SessionOptions testOptions(bool bypassEngine = true) {
    divisi::SessionOptions options;
    if (bypassEngine) {
        options.compileCandidate = [](const divisi::Project&) -> std::optional<std::string> {
            return std::nullopt;
        };
    }
    return options;
}

[[nodiscard]] const divisi::Clip& requireTestClip(const divisi::Project& project,
                                           std::string_view id) {
    const auto found = std::find_if(project.clips.begin(), project.clips.end(),
        [&](const divisi::Clip& clip) { return clip.id == id; });
    if (found == project.clips.end()) throw std::runtime_error("fixture clip is missing");
    return *found;
}

struct ElasticFixture {
    ElasticWorkspace workspace;
    std::unique_ptr<divisi::Session> session;
    divisi::ClientContext studio{divisi::ClientContext::trustedStudio()};
    std::string clipId;
    std::string trackId;
    std::string sourceAssetId;
    std::string sourceHash;
    divisi::Clip originalClip;

    explicit ElasticFixture(std::string_view label,
                            divisi::MusicalTime start = divisi::MusicalTime{0},
                            std::uint64_t sourceStart = 1'000,
                            std::uint64_t sourceEnd = 49'000,
                            bool compileEngine = false,
                            std::uint32_t projectRate = 48'000)
        : workspace(label) {
        const auto samples = makeSignal(96'000, 48'000);
        const auto written = divisi::write_wav(workspace.source, samples, 48'000,
                                                divisi::WavEncoding::float32);
        if (!written) throw std::runtime_error(written.error().message);
        session = divisi::Session::createNew(workspace.repository, testProject(projectRate),
                                              testOptions(!compileEngine));
        divisi::AudioClipImportRequest import;
        import.sourcePath = workspace.source;
        import.branch = "main";
        import.expectedHead = session->state(studio).headRevision;
        import.start = start;
        import.sourceStartFrame = sourceStart;
        import.sourceEndFrame = sourceEnd;
        const auto imported = session->importAudioClip(studio, import);
        if (!imported.ok) throw std::runtime_error("audio fixture import failed: " + imported.message);
        clipId = imported.clipId;
        trackId = imported.trackId;
        sourceAssetId = imported.assetId;
        const auto snapshot = session->snapshot(studio);
        originalClip = requireTestClip(snapshot, clipId);
        const auto asset = std::find_if(snapshot.assets.begin(), snapshot.assets.end(), [&](const auto& item) {
            return item.id == sourceAssetId;
        });
        if (asset == snapshot.assets.end()) throw std::runtime_error("fixture source asset is missing");
        sourceHash = asset->contentHash;
    }

    [[nodiscard]] divisi::ElasticEditRequest fixedRequest(std::uint64_t duration = 48'000) const {
        divisi::ElasticEditRequest request;
        request.branch = "main";
        request.expectedHead = session->state(studio).headRevision;
        request.clipId = clipId;
        request.mode = divisi::ElasticEditMode::fixedDuration;
        request.fixedDurationFrames = duration;
        return request;
    }
};

[[nodiscard]] Json rpc(divisi::Session& session, std::string_view method, Json params,
                       const divisi::ClientContext& client, std::string id) {
    return session.dispatch({{"jsonrpc", "2.0"}, {"id", std::move(id)},
                             {"method", method}, {"params", std::move(params)}}, client);
}


[[nodiscard]] Json updateClipGain(divisi::Session& session,
                                  const divisi::ClientContext& client,
                                  std::string_view clipId, double gain,
                                  std::string_view key) {
    const auto before = session.snapshot(client, "main");
    const Json op{{"op", "clip.update"}, {"clip_id", clipId},
                  {"fields", {{"gain", gain}}}};
    const auto staged = rpc(session, "edit", {
        {"branch", "main"}, {"base_revision", before.revisionId},
        {"idempotency_key", std::string(key) + "-edit"},
        {"ops", Json::array({op})},
    }, client, std::string(key) + "-stage");
    if (!staged.contains("result")) return staged;
    return rpc(session, "commit", {
        {"branch", "main"},
        {"transaction_id", staged.at("result").at("transaction_id")},
        {"expected_head", staged.at("result").at("base_revision")},
        {"idempotency_key", std::string(key) + "-commit"},
    }, client, std::string(key) + "-commit-request");
}
[[nodiscard]] Json updateClipTimebaseToMusical(
    divisi::Session& session, const divisi::ClientContext& client,
    std::string_view clipId, std::string_view key) {
    const divisi::Project before = session.snapshot(client, "main");
    const divisi::Clip& clip = requireTestClip(before, clipId);
    const Json fields{
        {"timebase", "musical"},
        {"start", {{"numerator", clip.start.numerator}, {"denominator", clip.start.denominator}}},
        {"length", {{"numerator", clip.length.numerator}, {"denominator", clip.length.denominator}}},
    };
    const Json op{{"op", "clip.update"}, {"clip_id", clipId}, {"fields", fields}};
    const auto staged = rpc(session, "edit", {
        {"branch", "main"}, {"base_revision", before.revisionId},
        {"idempotency_key", std::string(key) + "-edit"}, {"ops", Json::array({op})},
    }, client, std::string(key) + "-stage");
    if (!staged.contains("result")) return staged;
    return rpc(session, "commit", {
        {"branch", "main"},
        {"transaction_id", staged.at("result").at("transaction_id")},
        {"expected_head", staged.at("result").at("base_revision")},
        {"idempotency_key", std::string(key) + "-commit"},
    }, client, std::string(key) + "-commit-request");
}
[[nodiscard]] Json setTempoBpm(divisi::Session& session,
                               const divisi::ClientContext& client,
                               double bpm, std::string_view key) {
    const divisi::Project before = session.snapshot(client, "main");
    const auto staged = rpc(session, "edit", {
        {"branch", "main"}, {"base_revision", before.revisionId},
        {"idempotency_key", std::string(key) + "-edit"},
        {"ops", Json::array({{{"op", "tempo.set"}, {"bpm", bpm}}})},
    }, client, std::string(key) + "-stage");
    if (!staged.contains("result")) return staged;
    return rpc(session, "commit", {
        {"branch", "main"},
        {"transaction_id", staged.at("result").at("transaction_id")},
        {"expected_head", staged.at("result").at("base_revision")},
        {"idempotency_key", std::string(key) + "-commit"},
    }, client, std::string(key) + "-commit-request");
}
[[nodiscard]] std::vector<divisi::Stereo> renderSoloAudioTrack(
    const divisi::Project& project, const std::filesystem::path& managedRoot,
    std::string_view trackId, std::uint64_t startFrame, std::uint64_t endFrame) {
    auto assets = divisi::load_project_assets(project, managedRoot);
    if (!assets) throw std::runtime_error("packed project assets failed verification");
    const auto assetViews = divisi::make_audio_asset_views(*assets);
    const std::array<std::string_view, 1> soloTracks{trackId};
    divisi::EngineCompileOptions compileOptions;
    compileOptions.soloTrackIds = soloTracks;
    compileOptions.assets = assetViews;
    divisi::EngineConfig config;
    config.sampleRate = static_cast<double>(project.sampleRate);
    std::string compileError;
    auto engine = divisi::Engine::compile(project, config, compileOptions, &compileError);
    if (!engine) throw std::runtime_error("packed project Engine compile failed: " + compileError);
    divisi::OfflineRenderOptions renderOptions;
    renderOptions.startFrame = startFrame;
    renderOptions.endFrame = endFrame;
    renderOptions.captureSamples = true;
    renderOptions.maxCaptureFrames = endFrame - startFrame;
    const auto rendered = divisi::render_offline(*engine, renderOptions);
    if (!rendered) throw std::runtime_error("packed project offline render failed: " + rendered.error().message);
    return rendered->samples;
}

} // namespace

TEST_CASE("P3 elastic edit: musical plan fits exact absolute endpoints and tempo knots") {
    using namespace divisi;
    ElasticFixture fixture("map", MusicalTime{3}, 0, 96'000);
    const Project snapshot = fixture.session->snapshot(fixture.studio);
    ElasticEditRequest request = fixture.fixedRequest();
    request.mode = ElasticEditMode::musicalDuration;
    request.startQn = MusicalTime{3};
    request.musicalDuration = MusicalTime{5};

    const auto plan = plan_elastic_edit(snapshot, request);
    REQUIRE(plan.has_value());
    CHECK(plan->targetStartFrame == 72'000);
    CHECK(plan->targetEndFrame == 211'200);
    CHECK(plan->sourceStartFrame == 0);
    CHECK(plan->sourceEndFrame == 96'000);
    CHECK(plan->sourceProjectFrames == 96'000);
    CHECK(plan->sourceAssetId == fixture.sourceAssetId);
    CHECK(plan->sourceContentHash == fixture.sourceHash);
    REQUIRE(plan->knots.size() == 2);
    CHECK((plan->knots[0] == elastic::FrameKnot{19'200, 96'000}));
    CHECK((plan->knots[1] == elastic::FrameKnot{76'800, 192'000}));
    CHECK_FALSE(plan->identity);
    CHECK_FALSE(plan->noOp);

    request.startQn.reset();
    request.mode = ElasticEditMode::fixedDuration;
    request.fixedDurationFrames = 48'000;
    const auto fixed = plan_elastic_edit(snapshot, request);
    REQUIRE(fixed.has_value());
    CHECK(fixed->targetStartFrame == 72'000);
    CHECK(fixed->targetEndFrame == 120'000);
    CHECK_FALSE(fixed->identity);
    CHECK_FALSE(fixed->noOp); // explicit offline plan changes the imported absolute interval

    request.mode = ElasticEditMode::durationRatio;
    request.durationRatio = 2.0;
    const auto ratio = plan_elastic_edit(snapshot, request);
    REQUIRE(ratio.has_value());
    CHECK(ratio->targetStartFrame == 72'000);
    CHECK(ratio->targetEndFrame == 264'000);
    request.mode = ElasticEditMode::fixedDuration;

    Project loopedSnapshot = snapshot;
    const auto loopedClip = std::find_if(loopedSnapshot.clips.begin(), loopedSnapshot.clips.end(),
        [&](const Clip& clip) { return clip.id == fixture.clipId; });
    REQUIRE(loopedClip != loopedSnapshot.clips.end());
    loopedClip->loop = true;
    const auto loopPlan = plan_elastic_edit(loopedSnapshot, request);
    CHECK_FALSE(loopPlan.has_value());
    CHECK(loopPlan.error().code == "UNSUPPORTED_LOOP");
}

TEST_CASE("P3 elastic edit: playback-masked clips are rejected before source asset access") {
    using namespace divisi;
    ElasticFixture fixture("masked-source");
    Project snapshot = fixture.session->snapshot(fixture.studio);
    auto clip = std::find_if(snapshot.clips.begin(), snapshot.clips.end(),
        [&](const Clip& item) { return item.id == fixture.clipId; });
    REQUIRE(clip != snapshot.clips.end());
    ClipPlaybackMask mask;
    mask.takeId = "take_masked";
    mask.sampleRate = snapshot.sampleRate;
    mask.windows.push_back({0, 1'024});
    clip->playbackMask.push_back(mask);

    const ElasticEditRequest request = fixture.fixedRequest();
    const auto plan = plan_elastic_edit(snapshot, request);
    REQUIRE_FALSE(plan.has_value());
    CHECK(plan.error().code == "UNSUPPORTED_PLAYBACK_MASK");

    const auto absentRoot = fixture.workspace.base / "asset-root-must-not-be-opened";
    CHECK_FALSE(std::filesystem::exists(absentRoot));
    const auto prepared = prepare_elastic_edit(snapshot, absentRoot, request);
    REQUIRE_FALSE(prepared.has_value());
    CHECK(prepared.error().code == "UNSUPPORTED_PLAYBACK_MASK");
    CHECK_FALSE(std::filesystem::exists(absentRoot));
}

TEST_CASE("P3 elastic edit: verified bake is absolute, reversible, undoable, redoable and packed") {
    using namespace divisi;
    ElasticFixture fixture("history-pack", MusicalTime{0}, 1'000, 49'000, true);
    const auto musicalConversion = updateClipTimebaseToMusical(
        *fixture.session, fixture.studio, fixture.clipId, "make-source-musical");
    REQUIRE(musicalConversion.contains("result"));
    const Project convertedSource = fixture.session->snapshot(fixture.studio);
    fixture.originalClip = requireTestClip(convertedSource, fixture.clipId);
    const Project before = fixture.session->snapshot(fixture.studio);
    const std::string originalHead = before.revisionId;
    ElasticEditRequest request = fixture.fixedRequest();
    auto preparedResult = prepare_elastic_edit(before, fixture.session->projectRoot(), request);
    REQUIRE(preparedResult.has_value());
    PreparedElasticEdit prepared = std::move(preparedResult.value());
    CHECK(prepared.valid());
    CHECK(prepared.plan().identity); // identity copy avoids requiring an optional processor
    CHECK_FALSE(prepared.no_op()); // the explicit musical-to-absolute bake is meaningful

    const SessionResult baked = fixture.session->commitElasticEdit(fixture.studio, prepared);
    REQUIRE(baked.ok);
    CHECK(baked.revisionId != originalHead);
    CHECK(baked.clipId == fixture.clipId);
    CHECK(baked.trackId == fixture.trackId);

    Project bakedSnapshot = fixture.session->snapshot(fixture.studio);
    const Clip& bakedClip = requireTestClip(bakedSnapshot, fixture.clipId);
    CHECK(bakedClip.timebase == ClipTimebase::absolute);
    CHECK(bakedClip.absoluteFrameAnchor == 0);
    CHECK(bakedClip.absoluteDurationFrames == 48'000);
    CHECK(bakedClip.sourceStartFrame == 0);
    CHECK(bakedClip.sourceEndFrame == 48'000);
    REQUIRE(bakedClip.extensions.rawValues.contains("divisi.elastic_edit"));
    const Json provenance = Json::parse(bakedClip.extensions.rawValues.at("divisi.elastic_edit"));
    CHECK(provenance.at("schema_version") == 1);
    CHECK(provenance.at("bake_mode") == "current-relative-tempo-absolute");
    const std::string retainedSourceId =
        provenance.at("source_asset_id").get<std::string>();
    CHECK(retainedSourceId != fixture.sourceAssetId);
    CHECK(provenance.at("original_source_asset_id") == fixture.sourceAssetId);
    CHECK(provenance.at("source_asset_retained") == true);
    CHECK(provenance.at("source_content_hash") == fixture.sourceHash);
    CHECK(provenance.at("source_start_frame") == 1'000);
    CHECK(provenance.at("source_end_frame") == 49'000);
    CHECK(provenance.at("source_sample_rate") == 48'000);
    CHECK(provenance.at("source_channels") == 2);
    CHECK(provenance.at("source_asset_frames") == 96'000);
    CHECK(provenance.at("source_project_frames") == 48'000);
    CHECK((provenance.at("start_qn") == Json{{"numerator", 0}, {"denominator", 1}}));
    CHECK(provenance.at("target_qn").is_null());
    CHECK((provenance.at("end_qn") == Json{{"numerator", 2}, {"denominator", 1}}));
    CHECK(provenance.at("output_asset_id") == baked.assetId);
    CHECK(provenance.at("output_content_hash") == baked.contentHash);
    const auto retainedAsset = std::find_if(bakedSnapshot.assets.begin(), bakedSnapshot.assets.end(),
        [&](const Asset& asset) { return asset.id == retainedSourceId; });
    REQUIRE(retainedAsset != bakedSnapshot.assets.end());
    CHECK(retainedAsset->contentHash == fixture.sourceHash);

    const auto outputAsset = std::find_if(bakedSnapshot.assets.begin(), bakedSnapshot.assets.end(), [&](const Asset& asset) {
        return asset.id == baked.assetId;
    });
    REQUIRE(outputAsset != bakedSnapshot.assets.end());
    CHECK(outputAsset->uri == "assets/" + baked.contentHash);
    CHECK(outputAsset->sampleRate == 48'000);
    CHECK(outputAsset->channels == 2);
    CHECK(outputAsset->frames == 48'000);
    const auto statuses = fixture.session->assetStatuses(fixture.studio);
    const auto available = std::find_if(statuses.begin(), statuses.end(), [&](const AssetStatus& status) {
        return status.assetId == baked.assetId;
    });
    REQUIRE(available != statuses.end());
    CHECK(available->status == "available");
    const auto waveform = decode_audio_file(fixture.session->projectRoot() / outputAsset->uri);
    REQUIRE(waveform.has_value());
    CHECK(waveform->samples.size() == 48'000);
    const auto peak = std::max_element(waveform->samples.begin(), waveform->samples.end(), [](const Stereo& left, const Stereo& right) {
        return std::max(std::abs(left.l), std::abs(left.r)) < std::max(std::abs(right.l), std::abs(right.r));
    });
    REQUIRE(peak != waveform->samples.end());
    CHECK(std::max(std::abs(peak->l), std::abs(peak->r)) > 0.1F);

    // Same duration on an already absolute bake is a true no-op: no extra history node.
    const std::string bakedHead = fixture.session->state(fixture.studio).headRevision;
    ElasticEditRequest noOpRequest = fixture.fixedRequest();
    const Project absoluteSnapshot = fixture.session->snapshot(fixture.studio);
    noOpRequest.expectedHead = absoluteSnapshot.revisionId;
    const auto noOpPrepared = prepare_elastic_edit(absoluteSnapshot, fixture.session->projectRoot(), noOpRequest);
    REQUIRE(noOpPrepared.has_value());
    const auto sameRecipeStale = elastic_edit_recipe_is_stale(
        absoluteSnapshot, requireTestClip(absoluteSnapshot, fixture.clipId));
    REQUIRE(sameRecipeStale.has_value());
    CHECK_FALSE(*sameRecipeStale);
    const auto noOpCommit = fixture.session->commitElasticEdit(fixture.studio, *noOpPrepared);
    REQUIRE(noOpCommit.ok);
    CHECK(fixture.session->state(fixture.studio).headRevision == bakedHead);

    // A later explicit edit still plans from the preserved original trim/hash.
    ElasticEditRequest repeatedRequest = fixture.fixedRequest(24'000);
    repeatedRequest.expectedHead = absoluteSnapshot.revisionId;
    const auto repeatedPlan = plan_elastic_edit(absoluteSnapshot, repeatedRequest);
    REQUIRE(repeatedPlan.has_value());
    CHECK(repeatedPlan->sourceAssetId == retainedSourceId);
    CHECK(repeatedPlan->sourceContentHash == fixture.sourceHash);
    CHECK(repeatedPlan->sourceStartFrame == 1'000);
    CHECK(repeatedPlan->sourceEndFrame == 49'000);
    CHECK(repeatedPlan->targetEndFrame == 24'000);

    const auto undoneBake = fixture.session->undo(fixture.studio, "main");
    REQUIRE(undoneBake.ok);
    const Project undoneSnapshot = fixture.session->snapshot(fixture.studio);
    const Clip& undoneClip = requireTestClip(undoneSnapshot, fixture.clipId);
    CHECK(undoneClip.timebase == fixture.originalClip.timebase);
    CHECK(undoneClip.assetId == fixture.originalClip.assetId);
    CHECK(undoneClip.sourceStartFrame == fixture.originalClip.sourceStartFrame);
    CHECK(undoneClip.sourceEndFrame == fixture.originalClip.sourceEndFrame);
    const auto redoneBake = fixture.session->redo(fixture.studio, "main");
    REQUIRE(redoneBake.ok);

    // A changed target is not silently overwritten by the source restore.
    const auto altered = updateClipGain(*fixture.session, fixture.studio, fixture.clipId, 0.5, "alter-baked-clip");
    REQUIRE(altered.contains("result"));
    RestoreElasticEditRequest restore;
    restore.branch = "main";
    restore.expectedHead = fixture.session->state(fixture.studio).headRevision;
    restore.clipId = fixture.clipId;
    const auto refusedAlteredRestore = fixture.session->restoreElasticSource(fixture.studio, restore);
    CHECK_FALSE(refusedAlteredRestore.ok);
    CHECK(refusedAlteredRestore.code == "ALTERED_ELASTIC_EDIT");
    REQUIRE(fixture.session->undo(fixture.studio, "main").ok);

    // An unrelated clip edit advances the head but leaves the baked clip safe to restore.
    AudioClipImportRequest unrelated;
    unrelated.sourcePath = fixture.workspace.source;
    unrelated.branch = "main";
    unrelated.expectedHead = fixture.session->state(fixture.studio).headRevision;
    unrelated.trackId = fixture.trackId;
    unrelated.start = MusicalTime{4};
    unrelated.sourceStartFrame = 1'000;
    unrelated.sourceEndFrame = 49'000;
    const auto added = fixture.session->importAudioClip(fixture.studio, unrelated);
    REQUIRE(added.ok);
    const auto staleRestore = fixture.session->restoreElasticSource(fixture.studio, restore);
    CHECK_FALSE(staleRestore.ok);
    CHECK(staleRestore.code == "STALE_REVISION");

    restore.expectedHead = fixture.session->state(fixture.studio).headRevision;
    const auto restored = fixture.session->restoreElasticSource(fixture.studio, restore);
    REQUIRE(restored.ok);
    Project restoredSnapshot = fixture.session->snapshot(fixture.studio);
    const Clip& restoredClip = requireTestClip(restoredSnapshot, fixture.clipId);
    CHECK(restoredClip.timebase == fixture.originalClip.timebase);
    CHECK(restoredClip.start == fixture.originalClip.start);
    CHECK(restoredClip.length == fixture.originalClip.length);
    CHECK(restoredClip.assetId == retainedSourceId);
    CHECK(restoredClip.sourceStartFrame == fixture.originalClip.sourceStartFrame);
    CHECK(restoredClip.sourceEndFrame == fixture.originalClip.sourceEndFrame);
    CHECK(restoredClip.extensions.rawValues == fixture.originalClip.extensions.rawValues);
    CHECK(std::any_of(restoredSnapshot.clips.begin(), restoredSnapshot.clips.end(), [&](const Clip& clip) {
        return clip.id == added.clipId;
    }));

    REQUIRE(fixture.session->undo(fixture.studio, "main").ok);
    REQUIRE(fixture.session->redo(fixture.studio, "main").ok);
    const Project finalSnapshot = fixture.session->snapshot(fixture.studio);
    CHECK(requireTestClip(finalSnapshot, fixture.clipId).assetId == retainedSourceId);
    CHECK(std::any_of(finalSnapshot.clips.begin(), finalSnapshot.clips.end(), [&](const Clip& clip) {
        return clip.id == added.clipId;
    }));

    PackOptions packOptions;
    packOptions.completeHistory = true;
    const auto packed = createPack(fixture.workspace.repository, fixture.workspace.pack, packOptions);
    CHECK(packed.portable);
    const auto unpacked = unpackPack(fixture.workspace.pack, fixture.workspace.unpacked);
    CHECK(unpacked.portable);
    auto reopened = Session::open(fixture.workspace.unpacked, SessionOptions{});
    const Project reopenedProject = reopened->snapshot(fixture.studio);
    CHECK(reopenedProject.revisionId == finalSnapshot.revisionId);
    CHECK(requireTestClip(reopenedProject, fixture.clipId).assetId == retainedSourceId);
    CHECK(requireTestClip(reopenedProject, fixture.clipId).sourceStartFrame == fixture.originalClip.sourceStartFrame);
}

TEST_CASE("P3 elastic edit: tempo commands preserve bake identity for restore and rebake") {
    using namespace divisi;
    ElasticFixture fixture("tempo-restore", MusicalTime{0}, 1'000, 49'000);
    const auto converted = updateClipTimebaseToMusical(
        *fixture.session, fixture.studio, fixture.clipId, "tempo-restore-musical");
    REQUIRE(converted.contains("result"));
    const Project beforeBake = fixture.session->snapshot(fixture.studio);
    const Clip original = requireTestClip(beforeBake, fixture.clipId);
    REQUIRE(original.timebase == ClipTimebase::musical);

    ElasticEditRequest request = fixture.fixedRequest();
    const auto prepared = prepare_elastic_edit(
        beforeBake, fixture.session->projectRoot(), request);
    REQUIRE(prepared.has_value());
    CHECK(prepared->plan().identity);
    CHECK_FALSE(prepared->no_op());
    const auto baked = fixture.session->commitElasticEdit(fixture.studio, *prepared);
    REQUIRE(baked.ok);

    const Project beforeTempo = fixture.session->snapshot(fixture.studio);
    const Clip& beforeTempoClip = requireTestClip(beforeTempo, fixture.clipId);
    REQUIRE(beforeTempoClip.timebase == ClipTimebase::absolute);
    const MusicalTime oldDisplayLength = beforeTempoClip.length;
    const Json tempoEdit = setTempoBpm(*fixture.session, fixture.studio, 60.0,
                                       "tempo-restore-set");
    REQUIRE(tempoEdit.contains("result"));
    const Project afterTempo = fixture.session->snapshot(fixture.studio);
    const Clip& tempoClip = requireTestClip(afterTempo, fixture.clipId);
    CHECK(afterTempo.tempoMap.front().bpm == doctest::Approx(60.0));
    CHECK(tempoClip.length != oldDisplayLength);
    CHECK(tempoClip.absoluteFrameAnchor == 0);
    CHECK(tempoClip.absoluteDurationFrames == 48'000);

    const auto recipe = read_elastic_edit_provenance(tempoClip);
    REQUIRE(recipe.has_value());
    const auto stale = elastic_edit_recipe_is_stale(afterTempo, tempoClip);
    REQUIRE(stale.has_value());
    CHECK(*stale);

    Clip changedFrame = tempoClip;
    ++changedFrame.absoluteFrameAnchor;
    const auto frameMismatch = read_elastic_edit_provenance(changedFrame);
    REQUIRE_FALSE(frameMismatch.has_value());
    CHECK(frameMismatch.error().code == "ALTERED_ELASTIC_EDIT");
    Clip changedSource = tempoClip;
    ++changedSource.sourceStartFrame;
    const auto sourceMismatch = read_elastic_edit_provenance(changedSource);
    REQUIRE_FALSE(sourceMismatch.has_value());
    CHECK(sourceMismatch.error().code == "ALTERED_ELASTIC_EDIT");

    RestoreElasticEditRequest restore;
    restore.branch = "main";
    restore.expectedHead = afterTempo.revisionId;
    restore.clipId = fixture.clipId;
    const auto restored = fixture.session->restoreElasticSource(fixture.studio, restore);
    REQUIRE(restored.ok);
    const Project restoredProject = fixture.session->snapshot(fixture.studio);
    const Clip& restoredClip = requireTestClip(restoredProject, fixture.clipId);
    CHECK(restoredClip.timebase == original.timebase);
    CHECK(restoredClip.sourceStartFrame == original.sourceStartFrame);
    CHECK(restoredClip.sourceEndFrame == original.sourceEndFrame);

    ElasticEditRequest rebakeRequest = fixture.fixedRequest();
    const auto rebakePlan = plan_elastic_edit(restoredProject, rebakeRequest);
    REQUIRE(rebakePlan.has_value());
    CHECK(rebakePlan->identity);
    CHECK_FALSE(rebakePlan->noOp);
    const auto rebakePrepared = prepare_elastic_edit(
        restoredProject, fixture.session->projectRoot(), rebakeRequest);
    REQUIRE(rebakePrepared.has_value());
    CHECK(rebakePrepared->plan().identity);
    const auto rebaked = fixture.session->commitElasticEdit(fixture.studio, *rebakePrepared);
    REQUIRE(rebaked.ok);
    const Project rebakedProject = fixture.session->snapshot(fixture.studio);
    const Clip& rebakedClip = requireTestClip(rebakedProject, fixture.clipId);
    CHECK(rebakedClip.timebase == ClipTimebase::absolute);
    CHECK(rebakedClip.absoluteFrameAnchor == 0);
    CHECK(rebakedClip.absoluteDurationFrames == 48'000);
    CHECK(rebakedClip.length == MusicalTime{1});
    const auto rebakedRecipe = read_elastic_edit_provenance(rebakedClip);
    REQUIRE(rebakedRecipe.has_value());
    const auto fresh = elastic_edit_recipe_is_stale(rebakedProject, rebakedClip);
    REQUIRE(fresh.has_value());
    CHECK_FALSE(*fresh);
}

TEST_CASE("P3 elastic edit: restoring an absolute source refreshes its tempo display coordinates") {
    using namespace divisi;
    ElasticFixture fixture("absolute-restore-tempo", MusicalTime{0}, 1'000, 49'000,
                           false, 44'100);
    const Project sourceProject = fixture.session->snapshot(fixture.studio);
    const Clip original = requireTestClip(sourceProject, fixture.clipId);
    REQUIRE(original.timebase == ClipTimebase::absolute);
    REQUIRE(original.absoluteDurationFrames == 44'100);

    const ElasticEditRequest request = fixture.fixedRequest(44'100);
    const auto plan = plan_elastic_edit(sourceProject, request);
    REQUIRE(plan.has_value());
    CHECK(plan->identity);
    CHECK_FALSE(plan->noOp); // The managed source is 48 kHz; the project is 44.1 kHz.
    const auto prepared = prepare_elastic_edit(
        sourceProject, fixture.session->projectRoot(), request);
    REQUIRE(prepared.has_value());
    CHECK(prepared->plan().identity);
    const auto baked = fixture.session->commitElasticEdit(fixture.studio, *prepared);
    REQUIRE(baked.ok);
    const Project bakedProject = fixture.session->snapshot(fixture.studio);
    const Clip& bakedClip = requireTestClip(bakedProject, fixture.clipId);
    REQUIRE(bakedClip.timebase == ClipTimebase::absolute);
    CHECK(bakedClip.absoluteDurationFrames == original.absoluteDurationFrames);

    const Json tempoEdit = setTempoBpm(*fixture.session, fixture.studio, 60.0,
                                       "absolute-restore-tempo-set");
    REQUIRE(tempoEdit.contains("result"));
    const Project tempoChanged = fixture.session->snapshot(fixture.studio);
    const Clip& tempoBakedClip = requireTestClip(tempoChanged, fixture.clipId);
    CHECK(tempoChanged.tempoMap.front().bpm == doctest::Approx(60.0));
    CHECK(tempoBakedClip.length == MusicalTime{1});

    const Json provenance = Json::parse(
        tempoBakedClip.extensions.rawValues.at("divisi.elastic_edit"));
    const std::string retainedSourceId = provenance.at("source_asset_id").get<std::string>();
    RestoreElasticEditRequest restore;
    restore.branch = "main";
    restore.expectedHead = tempoChanged.revisionId;
    restore.clipId = fixture.clipId;
    const auto restored = fixture.session->restoreElasticSource(fixture.studio, restore);
    REQUIRE(restored.ok);

    const Project restoredProject = fixture.session->snapshot(fixture.studio);
    const Clip& restoredClip = requireTestClip(restoredProject, fixture.clipId);
    CHECK(restoredClip.timebase == ClipTimebase::absolute);
    CHECK(restoredClip.assetId == retainedSourceId);
    CHECK(restoredClip.sourceStartFrame == original.sourceStartFrame);
    CHECK(restoredClip.sourceEndFrame == original.sourceEndFrame);
    CHECK(restoredClip.absoluteFrameAnchor == original.absoluteFrameAnchor);
    CHECK(restoredClip.absoluteDurationFrames == original.absoluteDurationFrames);
    CHECK(restoredClip.start == MusicalTime{0});
    CHECK(restoredClip.length == MusicalTime{1});
    const auto retainedSource = std::find_if(restoredProject.assets.begin(),
        restoredProject.assets.end(), [&](const Asset& asset) {
            return asset.id == retainedSourceId;
        });
    REQUIRE(retainedSource != restoredProject.assets.end());
    CHECK(retainedSource->contentHash == fixture.sourceHash);
}

TEST_CASE("P3 elastic edit: R3 bake survives current-only pack and restores without original files") {
    using namespace divisi;
    ElasticFixture fixture("r3-current-only", MusicalTime{3}, 0, 96'000, true);

    const auto unrelatedSourcePath = fixture.workspace.base / "unrelated.wav";
    auto unrelatedSamples = makeSignal(96'000, 48'000);
    for (Stereo& sample : unrelatedSamples) {
        sample.l *= 0.375F;
        sample.r *= 0.375F;
    }
    const auto unrelatedWritten = write_wav(
        unrelatedSourcePath, unrelatedSamples, 48'000, WavEncoding::float32);
    REQUIRE(unrelatedWritten.has_value());
    AudioClipImportRequest unrelated;
    unrelated.sourcePath = unrelatedSourcePath;
    unrelated.branch = "main";
    unrelated.expectedHead = fixture.session->state(fixture.studio).headRevision;
    unrelated.trackId = fixture.trackId;
    unrelated.start = MusicalTime{16};
    unrelated.sourceStartFrame = 0;
    unrelated.sourceEndFrame = 96'000;
    const auto unrelatedClip = fixture.session->importAudioClip(fixture.studio, unrelated);
    REQUIRE(unrelatedClip.ok);
    const Project before = fixture.session->snapshot(fixture.studio);
    const Clip originalUnrelated = requireTestClip(before, unrelatedClip.clipId);
    CHECK(originalUnrelated.assetId != fixture.sourceAssetId);
    const auto unrelatedAsset = std::find_if(before.assets.begin(), before.assets.end(),
        [&](const Asset& asset) { return asset.id == originalUnrelated.assetId; });
    REQUIRE(unrelatedAsset != before.assets.end());
    const std::string unrelatedHash = unrelatedAsset->contentHash;
    const Clip original = requireTestClip(before, fixture.clipId);
    const std::string baseHead = before.revisionId;
    ElasticEditRequest request;
    request.branch = "main";
    request.expectedHead = before.revisionId;
    request.clipId = fixture.clipId;
    request.mode = ElasticEditMode::musicalDuration;
    request.startQn = MusicalTime{3};
    request.musicalDuration = MusicalTime{5};
    request.limits.contextFrames = 16'000;

    const auto plan = plan_elastic_edit(before, request);
    REQUIRE(plan.has_value());
    CHECK(plan->targetStartFrame == 72'000);
    CHECK(plan->targetEndFrame == 211'200);
    CHECK(plan->sourceProjectFrames == 96'000);
    REQUIRE(plan->knots.size() == 2);
    CHECK((plan->knots[0] == elastic::FrameKnot{19'200, 96'000}));
    CHECK((plan->knots[1] == elastic::FrameKnot{76'800, 192'000}));

    auto preparedResult = prepare_elastic_edit(
        before, fixture.session->projectRoot(), request);
    if (!preparedResult &&
        preparedResult.error().code == "STRETCH_UNAVAILABLE") {
        const Project unchanged = fixture.session->snapshot(fixture.studio);
        CHECK(fixture.session->state(fixture.studio).headRevision == baseHead);
        CHECK(requireTestClip(unchanged, fixture.clipId).assetId == original.assetId);
        CHECK(requireTestClip(unchanged, fixture.clipId).sourceStartFrame == original.sourceStartFrame);
        CHECK(requireTestClip(unchanged, fixture.clipId).sourceEndFrame == original.sourceEndFrame);
        CHECK(requireTestClip(unchanged, fixture.clipId).timebase == original.timebase);
        CHECK(unchanged.assets.size() == before.assets.size());
        CHECK(std::filesystem::exists(fixture.workspace.repository));
        CHECK(std::filesystem::exists(fixture.workspace.source));
        MESSAGE("trusted stretch tools are unavailable; no project or asset state changed");
        return;
    }
    REQUIRE(preparedResult.has_value());
    PreparedElasticEdit prepared = std::move(preparedResult.value());
    CHECK_FALSE(prepared.plan().identity);
    const auto baked = fixture.session->commitElasticEdit(fixture.studio, prepared);
    REQUIRE(baked.ok);
    CHECK(baked.revisionId != baseHead);

    const Project bakedProject = fixture.session->snapshot(fixture.studio);
    const Clip& bakedClip = requireTestClip(bakedProject, fixture.clipId);
    CHECK(bakedClip.timebase == ClipTimebase::absolute);
    CHECK(bakedClip.absoluteFrameAnchor == 72'000);
    CHECK(bakedClip.absoluteDurationFrames == 139'200);
    CHECK(bakedClip.sourceStartFrame == 0);
    CHECK(bakedClip.sourceEndFrame == 139'200);
    REQUIRE(bakedClip.extensions.rawValues.contains("divisi.elastic_edit"));
    const Json provenance = Json::parse(bakedClip.extensions.rawValues.at("divisi.elastic_edit"));
    const std::string retainedSourceId = provenance.at("source_asset_id").get<std::string>();
    CHECK(retainedSourceId != fixture.sourceAssetId);
    CHECK(provenance.at("original_source_asset_id") == fixture.sourceAssetId);
    CHECK(provenance.at("source_asset_retained") == true);
    CHECK(provenance.at("source_content_hash") == fixture.sourceHash);
    CHECK(provenance.at("source_start_frame") == 0);
    CHECK(provenance.at("source_end_frame") == 96'000);
    CHECK(provenance.at("source_project_frames") == 96'000);
    CHECK((provenance.at("start_qn") == Json{{"numerator", 3}, {"denominator", 1}}));
    CHECK((provenance.at("target_qn") == Json{{"numerator", 5}, {"denominator", 1}}));
    CHECK((provenance.at("end_qn") == Json{{"numerator", 8}, {"denominator", 1}}));
    CHECK(provenance.at("target_start_frame") == 72'000);
    CHECK(provenance.at("target_end_frame") == 211'200);
    const auto parsedRecipe = read_elastic_edit_provenance(bakedClip);
    REQUIRE(parsedRecipe.has_value());
    CHECK(parsedRecipe->sourceProjectFrames == 96'000);
    CHECK(parsedRecipe->startQn == MusicalTime{3});
    REQUIRE(parsedRecipe->targetQn.has_value());
    CHECK(*parsedRecipe->targetQn == MusicalTime{5});
    const auto freshRecipe = elastic_edit_recipe_is_stale(bakedProject, bakedClip);
    REQUIRE(freshRecipe.has_value());
    CHECK_FALSE(*freshRecipe);
    Project tempoChanged = bakedProject;
    tempoChanged.tempoMap[1].bpm = 100.0;
    tempoChanged.tempoMap[2].bpm = 100.0;
    const auto staleRecipe = elastic_edit_recipe_is_stale(
        tempoChanged, requireTestClip(tempoChanged, fixture.clipId));
    REQUIRE(staleRecipe.has_value());
    CHECK(*staleRecipe);
    ElasticEditRequest changedKnotRequest;
    changedKnotRequest.branch = "main";
    changedKnotRequest.expectedHead = bakedProject.revisionId;
    changedKnotRequest.clipId = fixture.clipId;
    changedKnotRequest.mode = ElasticEditMode::musicalDuration;
    changedKnotRequest.startQn = MusicalTime{3};
    changedKnotRequest.musicalDuration = MusicalTime{5};
    const auto changedKnotPlan = plan_elastic_edit(tempoChanged, changedKnotRequest);
    REQUIRE(changedKnotPlan.has_value());
    CHECK(changedKnotPlan->targetStartFrame == 72'000);
    CHECK(changedKnotPlan->targetEndFrame == 211'200);
    CHECK(changedKnotPlan->knots.size() == 2);
    CHECK(changedKnotPlan->knots[1].targetFrame == 182'400);
    CHECK_FALSE(changedKnotPlan->noOp);
    CHECK(provenance.at("knots").size() == 2);

    const auto outputAsset = std::find_if(bakedProject.assets.begin(), bakedProject.assets.end(),
        [&](const Asset& asset) { return asset.id == baked.assetId; });
    REQUIRE(outputAsset != bakedProject.assets.end());
    CHECK(outputAsset->frames == 139'200);
    CHECK(outputAsset->sampleRate == bakedProject.sampleRate);
    CHECK(outputAsset->channels == 2);
    const auto outputPcm = decode_audio_file(fixture.session->projectRoot() / outputAsset->uri);
    REQUIRE(outputPcm.has_value());
    REQUIRE(outputPcm->samples.size() == 139'200);
    const auto originalPcm = decode_audio_file(fixture.workspace.source);
    REQUIRE(originalPcm.has_value());
    REQUIRE(originalPcm->samples.size() == 96'000);
    long double difference = 0.0L;
    float outputPeak = 0.0F;
    bool outputFinite = true;
    for (std::size_t frame = 0; frame < outputPcm->samples.size(); ++frame) {
        const Stereo sample = outputPcm->samples[frame];
        outputFinite = outputFinite && std::isfinite(sample.l) && std::isfinite(sample.r);
        outputPeak = std::max(outputPeak, std::max(std::abs(sample.l), std::abs(sample.r)));
        if (frame < originalPcm->samples.size()) {
            difference += std::abs(sample.l - originalPcm->samples[frame].l);
            difference += std::abs(sample.r - originalPcm->samples[frame].r);
        }
    }
    CHECK(outputFinite);
    CHECK(outputPeak > 0.1F);
    CHECK(difference / (2.0L * originalPcm->samples.size()) > 0.001L);

    const auto replacementPath = fixture.workspace.base / "replacement.wav";
    auto replacementSamples = makeSignal(96'000, 48'000);
    for (Stereo& sample : replacementSamples) {
        sample.l = -sample.l * 0.5F;
        sample.r = -sample.r * 0.5F;
    }
    const auto replacementWritten = write_wav(
        replacementPath, replacementSamples, 48'000, WavEncoding::float32);
    REQUIRE(replacementWritten.has_value());
    AssetReplacementRequest replacement;
    replacement.assetId = fixture.sourceAssetId;
    replacement.sourcePath = replacementPath;
    replacement.confirmed = true;
    replacement.branch = "main";
    replacement.expectedHead = fixture.session->state(fixture.studio).headRevision;
    const auto replaced = fixture.session->replaceAsset(fixture.studio, replacement);
    REQUIRE(replaced.ok);
    CHECK(replaced.contentHash != fixture.sourceHash);
    const Project afterReplacement = fixture.session->snapshot(fixture.studio);
    const auto replacedSource = std::find_if(afterReplacement.assets.begin(), afterReplacement.assets.end(),
        [&](const Asset& asset) { return asset.id == fixture.sourceAssetId; });
    REQUIRE(replacedSource != afterReplacement.assets.end());
    CHECK(replacedSource->contentHash == replaced.contentHash);
    const auto immutableSource = std::find_if(afterReplacement.assets.begin(), afterReplacement.assets.end(),
        [&](const Asset& asset) { return asset.id == retainedSourceId; });
    REQUIRE(immutableSource != afterReplacement.assets.end());
    CHECK(immutableSource->contentHash == fixture.sourceHash);
    const Clip& unrelatedAfterReplace = requireTestClip(afterReplacement, unrelatedClip.clipId);
    CHECK(unrelatedAfterReplace.id == originalUnrelated.id);
    CHECK(unrelatedAfterReplace.trackId == originalUnrelated.trackId);
    CHECK(unrelatedAfterReplace.assetId == originalUnrelated.assetId);
    CHECK(unrelatedAfterReplace.timebase == originalUnrelated.timebase);
    CHECK(unrelatedAfterReplace.start == originalUnrelated.start);
    CHECK(unrelatedAfterReplace.length == originalUnrelated.length);
    CHECK(unrelatedAfterReplace.sourceStartFrame == originalUnrelated.sourceStartFrame);
    CHECK(unrelatedAfterReplace.sourceEndFrame == originalUnrelated.sourceEndFrame);
    CHECK(unrelatedAfterReplace.loop == originalUnrelated.loop);
    CHECK(unrelatedAfterReplace.gain == originalUnrelated.gain);
    CHECK(unrelatedAfterReplace.extensions.rawValues == originalUnrelated.extensions.rawValues);
    const auto unrelatedAssetAfter = std::find_if(
        afterReplacement.assets.begin(), afterReplacement.assets.end(),
        [&](const Asset& asset) { return asset.id == originalUnrelated.assetId; });
    REQUIRE(unrelatedAssetAfter != afterReplacement.assets.end());
    CHECK(unrelatedAssetAfter->contentHash == unrelatedHash);
    const auto unchangedBakeRecipe = elastic_edit_recipe_is_stale(
        afterReplacement, requireTestClip(afterReplacement, fixture.clipId));
    REQUIRE(unchangedBakeRecipe.has_value());
    CHECK_FALSE(*unchangedBakeRecipe);
    PackOptions currentOnly;
    currentOnly.branches = {"main"};
    currentOnly.includeHistory = false;
    const auto pack = createPack(fixture.workspace.repository, fixture.workspace.pack, currentOnly);
    CHECK(pack.portable);
    CHECK_FALSE(pack.includesHistory);

    fixture.session.reset();
    const auto closedRepository = fixture.workspace.base / "closed-project.divisi";
    const auto movedOriginal = fixture.workspace.base / "moved-original.wav";
    const auto movedReplacement = fixture.workspace.base / "moved-replacement.wav";
    const auto movedUnrelated = fixture.workspace.base / "moved-unrelated.wav";
    std::filesystem::rename(fixture.workspace.repository, closedRepository);
    std::filesystem::rename(fixture.workspace.source, movedOriginal);
    std::filesystem::rename(replacementPath, movedReplacement);
    std::filesystem::rename(unrelatedSourcePath, movedUnrelated);
    CHECK_FALSE(std::filesystem::exists(fixture.workspace.repository));
    CHECK_FALSE(std::filesystem::exists(fixture.workspace.source));
    CHECK(std::filesystem::exists(closedRepository));
    CHECK(std::filesystem::exists(movedOriginal));
    CHECK(std::filesystem::exists(movedReplacement));
    CHECK(std::filesystem::exists(movedUnrelated));

    const auto unpacked = unpackPack(fixture.workspace.pack, fixture.workspace.unpacked);
    CHECK(unpacked.portable);
    auto reopened = Session::open(fixture.workspace.unpacked, SessionOptions{});
    const Project packedProject = reopened->snapshot(fixture.studio);
    const Clip& packedClip = requireTestClip(packedProject, fixture.clipId);
    CHECK(packedClip.timebase == ClipTimebase::absolute);
    CHECK(packedClip.absoluteFrameAnchor == 72'000);
    CHECK(packedClip.absoluteDurationFrames == 139'200);
    CHECK(packedClip.assetId == baked.assetId);
    const Json packedProvenance = Json::parse(
        packedClip.extensions.rawValues.at("divisi.elastic_edit"));
    CHECK(packedProvenance.at("source_asset_id") == retainedSourceId);
    const Clip& packedUnrelated = requireTestClip(packedProject, unrelatedClip.clipId);
    CHECK(packedUnrelated.assetId == originalUnrelated.assetId);
    CHECK(packedUnrelated.trackId == originalUnrelated.trackId);
    CHECK(packedUnrelated.timebase == originalUnrelated.timebase);
    CHECK(packedUnrelated.start == originalUnrelated.start);
    CHECK(packedUnrelated.length == originalUnrelated.length);
    CHECK(packedUnrelated.sourceStartFrame == originalUnrelated.sourceStartFrame);
    CHECK(packedUnrelated.sourceEndFrame == originalUnrelated.sourceEndFrame);
    CHECK(packedUnrelated.extensions.rawValues == originalUnrelated.extensions.rawValues);
    const auto packedSource = std::find_if(packedProject.assets.begin(), packedProject.assets.end(),
        [&](const Asset& asset) { return asset.id == retainedSourceId; });
    REQUIRE(packedSource != packedProject.assets.end());
    CHECK(packedSource->contentHash == fixture.sourceHash);
    const auto replacedPackedSource = std::find_if(
        packedProject.assets.begin(), packedProject.assets.end(),
        [&](const Asset& asset) { return asset.id == fixture.sourceAssetId; });
    REQUIRE(replacedPackedSource != packedProject.assets.end());
    CHECK(replacedPackedSource->contentHash != fixture.sourceHash);
    const auto packedOutput = std::find_if(packedProject.assets.begin(), packedProject.assets.end(),
        [&](const Asset& asset) { return asset.id == baked.assetId; });
    REQUIRE(packedOutput != packedProject.assets.end());
    const auto statuses = reopened->assetStatuses(fixture.studio);
    const auto packedUnrelatedAsset = std::find_if(
        packedProject.assets.begin(), packedProject.assets.end(),
        [&](const Asset& asset) { return asset.id == originalUnrelated.assetId; });
    REQUIRE(packedUnrelatedAsset != packedProject.assets.end());
    CHECK(packedUnrelatedAsset->contentHash == unrelatedHash);
    for (const std::string_view id : {std::string_view{retainedSourceId},
                                      std::string_view{fixture.sourceAssetId},
                                      std::string_view{originalUnrelated.assetId},
                                      std::string_view{baked.assetId}}) {
        const auto status = std::find_if(statuses.begin(), statuses.end(),
            [&](const AssetStatus& assetStatus) { return assetStatus.assetId == id; });
        REQUIRE(status != statuses.end());
        CHECK(status->status == "available");
    }

    const auto packedPcm = decode_audio_file(reopened->projectRoot() / packedOutput->uri);
    REQUIRE(packedPcm.has_value());
    CHECK(packedPcm->samples.size() == 139'200);
    const auto playback = renderSoloAudioTrack(
        packedProject, reopened->projectRoot(), fixture.trackId, 72'000, 211'200);
    REQUIRE(playback.size() == 139'200);
    float playbackPeak = 0.0F;
    bool playbackFinite = true;
    for (const Stereo sample : playback) {
        playbackFinite = playbackFinite && std::isfinite(sample.l) && std::isfinite(sample.r);
        playbackPeak = std::max(playbackPeak, std::max(std::abs(sample.l), std::abs(sample.r)));
    }
    CHECK(playbackFinite);
    CHECK(playbackPeak > 0.1F);

    RestoreElasticEditRequest restore;
    restore.branch = "main";
    restore.expectedHead = reopened->state(fixture.studio).headRevision;
    restore.clipId = fixture.clipId;
    const auto restored = reopened->restoreElasticSource(fixture.studio, restore);
    REQUIRE(restored.ok);
    const Project restoredProject = reopened->snapshot(fixture.studio);
    const Clip& restoredClip = requireTestClip(restoredProject, fixture.clipId);
    CHECK(restoredClip.timebase == original.timebase);
    CHECK(restoredClip.start == original.start);
    CHECK(restoredClip.length == original.length);
    CHECK(restoredClip.assetId == retainedSourceId);
    const auto restoredSource = std::find_if(restoredProject.assets.begin(), restoredProject.assets.end(),
        [&](const Asset& asset) { return asset.id == retainedSourceId; });
    REQUIRE(restoredSource != restoredProject.assets.end());
    CHECK(restoredSource->contentHash == fixture.sourceHash);
    CHECK(restoredClip.sourceStartFrame == original.sourceStartFrame);
    CHECK(restoredClip.sourceEndFrame == original.sourceEndFrame);
    CHECK(restoredClip.extensions.rawValues == original.extensions.rawValues);
    CHECK(std::any_of(restoredProject.clips.begin(), restoredProject.clips.end(),
        [&](const Clip& clip) { return clip.id == unrelatedClip.clipId; }));
    const Clip& restoredUnrelated = requireTestClip(restoredProject, unrelatedClip.clipId);
    CHECK(restoredUnrelated.id == originalUnrelated.id);
    CHECK(restoredUnrelated.trackId == originalUnrelated.trackId);
    CHECK(restoredUnrelated.assetId == originalUnrelated.assetId);
    CHECK(restoredUnrelated.timebase == originalUnrelated.timebase);
    CHECK(restoredUnrelated.start == originalUnrelated.start);
    CHECK(restoredUnrelated.length == originalUnrelated.length);
    CHECK(restoredUnrelated.sourceStartFrame == originalUnrelated.sourceStartFrame);
    CHECK(restoredUnrelated.sourceEndFrame == originalUnrelated.sourceEndFrame);
    CHECK(restoredUnrelated.extensions.rawValues == originalUnrelated.extensions.rawValues);
    const auto restoredUnrelatedAsset = std::find_if(
        restoredProject.assets.begin(), restoredProject.assets.end(),
        [&](const Asset& asset) { return asset.id == originalUnrelated.assetId; });
    REQUIRE(restoredUnrelatedAsset != restoredProject.assets.end());
    CHECK(restoredUnrelatedAsset->contentHash == unrelatedHash);
    CHECK_FALSE(std::filesystem::exists(fixture.workspace.repository));
    CHECK_FALSE(std::filesystem::exists(fixture.workspace.source));
    CHECK_FALSE(std::filesystem::exists(replacementPath));
    CHECK(std::filesystem::exists(movedReplacement));
    CHECK_FALSE(std::filesystem::exists(unrelatedSourcePath));
    CHECK(std::filesystem::exists(movedUnrelated));
}
TEST_CASE("P3 elastic edit: rate conversion clamps the selected source's final frame") {
    using namespace divisi;
    ElasticWorkspace workspace("resample-boundary");
    std::vector<Stereo> sourceSamples(48'002, Stereo{});
    sourceSamples[0] = {0.8F, -0.8F};       // excluded prefix
    sourceSamples[48'000] = {0.4F, -0.3F};  // final selected frame
    sourceSamples[48'001] = {-0.4F, 0.3F}; // excluded suffix
    const auto input = write_wav(
        workspace.source, sourceSamples, 24'000, WavEncoding::float32);
    REQUIRE(input.has_value());
    auto session = Session::createNew(
        workspace.repository, testProject(), testOptions());
    const ClientContext studio = ClientContext::trustedStudio();
    AudioClipImportRequest import;
    import.sourcePath = workspace.source;
    import.branch = "main";
    import.expectedHead = session->state(studio).headRevision;
    import.sourceStartFrame = 1;
    import.sourceEndFrame = 48'001;
    const auto imported = session->importAudioClip(studio, import);
    REQUIRE(imported.ok);

    const Project snapshot = session->snapshot(studio);
    ElasticEditRequest request;
    request.branch = "main";
    request.expectedHead = snapshot.revisionId;
    request.clipId = imported.clipId;
    request.mode = ElasticEditMode::fixedDuration;
    request.fixedDurationFrames = 96'000;
    const auto plan = plan_elastic_edit(snapshot, request);
    REQUIRE(plan.has_value());
    CHECK(plan->sourceStartFrame == 1);
    CHECK(plan->sourceEndFrame == 48'001);
    CHECK(plan->sourceProjectFrames == 96'000);
    CHECK(plan->identity);

    auto preparedResult = prepare_elastic_edit(
        snapshot, session->projectRoot(), request);
    REQUIRE(preparedResult.has_value());
    PreparedElasticEdit prepared = std::move(preparedResult.value());
    const auto baked = session->commitElasticEdit(studio, prepared);
    REQUIRE(baked.ok);
    const Project bakedProject = session->snapshot(studio);
    const auto outputAsset = std::find_if(bakedProject.assets.begin(), bakedProject.assets.end(),
        [&](const Asset& asset) { return asset.id == baked.assetId; });
    REQUIRE(outputAsset != bakedProject.assets.end());
    const auto output = decode_audio_file(session->projectRoot() / outputAsset->uri);
    REQUIRE(output.has_value());
    REQUIRE(output->samples.size() == 96'000);
    CHECK(std::abs(output->samples[output->samples.size() - 2].l - 0.4F) < 1e-6F);
    CHECK(std::abs(output->samples[output->samples.size() - 2].r + 0.3F) < 1e-6F);
    CHECK(std::abs(output->samples.back().l - 0.4F) < 1e-6F);
    CHECK(std::abs(output->samples.back().r + 0.3F) < 1e-6F);
}

TEST_CASE("P3 elastic edit: stale, missing, denied and cancelled work fails closed") {
    using namespace divisi;
    ElasticFixture fixture("fail-closed");
    Project snapshot = fixture.session->snapshot(fixture.studio);
    ElasticEditRequest request = fixture.fixedRequest();
    auto preparedResult = prepare_elastic_edit(snapshot, fixture.session->projectRoot(), request);
    REQUIRE(preparedResult.has_value());
    PreparedElasticEdit prepared = std::move(preparedResult.value());

    ClientContext untrusted;
    untrusted.clientId = "elastic.untrusted";
    const auto denied = fixture.session->commitElasticEdit(untrusted, prepared);
    CHECK_FALSE(denied.ok);
    CHECK(denied.code == "PERMISSION_DENIED");

    std::stop_source cancellation;
    cancellation.request_stop();
    const auto cancelled = prepare_elastic_edit(snapshot, fixture.session->projectRoot(), request,
                                                 cancellation.get_token());
    CHECK_FALSE(cancelled.has_value());
    CHECK(cancelled.error().code == "CANCELLED");

    AudioClipImportRequest unrelated;
    unrelated.sourcePath = fixture.workspace.source;
    unrelated.branch = "main";
    unrelated.expectedHead = fixture.session->state(fixture.studio).headRevision;
    unrelated.trackId = fixture.trackId;
    unrelated.start = MusicalTime{4};
    unrelated.sourceStartFrame = 1'000;
    unrelated.sourceEndFrame = 49'000;
    REQUIRE(fixture.session->importAudioClip(fixture.studio, unrelated).ok);
    const auto stale = fixture.session->commitElasticEdit(fixture.studio, prepared);
    CHECK_FALSE(stale.ok);
    CHECK(stale.code == "STALE_REVISION");
    const Project beforeSaveAs = fixture.session->snapshot(fixture.studio);
    request.expectedHead = beforeSaveAs.revisionId;
    auto locationPreparedResult = prepare_elastic_edit(
        beforeSaveAs, fixture.session->projectRoot(), request);
    REQUIRE(locationPreparedResult.has_value());
    PreparedElasticEdit locationPrepared = std::move(locationPreparedResult.value());
    const auto savedAsRoot = fixture.workspace.base / "saved-as.divisi";
    const auto savedAs = fixture.session->saveAs(savedAsRoot, fixture.studio, true);
    REQUIRE(savedAs.ok);
    CHECK(fixture.session->projectRoot() == savedAsRoot);
    const auto wrongLocation = fixture.session->commitElasticEdit(fixture.studio, locationPrepared);
    CHECK_FALSE(wrongLocation.ok);
    CHECK(wrongLocation.code == "PROJECT_LOCATION_CHANGED");

    const Project latest = fixture.session->snapshot(fixture.studio);
    request.expectedHead = latest.revisionId;
    const auto source = std::find_if(latest.assets.begin(), latest.assets.end(), [&](const Asset& asset) {
        return asset.id == fixture.sourceAssetId;
    });
    REQUIRE(source != latest.assets.end());
    std::filesystem::remove(fixture.session->projectRoot() / source->uri);
    const auto missing = prepare_elastic_edit(latest, fixture.session->projectRoot(), request);
    CHECK_FALSE(missing.has_value());
    CHECK(missing.error().code == "MISSING_SOURCE");
}
