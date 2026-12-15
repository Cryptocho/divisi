#include <divisi/audio_recording.hpp>
#include <divisi/demo.hpp>
#include <divisi/engine.hpp>
#include <divisi/media.hpp>
#include <divisi/pack.hpp>
#include <divisi/session.hpp>
#include <divisi/timeline_clock.hpp>

#include <doctest/doctest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <set>
#include <thread>
#include <utility>
#include <vector>

namespace {
using namespace divisi;
using Json = nlohmann::json;

struct ScratchRoot {
    std::filesystem::path path;
    explicit ScratchRoot(std::string_view name) {
        static std::atomic_uint64_t sequence{0};
        path = std::filesystem::current_path() / "build" / "p3-audio-recording" /
            (std::string(name) + "-" + std::to_string(sequence.fetch_add(1)));
        std::filesystem::remove_all(path);
        std::filesystem::create_directories(path);
    }
    ~ScratchRoot() { std::filesystem::remove_all(path); }
};

[[nodiscard]] SessionOptions testOptions() {
    SessionOptions options;
    options.compileCandidate = [](const Project&) -> std::optional<std::string> {
        return std::nullopt;
    };
    return options;
}

[[nodiscard]] Project audioProject(std::vector<std::string> audioTracks = {"audio.main"}) {
    Project project;
    project.id = "project.audio-recording";
    project.name = "P3 Audio Recording Fixture";
    project.sampleRate = 48'000;
    Track master;
    master.id = "track.master";
    master.name = "Master";
    master.kind = TrackKind::master;
    master.order = 0;
    project.tracks.push_back(master);
    std::int32_t order = 1;
    for (const auto& id : audioTracks) {
        Track track;
        track.id = id;
        track.name = id;
        track.kind = TrackKind::audio;
        track.order = order++;
        track.outputId = master.id;
        project.tracks.push_back(std::move(track));
    }
    return project;
}

[[nodiscard]] std::unique_ptr<Session> createSession(
    const std::filesystem::path& root, Project project) {
    return Session::createNew(root, std::move(project), testOptions());
}

[[nodiscard]] Json rpc(Session& session, std::string_view method, Json params,
                       const ClientContext& client, std::string id) {
    return session.dispatch({{"jsonrpc", "2.0"}, {"id", std::move(id)},
                             {"method", method}, {"params", std::move(params)}}, client);
}

[[nodiscard]] std::string commitOps(Session& session, const ClientContext& client,
                                    std::string_view expectedHead, Json operations,
                                    std::string_view key) {
    const auto edited = rpc(session, "edit", {
        {"branch", "main"}, {"base_revision", std::string(expectedHead)},
        {"idempotency_key", std::string(key) + ".edit"},
        {"label", std::string(key)}, {"ops", std::move(operations)},
    }, client, std::string(key) + ".edit.request");
    if (!edited.contains("result")) return {};
    const auto transaction = edited.at("result").at("transaction_id").get<std::string>();
    const auto committed = rpc(session, "commit", {
        {"branch", "main"}, {"transaction_id", transaction},
        {"expected_head", std::string(expectedHead)},
        {"idempotency_key", std::string(key) + ".commit"},
    }, client, std::string(key) + ".commit.request");
    if (!committed.contains("result")) return {};
    return committed.at("result").at("revision").get<std::string>();
}

[[nodiscard]] AudioTakeRequest takeRequest(
    const Project& project, std::string takeId,
    std::uint64_t start, std::uint64_t end,
    std::vector<AudioTakeRoute> routes,
    AudioTakeMode mode = AudioTakeMode::record) {
    AudioTakeRequest request;
    request.takeId = std::move(takeId);
    request.projectId = project.id;
    request.sessionIdentity = "p3-audio-recording-test";
    request.branch = "main";
    request.expectedHead = project.revisionId;
    request.sessionEpoch = 17;
    request.sourceSerial = "synthetic.source";
    request.mode = mode;
    request.startFrame = start;
    request.endFrame = end;
    request.sampleRate = project.sampleRate;
    request.sourceChannels = 2;
    request.expectedClockId = 77;
    request.routes = std::move(routes);
    return request;
}

[[nodiscard]] AudioCycle cycle(std::uint64_t position, std::uint32_t frames,
                               std::uint32_t rate = 48'000) {
    return AudioCycle{77, position, frames, rate, 1, 0,
        static_cast<std::uint32_t>(AudioCycleFlag::position_valid)};
}

[[nodiscard]] AudioTakeReport captureTake(
    Session& session, const ClientContext& user, const AudioTakeRequest& request,
    const std::vector<float>& left, const std::vector<float>& right,
    std::optional<std::size_t> firstBlockWithMissingRight = std::nullopt,
    bool interruptAfterFirstBlock = false, std::uint32_t blockFrames = 8) {
    const Project project = session.snapshot(user, request.branch);
    if (const auto placementError = validate_audio_take_placement(project, request))
        throw std::runtime_error("placement preflight rejected test take: " + *placementError);
    auto storage = make_audio_take_storage(session.projectRoot());
    AudioTakeRecorder recorder;
    std::string error;
    if (!recorder.begin(request, project, *storage, error))
        throw std::runtime_error("recorder begin failed: " + error);

    const std::uint64_t length = request.endFrame - request.startFrame;
    if (left.size() != length || right.size() != length)
        throw std::runtime_error("capture fixture length does not match request");
    std::size_t blockIndex = 0;
    for (std::uint64_t offset = 0; offset < length; offset += blockFrames, ++blockIndex) {
        if (interruptAfterFirstBlock && blockIndex != 0) break;
        const auto frames = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(blockFrames, length - offset));
        const bool rightValid = !firstBlockWithMissingRight ||
            blockIndex < *firstBlockWithMissingRight;
        const float* planes[] = {
            left.data() + static_cast<std::ptrdiff_t>(offset),
            rightValid ? right.data() + static_cast<std::ptrdiff_t>(offset) : nullptr,
        };
        const std::uint64_t graphPosition = 1'000 + offset;
        const auto stamp = cycle(graphPosition, frames, project.sampleRate);
        const AudioInputBlock input{stamp, planes, frames, project.sampleRate, 2,
                                    rightValid ? std::uint64_t{3} : std::uint64_t{1}};
        if (!recorder.push_input(input)) throw std::runtime_error("capture input block was rejected");
        recorder.publish_output(AudioTakeOutputCycle{
            stamp, request.startFrame + offset, true});
        std::this_thread::yield();
        if (interruptAfterFirstBlock) {
            recorder.interrupt(AudioTakeReason::sourceDisconnected);
            break;
        }
    }
    return recorder.drain();
}

[[nodiscard]] AudioTakeAcceptance acceptRequest(const AudioTakeSummary& summary,
                                                bool partial, bool recovered) {
    AudioTakeAcceptance request;
    request.takeId = summary.takeId;
    request.projectId = summary.projectId;
    request.sessionIdentity = summary.sessionIdentity;
    request.sessionEpoch = summary.sessionEpoch;
    request.branch = summary.branch;
    request.expectedHead = summary.expectedHead;
    request.acceptPartial = partial;
    request.acceptRecovered = recovered;
    return request;
}

[[nodiscard]] AudioTakeDiscard discardRequest(const AudioTakeSummary& summary) {
    AudioTakeDiscard request;
    request.takeId = summary.takeId;
    request.projectId = summary.projectId;
    request.sessionIdentity = summary.sessionIdentity;
    request.sessionEpoch = summary.sessionEpoch;
    request.branch = summary.branch;
    request.expectedHead = summary.expectedHead;
    request.takeBaseRevision = summary.expectedHead;
    return request;
}

[[nodiscard]] std::vector<Stereo> renderProject(const Project& project,
                                               const std::filesystem::path& root,
                                               std::size_t frames,
                                               std::string_view audibleTrack) {
    auto decoded = load_project_assets(project, root);
    if (!decoded) throw std::runtime_error("test project assets failed to load: " + decoded.error().message);
    const auto views = make_audio_asset_views(*decoded);
    std::vector<std::string_view> muted;
    for (const auto& track : project.tracks) {
        if (track.kind != TrackKind::master && track.id != audibleTrack) muted.push_back(track.id);
    }
    EngineCompileOptions compileOptions;
    compileOptions.assets = views;
    compileOptions.mutedTrackIds = muted;
    EngineConfig config;
    config.sampleRate = project.sampleRate;
    config.maxFrames = 64;
    std::string error;
    auto engine = Engine::compile(project, config, compileOptions, &error);
    if (!engine) throw std::runtime_error("test engine compile failed: " + error);
    std::vector<float> left(frames);
    std::vector<float> right(frames);
    const auto maxBlockFrames = static_cast<std::size_t>(engine->max_frames());
    for (std::size_t offset = 0; offset < frames;) {
        const auto blockFrames = static_cast<std::uint32_t>(
            std::min(maxBlockFrames, frames - offset));
        if (!engine->render(left.data() + offset, right.data() + offset, blockFrames))
            throw std::runtime_error("test engine render failed");
        offset += blockFrames;
    }
    std::vector<Stereo> result;
    result.reserve(frames);
    for (std::size_t index = 0; index < frames; ++index)
        result.push_back({left[index], right[index]});
    return result;
}

[[nodiscard]] std::vector<float> rangeValues(std::size_t count, float base, float step) {
    std::vector<float> result(count);
    for (std::size_t index = 0; index < count; ++index)
        result[index] = base + step * static_cast<float>(index);
    return result;
}

[[nodiscard]] std::vector<Stereo> monoFrames(const std::vector<float>& values) {
    std::vector<Stereo> result;
    result.reserve(values.size());
    for (const float value : values) result.push_back({value, value});
    return result;
}

} // namespace

TEST_CASE("p3-audio-recording: pure placement preflight checks stale identity, routes and punch masks") {
    Project project = audioProject({"audio.one", "audio.two"});
    project.revisionId = "revision.base";
    AudioTakeRequest request = takeRequest(project, "00000000-0000-4000-8000-000000000001",
        2, 4, {{"audio.one", 0, std::nullopt}}, AudioTakeMode::punch);
    CHECK_FALSE(validate_audio_take_placement(project, request).has_value());

    AudioTakeRequest stale = request;
    stale.expectedHead = "revision.stale";
    CHECK(validate_audio_take_placement(project, stale).has_value());

    AudioTakeRequest badRoute = request;
    badRoute.routes[0].trackId = "missing.track";
    CHECK(validate_audio_take_placement(project, badRoute).has_value());

    Asset source;
    source.id = "asset.loop-test";
    source.contentHash = std::string(64, 'a');
    source.mediaType = "audio/wav";
    source.uri = "assets/" + source.contentHash;
    source.sampleRate = project.sampleRate;
    source.channels = 2;
    source.frames = 16;
    project.assets.push_back(source);
    Clip old;
    old.id = "clip.loop-test";
    old.trackId = "audio.one";
    old.timebase = ClipTimebase::absolute;
    old.assetId = source.id;
    old.sourceStartFrame = 2;
    old.sourceEndFrame = 5; // The three-frame source period is [2,5).
    old.loop = true;
    old.absoluteFrameAnchor = 0;
    old.absoluteDurationFrames = 16;
    project.clips.push_back(old);
    CHECK_FALSE(validate_audio_take_placement(project, request).has_value());

    project.clips.back().loop = false;
    CHECK_FALSE(validate_audio_take_placement(project, request).has_value());
    Clip unrelatedLoop = old;
    unrelatedLoop.id = "clip.unrelated-loop";
    unrelatedLoop.loop = true;
    unrelatedLoop.absoluteFrameAnchor = 32;
    project.clips.push_back(unrelatedLoop);
    CHECK_FALSE(validate_audio_take_placement(project, request).has_value());

    Project mixedRate = audioProject();
    mixedRate.revisionId = "revision.base";
    Asset nonIntegral = source;
    nonIntegral.id = "asset.44100";
    nonIntegral.sampleRate = 44'100;
    nonIntegral.frames = 1'000;
    mixedRate.assets.push_back(nonIntegral);
    Clip mixedClip;
    mixedClip.id = "clip.44100";
    mixedClip.trackId = "audio.main";
    mixedClip.timebase = ClipTimebase::absolute;
    mixedClip.assetId = nonIntegral.id;
    mixedClip.sourceStartFrame = 0;
    mixedClip.sourceEndFrame = 1'000;
    mixedClip.absoluteFrameAnchor = 0;
    mixedClip.absoluteDurationFrames = 1'000;
    mixedRate.clips.push_back(mixedClip);
    AudioTakeRequest mixedRequest = takeRequest(mixedRate,
        "00000000-0000-4000-8000-000000000002", 8, 16,
        {{"audio.main", 0, std::nullopt}}, AudioTakeMode::punch);
    const auto mixedError = validate_audio_take_placement(mixedRate, mixedRequest);
    CHECK_FALSE(mixedError.has_value());
}

TEST_CASE("p3-audio-recording: preflight accounts for media limits and identical routed PCM dedup") {
    Project project = audioProject({"audio.one", "audio.two"});
    project.revisionId = "revision.base";
    auto identicalRoutesProject = project;
    AudioTakeRequest identicalRoutes = takeRequest(identicalRoutesProject,
        "00000000-0000-4000-8000-000000000004", 0, 12'000'000,
        {{"audio.one", 0, std::nullopt}, {"audio.two", 0, std::nullopt}});
    CHECK_FALSE(validate_audio_take_placement(identicalRoutesProject, identicalRoutes).has_value());
    identicalRoutes.routes[1].inputLeftChannel = 1;
    const auto routedLimit = validate_audio_take_placement(identicalRoutesProject, identicalRoutes);
    REQUIRE(routedLimit.has_value());
    CHECK(routedLimit->find("20,000,000 unique routed-PCM") != std::string::npos);
    for (const auto& [id, frames] : std::array<std::pair<const char*, std::uint64_t>, 2>{
             std::pair{"asset.large.a", 48'000'000ULL},
             std::pair{"asset.large.b", 47'000'000ULL}}) {
        Asset asset;
        asset.id = id;
        asset.contentHash = std::string(64, id[12] == 'a' ? 'b' : 'c');
        asset.mediaType = "audio/wav";
        asset.uri = "assets/" + asset.contentHash;
        asset.sampleRate = project.sampleRate;
        asset.channels = 2;
        asset.frames = frames;
        project.assets.push_back(std::move(asset));
    }
    AudioTakeRequest request = takeRequest(project,
        "00000000-0000-4000-8000-000000000003", 0, 5'000'000,
        {{"audio.one", 0, std::nullopt}, {"audio.two", 0, std::nullopt}});
    CHECK_FALSE(validate_audio_take_placement(project, request).has_value());
    request.routes[1].inputLeftChannel = 1;
    const auto budgetError = validate_audio_take_placement(project, request);
    REQUIRE(budgetError.has_value());
    CHECK(budgetError->find("100,000,000-frame") != std::string::npos);
}

TEST_CASE("p3-audio-recording: trusted multi-track acceptance preserves ordered partial spans and clone identity") {
    ScratchRoot scratch("multitrack");
    auto project = audioProject({"audio.left", "audio.right"});
    auto session = createSession(scratch.path / "project.divisi", std::move(project));
    const auto user = ClientContext::trustedStudio();
    const Project before = session->snapshot(user);
    const auto state = session->state(user);
    auto request = takeRequest(before, "00000000-0000-4000-8000-000000000011",
        100, 116, {{"audio.left", 0, std::nullopt}, {"audio.right", 1, std::nullopt}});
    REQUIRE_FALSE(validate_audio_take_placement(before, request).has_value());
    const auto left = rangeValues(16, 0.1F, 0.01F);
    const auto right = rangeValues(16, 0.4F, 0.01F);
    const auto captured = captureTake(*session, user, request, left, right, 1);
    CHECK(captured.state == AudioTakeState::finalized);
    REQUIRE(captured.routes.size() == 2);
    CHECK(captured.routes[0].trackId == "audio.left");
    CHECK(captured.routes[1].trackId == "audio.right");
    const std::string badTakeId = "00000000-0000-4000-8000-000000000099";
    const auto badTakeDirectory = session->projectRoot() / "recordings" / badTakeId;
    std::filesystem::create_directories(badTakeDirectory);
    {
        std::ofstream badManifest(badTakeDirectory / "manifest.json", std::ios::binary);
        badManifest << "{ malformed manifest";
    }

    const auto listed = session->listRecoverableAudioTakes(user, "main");
    REQUIRE(listed.ok);
    REQUIRE(listed.takes.size() == 1);
    REQUIRE(listed.diagnostics.size() == 1);
    CHECK(listed.diagnostics.front().takeId == badTakeId);
    const auto& summary = listed.takes.front();
    CHECK(summary.partial);
    CHECK_FALSE(summary.recovered);
    REQUIRE(summary.routes.size() == 2);
    CHECK(summary.routes[0].trackId == "audio.left");
    CHECK(summary.routes[1].trackId == "audio.right");
    REQUIRE(summary.gaps.size() == 1);
    CHECK(summary.gaps.front().routeMask == 2);

    ClientContext untrusted;
    untrusted.clientId = "untrusted-audio-client";
    untrusted.permissions = {Permission::readProject, Permission::writeMain};
    untrusted.readableBranches.insert("main");
    untrusted.writableBranches.insert("main");
    CHECK_FALSE(session->listRecoverableAudioTakes(untrusted, "main").ok);
    const auto denied = session->acceptAudioTake(untrusted, acceptRequest(summary, true, false));
    CHECK_FALSE(denied.ok);
    CHECK(denied.code == "PERMISSION_DENIED");
    const auto deniedDiscard = session->discardAudioTake(untrusted, discardRequest(summary));
    CHECK_FALSE(deniedDiscard.ok);
    CHECK(deniedDiscard.code == "PERMISSION_DENIED");

    auto stale = acceptRequest(summary, true, false);
    stale.expectedHead = "revision.stale";
    const auto staleResult = session->acceptAudioTake(user, stale);
    CHECK_FALSE(staleResult.ok);
    CHECK(staleResult.code == "STALE_REVISION");
    CHECK(session->state(user).headRevision == state.headRevision);

    // A byte-for-byte copied take tree under a cloned root retains project ID and
    // head but must be rejected by the storage's original-root device/inode pin.
    const auto cloneRoot = scratch.path / "clone.divisi";
    cloneRepository(session->projectRoot(), cloneRoot);
    const auto sourceTake = session->projectRoot() / "recordings" / request.takeId;
    const auto copiedTakeRoot = cloneRoot / "recordings";
    std::filesystem::create_directories(copiedTakeRoot);
    std::filesystem::copy(sourceTake, copiedTakeRoot / request.takeId,
                          std::filesystem::copy_options::recursive);
    auto clone = Session::open(cloneRoot, testOptions());
    const auto cloneList = clone->listRecoverableAudioTakes(user, "main");
    CHECK(cloneList.takes.empty());
    const auto rejectedCloneAccept = clone->acceptAudioTake(
        user, acceptRequest(summary, true, false));
    CHECK_FALSE(rejectedCloneAccept.ok);
    auto cloneDiscard = discardRequest(summary);
    cloneDiscard.expectedHead = clone->state(user).headRevision;
    const auto rejectedCloneDiscard = clone->discardAudioTake(user, cloneDiscard);
    CHECK_FALSE(rejectedCloneDiscard.ok);

    const auto accepted = session->acceptAudioTake(user, acceptRequest(summary, true, false));
    REQUIRE(accepted.ok);
    CHECK(session->listRecoverableAudioTakes(user, "main").takes.empty());
    const Project after = session->snapshot(user);
    std::vector<const Clip*> committed;
    for (const auto& clip : after.clips) {
        if (clip.extensions.rawValues.contains("audio_take_provenance")) committed.push_back(&clip);
    }
    REQUIRE(committed.size() == 2);
    CHECK(committed[0]->trackId == "audio.left");
    CHECK(committed[1]->trackId == "audio.right");
    CHECK(committed[0]->absoluteFrameAnchor == 100);
    CHECK(committed[0]->absoluteDurationFrames == 16);
    CHECK(committed[1]->absoluteFrameAnchor == 100);
    CHECK(committed[1]->absoluteDurationFrames == 8);
    const Json leftMeta = Json::parse(committed[0]->extensions.rawValues.at("audio_take_provenance"));
    const Json rightMeta = Json::parse(committed[1]->extensions.rawValues.at("audio_take_provenance"));
    CHECK(leftMeta.at("partial").get<bool>());
    REQUIRE(leftMeta.at("routes").size() == 2);
    CHECK(leftMeta.at("routes").at(0) == "audio.left");
    CHECK(leftMeta.at("routes").at(1) == "audio.right");
    CHECK(leftMeta.at("gaps").size() == 1);
    CHECK(rightMeta.at("gap_metadata_ref").get<std::string>() == committed[0]->id);
    CHECK_FALSE(rightMeta.contains("gaps"));
    CHECK(leftMeta.dump().find("recordings/") == std::string::npos);

    const auto resolved = load_project_assets(after, session->projectRoot());
    REQUIRE(resolved.has_value());
    for (const Clip* clip : committed) {
        const auto& pcm = resolved->at(clip->assetId);
        CHECK(pcm.sampleRate == 48'000);
        CHECK(pcm.samples.size() == clip->absoluteDurationFrames);
        CHECK(clip->sourceStartFrame == 0);
    }
    const auto leftClip = std::find_if(committed.begin(), committed.end(), [](const Clip* clip) {
        return clip->trackId == "audio.left";
    });
    REQUIRE(leftClip != committed.end());
    const auto& leftPcm = resolved->at((*leftClip)->assetId);
    CHECK(leftPcm.samples[0].l == doctest::Approx(left[0]));
    CHECK(leftPcm.samples[15].l == doctest::Approx(left[15]));
    const auto rightClip = std::find_if(committed.begin(), committed.end(), [](const Clip* clip) {
        return clip->trackId == "audio.right";
    });
    REQUIRE(rightClip != committed.end());
    const auto& rightPcm = resolved->at((*rightClip)->assetId);
    CHECK(rightPcm.samples[0].l == doctest::Approx(right[0]));
    CHECK(rightPcm.samples[7].l == doctest::Approx(right[7]));
}

TEST_CASE("p3-audio-recording: explicit discard reclaims pending data without a project commit") {
    ScratchRoot scratch("discard");
    auto session = createSession(scratch.path / "project.divisi", audioProject());
    const auto user = ClientContext::trustedStudio();
    const Project project = session->snapshot(user);
    const auto beforeHead = session->state(user).headRevision;
    auto request = takeRequest(project, "00000000-0000-4000-8000-000000000021",
        20, 28, {{"audio.main", 0, std::nullopt}});
    const auto samples = rangeValues(8, 0.2F, 0.01F);
    (void)captureTake(*session, user, request, samples, samples);
    const auto listed = session->listRecoverableAudioTakes(user, "main");
    REQUIRE(listed.ok);
    REQUIRE(listed.takes.size() == 1);
    const auto staleDiscard = [&] {
        auto discard = discardRequest(listed.takes.front());
        discard.expectedHead = "revision.stale";
        return session->discardAudioTake(user, discard);
    }();
    CHECK_FALSE(staleDiscard.ok);
    auto compatibilityDiscard = discardRequest(listed.takes.front());
    compatibilityDiscard.takeBaseRevision.clear();
    const auto discarded = session->discardAudioTake(user, compatibilityDiscard);
    REQUIRE(discarded.ok);
    CHECK(session->state(user).headRevision == beforeHead);
    CHECK(session->listRecoverableAudioTakes(user, "main").takes.empty());
}

TEST_CASE("p3-audio-recording: an unrelated spoofed history label cannot suppress acceptance") {
    ScratchRoot scratch("spoof-label");
    auto session = createSession(scratch.path / "project.divisi", audioProject());
    const auto user = ClientContext::trustedStudio();
    const std::string takeId = "00000000-0000-4000-8000-000000000026";
    const auto seed = rangeValues(8, 0.1F, 0.01F);
    const auto sourcePath = scratch.path / "spoof-label.wav";
    REQUIRE(write_wav(sourcePath, monoFrames(seed), 48'000, WavEncoding::float32).has_value());
    AudioClipImportRequest import;
    import.sourcePath = sourcePath;
    import.branch = "main";
    import.expectedHead = session->state(user).headRevision;
    import.trackId = "audio.main";
    import.sourceEndFrame = seed.size();
    import.label = "Accept audio take " + takeId;
    REQUIRE(session->importAudioClip(user, import).ok);

    const Project before = session->snapshot(user);
    auto request = takeRequest(before, takeId, 20, 28,
                               {{"audio.main", 0, std::nullopt}});
    const auto samples = rangeValues(8, 0.4F, 0.01F);
    (void)captureTake(*session, user, request, samples, samples);
    const auto pending = session->listRecoverableAudioTakes(user, "main");
    REQUIRE(pending.ok);
    REQUIRE(pending.takes.size() == 1);
    const auto accepted = session->acceptAudioTake(user,
        acceptRequest(pending.takes.front(), false, false));
    REQUIRE(accepted.ok);
    CHECK(session->snapshot(user).clips.size() == 2);
}

TEST_CASE("p3-audio-recording: a real project head change invalidates an armed take") {
    ScratchRoot scratch("stale-head");
    auto session = createSession(scratch.path / "project.divisi", audioProject());
    const auto user = ClientContext::trustedStudio();
    const Project frozen = session->snapshot(user);
    auto request = takeRequest(frozen, "00000000-0000-4000-8000-000000000025",
        20, 28, {{"audio.main", 0, std::nullopt}});
    const auto samples = rangeValues(8, 0.2F, 0.01F);
    (void)captureTake(*session, user, request, samples, samples);
    const auto pending = session->listRecoverableAudioTakes(user, "main");
    REQUIRE(pending.ok);
    REQUIRE(pending.takes.size() == 1);

    const auto sourcePath = scratch.path / "unrelated-edit.wav";
    REQUIRE(write_wav(sourcePath, monoFrames(samples), 48'000, WavEncoding::float32).has_value());
    AudioClipImportRequest import;
    import.sourcePath = sourcePath;
    import.branch = "main";
    import.expectedHead = session->state(user).headRevision;
    import.trackId = "audio.main";
    import.sourceEndFrame = samples.size();
    REQUIRE(session->importAudioClip(user, import).ok);
    const auto changedHead = session->state(user).headRevision;
    CHECK(changedHead != pending.takes.front().expectedHead);

    const auto stale = session->acceptAudioTake(user,
        acceptRequest(pending.takes.front(), false, false));
    CHECK_FALSE(stale.ok);
    CHECK(stale.code == "STALE_REVISION");
    CHECK(session->state(user).headRevision == changedHead);
    CHECK(session->listRecoverableAudioTakes(user, "main").takes.size() == 1);
    const auto staleDiscard = session->discardAudioTake(
        user, discardRequest(pending.takes.front()));
    CHECK_FALSE(staleDiscard.ok);
    CHECK(staleDiscard.code == "STALE_REVISION");
    auto wrongBaseDiscard = discardRequest(pending.takes.front());
    wrongBaseDiscard.expectedHead = changedHead;
    wrongBaseDiscard.takeBaseRevision = "revision.wrong";
    const auto wrongBase = session->discardAudioTake(user, wrongBaseDiscard);
    CHECK_FALSE(wrongBase.ok);
    CHECK(wrongBase.code == "STALE_TAKE");
    CHECK(session->listRecoverableAudioTakes(user, "main").takes.size() == 1);
    auto refreshedDiscard = discardRequest(pending.takes.front());
    refreshedDiscard.expectedHead = changedHead;
    const auto discarded = session->discardAudioTake(user, refreshedDiscard);
    REQUIRE(discarded.ok);
    CHECK(session->listRecoverableAudioTakes(user, "main").takes.empty());
}

TEST_CASE("p3-audio-recording: recovered partial take needs both confirmations and commits once through undo redo") {
    ScratchRoot scratch("recovered");
    auto session = createSession(scratch.path / "project.divisi", audioProject());
    const auto user = ClientContext::trustedStudio();
    const Project project = session->snapshot(user);
    const auto initialHead = session->state(user).headRevision;
    auto request = takeRequest(project, "00000000-0000-4000-8000-000000000031",
        40, 56, {{"audio.main", 0, std::nullopt}});
    const auto left = rangeValues(16, 0.3F, 0.01F);
    const auto report = captureTake(*session, user, request, left, left,
                                    std::nullopt, true);
    CHECK(report.state == AudioTakeState::interrupted);
    const auto listed = session->listRecoverableAudioTakes(user, "main");
    REQUIRE(listed.ok);
    REQUIRE(listed.takes.size() == 1);
    const auto summary = listed.takes.front();
    CHECK(summary.partial);
    CHECK(summary.recovered);

    const auto missingRecovery = session->acceptAudioTake(user, acceptRequest(summary, true, false));
    CHECK_FALSE(missingRecovery.ok);
    CHECK(missingRecovery.code == "RECOVERY_CONFIRMATION_REQUIRED");
    CHECK(session->state(user).headRevision == initialHead);

    const auto missingPartial = session->acceptAudioTake(user, acceptRequest(summary, false, true));
    CHECK_FALSE(missingPartial.ok);
    CHECK(missingPartial.code == "PARTIAL_CONFIRMATION_REQUIRED");
    CHECK(session->state(user).headRevision == initialHead);

    const auto accepted = session->acceptAudioTake(user, acceptRequest(summary, true, true));
    REQUIRE(accepted.ok);
    CHECK(accepted.revisionId != initialHead);
    const auto after = session->snapshot(user);
    REQUIRE(after.clips.size() == 1);
    const Json metadata = Json::parse(after.clips.front().extensions.rawValues.at("audio_take_provenance"));
    CHECK(metadata.at("recovered").get<bool>());
    CHECK(metadata.at("partial").get<bool>());
    CHECK(metadata.at("reason").get<std::string>() != "none");

    REQUIRE(session->canUndo(user, "main"));
    REQUIRE(session->undo(user, "main").ok);
    CHECK(session->snapshot(user).clips.empty());
    REQUIRE(session->canRedo(user, "main"));
    REQUIRE(session->redo(user, "main").ok);
    REQUIRE(session->snapshot(user).clips.size() == 1);
    const auto repeated = session->acceptAudioTake(user, acceptRequest(summary, true, true));
    CHECK_FALSE(repeated.ok);
    CHECK(repeated.code == "STALE_REVISION");

    const auto packFile = scratch.path / "current-only.divisipack";
    PackOptions packOptions;
    const auto packed = createPack(session->projectRoot(), packFile, packOptions);
    CHECK_FALSE(packed.includesHistory);
    CHECK(packed.includedRevisions.empty());
    REQUIRE(packed.sourceRevisions.size() == 1);
    CHECK(packed.sourceRevisions.front() == session->state(user).headRevision);
    REQUIRE(packed.includedAssets.size() == 1);
    const auto unpackRoot = scratch.path / "unpacked.divisi";
    const auto unpacked = unpackPack(packFile, unpackRoot);
    CHECK(unpacked.projectId == project.id);
    CHECK(unpacked.includedRevisions.size() == 1);
    CHECK_FALSE(std::filesystem::exists(unpackRoot / "recordings"));
}

TEST_CASE("p3-audio-recording: punch masks preserve source, overlap, audible gaps and clip order") {
    ScratchRoot scratch("punch");
    auto project = audioProject();
    auto audioTrack = std::find_if(project.tracks.begin(), project.tracks.end(), [](const Track& item) {
        return item.id == "audio.main";
    });
    REQUIRE(audioTrack != project.tracks.end());
    audioTrack->faderDb = -6.0;
    audioTrack->pan = 0.0;
    auto session = createSession(scratch.path / "project.divisi", std::move(project));
    const auto user = ClientContext::trustedStudio();

    const auto original = rangeValues(32, 0.02F, 0.01F);
    const auto sourcePath = scratch.path / "original.wav";
    REQUIRE(write_wav(sourcePath, monoFrames(original), 48'000, WavEncoding::float32).has_value());
    auto state = session->state(user);
    AudioClipImportRequest import;
    import.sourcePath = sourcePath;
    import.branch = "main";
    import.expectedHead = state.headRevision;
    import.trackId = "audio.main";
    import.sourceEndFrame = original.size();
    const auto imported = session->importAudioClip(user, import);
    REQUIRE(imported.ok);
    const Project importedProject = session->snapshot(user);
    REQUIRE(importedProject.clips.size() == 1);
    const auto originalAssetId = importedProject.clips.front().assetId;
    const auto originalClipId = importedProject.clips.front().id;
    const auto beforeAudio = renderProject(importedProject, session->projectRoot(), 32, "audio.main");
    const double trackGain = std::pow(10.0, -6.0 / 20.0);

    auto request = takeRequest(importedProject, "00000000-0000-4000-8000-000000000041",
        8, 16, {{"audio.main", 0, std::nullopt}}, AudioTakeMode::punch);
    const auto preflight = validate_audio_take_placement(importedProject, request);
    REQUIRE_FALSE(preflight.has_value());
    const auto punch = rangeValues(8, 0.5F, 0.01F);
    const auto captured = captureTake(*session, user, request, punch, punch);
    CHECK(captured.state == AudioTakeState::finalized);
    const auto accepted = session->acceptAudioTake(user, acceptRequest(
        [&] {
            const auto rows = session->listRecoverableAudioTakes(user, "main");
            if (!rows.ok || rows.takes.size() != 1) throw std::runtime_error("take list failed");
            return rows.takes.front();
        }(), false, false));
    REQUIRE(accepted.ok);

    const Project afterFirst = session->snapshot(user);
    const auto committedAudioTrack = std::find_if(afterFirst.tracks.begin(), afterFirst.tracks.end(),
        [](const Track& track) { return track.id == "audio.main"; });
    REQUIRE(committedAudioTrack != afterFirst.tracks.end());
    CHECK(committedAudioTrack->faderDb == doctest::Approx(-6.0));
    CHECK(committedAudioTrack->pan == doctest::Approx(0.0));
    const auto oldClipAfterFirst = std::find_if(afterFirst.clips.begin(), afterFirst.clips.end(),
        [&](const Clip& clip) { return clip.id == originalClipId; });
    REQUIRE(oldClipAfterFirst != afterFirst.clips.end());
    CHECK(oldClipAfterFirst->assetId == originalAssetId);
    CHECK(oldClipAfterFirst->absoluteFrameAnchor == 0);
    CHECK(oldClipAfterFirst->absoluteDurationFrames == 32);
    CHECK(oldClipAfterFirst->sourceStartFrame == 0);
    CHECK(oldClipAfterFirst->sourceEndFrame == 32);
    CHECK(oldClipAfterFirst->playbackMask.size() == 1);
    REQUIRE(oldClipAfterFirst->playbackMask.front().windows.size() == 1);
    CHECK(oldClipAfterFirst->playbackMask.front().takeId == request.takeId);
    CHECK(oldClipAfterFirst->playbackMask.front().anchorFrame == 0);
    CHECK(oldClipAfterFirst->playbackMask.front().sampleRate == 48'000);
    CHECK(oldClipAfterFirst->playbackMask.front().windows.front() == PlaybackWindow{8, 16});
    const auto firstRecorded = std::find_if(afterFirst.clips.begin(), afterFirst.clips.end(),
        [&](const Clip& clip) { return clip.extensions.rawValues.contains("audio_take_provenance"); });
    REQUIRE(firstRecorded != afterFirst.clips.end());
    CHECK(firstRecorded->absoluteFrameAnchor == 8);
    CHECK(firstRecorded->absoluteDurationFrames == 8);

    const auto afterFirstAudio = renderProject(afterFirst, session->projectRoot(), 32, "audio.main");
    for (std::size_t frame = 0; frame < 32; ++frame) {
        const float expected = (frame >= 8 && frame < 16)
            ? punch[frame - 8] * static_cast<float>(trackGain)
            : original[frame] * static_cast<float>(trackGain);
        CHECK(afterFirstAudio[frame].l == doctest::Approx(expected));
        CHECK(afterFirstAudio[frame].r == doctest::Approx(expected));
    }

    const Project beforeGapTake = session->snapshot(user);
    auto gapRequest = takeRequest(beforeGapTake, "00000000-0000-4000-8000-000000000042",
        20, 28, {{"audio.main", 1, std::nullopt}}, AudioTakeMode::punch);
    const auto gapInput = rangeValues(8, 0.7F, 0.01F);
    const auto gapCapture = captureTake(*session, user, gapRequest, gapInput, gapInput,
                                        1, false, 4);
    CHECK(gapCapture.state == AudioTakeState::finalized);
    const auto pendingGap = session->listRecoverableAudioTakes(user, "main");
    REQUIRE(pendingGap.ok);
    REQUIRE(pendingGap.takes.size() == 1);
    REQUIRE(pendingGap.takes.front().partial);
    REQUIRE(pendingGap.takes.front().gaps.size() == 1);
    const auto acceptedGap = session->acceptAudioTake(
        user, acceptRequest(pendingGap.takes.front(), true, false));
    REQUIRE(acceptedGap.ok);

    const Project afterGap = session->snapshot(user);
    const auto oldClipAfterGap = std::find_if(afterGap.clips.begin(), afterGap.clips.end(),
        [&](const Clip& clip) { return clip.id == originalClipId; });
    REQUIRE(oldClipAfterGap != afterGap.clips.end());
    CHECK(oldClipAfterGap->playbackMask.size() == 2);
    REQUIRE(oldClipAfterGap->playbackMask[1].windows.size() == 1);
    CHECK(oldClipAfterGap->playbackMask[1].takeId == gapRequest.takeId);
    CHECK(oldClipAfterGap->playbackMask[1].windows.front() == PlaybackWindow{20, 24});
    const auto afterGapAudio = renderProject(afterGap, session->projectRoot(), 32, "audio.main");
    for (std::size_t frame = 0; frame < 32; ++frame) {
        const float recorded = frame >= 20 && frame < 24
            ? gapInput[frame - 20]
            : frame >= 8 && frame < 16 ? punch[frame - 8] : original[frame];
        const float expected = recorded * static_cast<float>(trackGain);
        CHECK(afterGapAudio[frame].l == doctest::Approx(expected));
        CHECK(afterGapAudio[frame].r == doctest::Approx(expected));
    }

    REQUIRE(session->canUndo(user, "main"));
    REQUIRE(session->undo(user, "main").ok);
    const Project afterUndo = session->snapshot(user);
    const auto oldClipAfterUndo = std::find_if(afterUndo.clips.begin(), afterUndo.clips.end(),
        [&](const Clip& clip) { return clip.id == originalClipId; });
    REQUIRE(oldClipAfterUndo != afterUndo.clips.end());
    CHECK(oldClipAfterUndo->playbackMask.size() == 1);
    const auto undoAudio = renderProject(afterUndo, session->projectRoot(), 32, "audio.main");
    for (std::size_t frame = 0; frame < 32; ++frame) {
        CHECK(undoAudio[frame].l == doctest::Approx(afterFirstAudio[frame].l));
        CHECK(undoAudio[frame].r == doctest::Approx(afterFirstAudio[frame].r));
    }
    REQUIRE(session->canRedo(user, "main"));
    REQUIRE(session->redo(user, "main").ok);
    const Project afterRedo = session->snapshot(user);
    const auto oldClipAfterRedo = std::find_if(afterRedo.clips.begin(), afterRedo.clips.end(),
        [&](const Clip& clip) { return clip.id == originalClipId; });
    REQUIRE(oldClipAfterRedo != afterRedo.clips.end());
    CHECK(oldClipAfterRedo->playbackMask.size() == 2);
    const auto redoAudio = renderProject(afterRedo, session->projectRoot(), 32, "audio.main");
    for (std::size_t frame = 0; frame < 32; ++frame) {
        CHECK(redoAudio[frame].l == doctest::Approx(afterGapAudio[frame].l));
        CHECK(redoAudio[frame].r == doctest::Approx(afterGapAudio[frame].r));
    }

    const auto packFile = scratch.path / "mask-current.divisipack";
    const auto packed = createPack(session->projectRoot(), packFile);
    CHECK_FALSE(packed.includesHistory);
    CHECK(packed.includedRevisions.empty());
    REQUIRE(packed.sourceRevisions.size() == 1);
    CHECK(packed.sourceRevisions.front() == afterRedo.revisionId);
    const auto unpackRoot = scratch.path / "mask-unpacked.divisi";
    const auto unpacked = unpackPack(packFile, unpackRoot);
    CHECK(unpacked.projectId == afterRedo.id);
    CHECK(unpacked.includedRevisions.size() == 1);
    auto reopened = Session::open(unpackRoot, testOptions());
    const Project roundtrip = reopened->snapshot(user);
    CHECK(snapshotSchemaVersion(roundtrip) == 2);
    const auto roundtripOld = std::find_if(roundtrip.clips.begin(), roundtrip.clips.end(),
        [&](const Clip& clip) { return clip.id == originalClipId; });
    REQUIRE(roundtripOld != roundtrip.clips.end());
    CHECK(roundtripOld->playbackMask.size() == 2);
    CHECK_FALSE(std::filesystem::exists(unpackRoot / "recordings"));
    const auto roundtripAudio = renderProject(roundtrip, unpackRoot, 32, "audio.main");
    for (std::size_t frame = 0; frame < 32; ++frame) {
        CHECK(roundtripAudio[frame].l == doctest::Approx(afterGapAudio[frame].l));
        CHECK(roundtripAudio[frame].r == doctest::Approx(afterGapAudio[frame].r));
    }
}

TEST_CASE("p3-audio-recording: mixed-rate loop punch masks preserve original PCM") {
    ScratchRoot scratch("mixed-rate-loop-punch");
    auto session = createSession(scratch.path / "project.divisi", audioProject());
    const auto user = ClientContext::trustedStudio();

    const auto original = rangeValues(92, 0.03F, 0.001F);
    const auto sourcePath = scratch.path / "mixed-rate-loop.wav";
    REQUIRE(write_wav(sourcePath, monoFrames(original), 44'100,
                      WavEncoding::float32).has_value());
    AudioClipImportRequest import;
    import.sourcePath = sourcePath;
    import.branch = "main";
    import.expectedHead = session->state(user).headRevision;
    import.trackId = "audio.main";
    import.sourceEndFrame = original.size();
    REQUIRE(session->importAudioClip(user, import).ok);

    const Project imported = session->snapshot(user);
    REQUIRE(imported.clips.size() == 1);
    const Clip importedClip = imported.clips.front();
    const auto sourceAsset = std::find_if(imported.assets.begin(), imported.assets.end(),
        [&](const Asset& asset) { return asset.id == importedClip.assetId; });
    REQUIRE(sourceAsset != imported.assets.end());
    CHECK(sourceAsset->sampleRate == 44'100);
    CHECK(sourceAsset->frames == original.size());

    constexpr std::uint64_t loopEndFrame = 401;
    REQUIRE(importedClip.absoluteDurationFrames < loopEndFrame);
    const TimelineClock clock(imported, imported.sampleRate);
    const auto loopEnd = clock.time_at_frame(loopEndFrame);
    REQUIRE(loopEnd.has_value());
    const auto loopRevision = commitOps(*session, user, imported.revisionId,
        Json::array({Json{{"op", "clip.update"}, {"clip_id", importedClip.id},
            {"fields", {{"loop", true}, {"absolute_duration_frames", loopEndFrame},
                {"length", {{"numerator", loopEnd->numerator},
                            {"denominator", loopEnd->denominator}}}}}}}),
        "mixed-rate-loop-setup");
    REQUIRE_FALSE(loopRevision.empty());

    const Project looped = session->snapshot(user);
    const auto loopedClip = std::find_if(looped.clips.begin(), looped.clips.end(),
        [&](const Clip& clip) { return clip.id == importedClip.id; });
    REQUIRE(loopedClip != looped.clips.end());
    CHECK(loopedClip->loop);
    CHECK(loopedClip->absoluteDurationFrames == loopEndFrame);
    const auto beforeAudio = renderProject(looped, session->projectRoot(),
                                           loopEndFrame, "audio.main");
    CHECK(std::abs(beforeAudio[150].l) > 0.001F);
    CHECK(std::abs(beforeAudio[250].l) > 0.001F);

    constexpr std::uint64_t punchStart = 137;
    constexpr std::uint64_t punchEnd = 233;
    auto request = takeRequest(looped, "00000000-0000-4000-8000-000000000062",
        punchStart, punchEnd, {{"audio.main", 0, std::nullopt}}, AudioTakeMode::punch);
    CHECK_FALSE(validate_audio_take_placement(looped, request).has_value());
    const auto punch = rangeValues(punchEnd - punchStart, 0.5F, 0.001F);
    const auto captured = captureTake(*session, user, request, punch, punch);
    CHECK(captured.state == AudioTakeState::finalized);
    const auto pending = session->listRecoverableAudioTakes(user, "main");
    REQUIRE(pending.ok);
    REQUIRE(pending.takes.size() == 1);
    REQUIRE(session->acceptAudioTake(user,
        acceptRequest(pending.takes.front(), false, false)).ok);

    const Project after = session->snapshot(user);
    const auto preserved = std::find_if(after.clips.begin(), after.clips.end(),
        [&](const Clip& clip) { return clip.id == importedClip.id; });
    REQUIRE(preserved != after.clips.end());
    CHECK(preserved->assetId == importedClip.assetId);
    CHECK(preserved->sourceStartFrame == importedClip.sourceStartFrame);
    CHECK(preserved->sourceEndFrame == importedClip.sourceEndFrame);
    CHECK(preserved->loop);
    REQUIRE(preserved->playbackMask.size() == 1);
    CHECK(preserved->playbackMask.front().sampleRate == after.sampleRate);
    CHECK(preserved->playbackMask.front().anchorFrame == 0);
    REQUIRE(preserved->playbackMask.front().windows.size() == 1);
    CHECK(preserved->playbackMask.front().windows.front() ==
          PlaybackWindow{punchStart, punchEnd});

    const auto afterAudio = renderProject(after, session->projectRoot(),
                                          loopEndFrame, "audio.main");
    for (std::size_t frame = 0; frame < loopEndFrame; ++frame) {
        const bool punched = frame >= punchStart && frame < punchEnd;
        const float expected = punched ? punch[frame - punchStart] : beforeAudio[frame].l;
        CHECK(afterAudio[frame].l == doctest::Approx(expected));
        CHECK(afterAudio[frame].r == doctest::Approx(
            punched ? punch[frame - punchStart] : beforeAudio[frame].r));
    }
}


TEST_CASE("p3-audio-recording: absolute punch masks use the original frame anchor after tempo edits") {
    ScratchRoot scratch("absolute-tempo-punch");
    auto session = createSession(scratch.path / "project.divisi", audioProject());
    const auto user = ClientContext::trustedStudio();
    const auto originalPcm = rangeValues(24'000, 0.1F, 0.000001F);
    const auto sourcePath = scratch.path / "old-absolute.wav";
    REQUIRE(write_wav(sourcePath, monoFrames(originalPcm), 48'000,
                      WavEncoding::float32).has_value());

    AudioClipImportRequest import;
    import.sourcePath = sourcePath;
    import.branch = "main";
    import.expectedHead = session->state(user).headRevision;
    import.trackId = "audio.main";
    import.start = MusicalTime{1};
    import.sourceEndFrame = originalPcm.size();
    const auto imported = session->importAudioClip(user, import);
    REQUIRE(imported.ok);
    const Project beforeTempoEdit = session->snapshot(user);
    REQUIRE(beforeTempoEdit.clips.size() == 1);
    const auto originalAssetId = beforeTempoEdit.clips.front().assetId;
    CHECK(beforeTempoEdit.clips.front().absoluteFrameAnchor == 24'000);
    CHECK(beforeTempoEdit.clips.front().absoluteDurationFrames == 24'000);

    const auto tempoRevision = commitOps(*session, user,
        session->state(user).headRevision,
        Json::array({Json{{"op", "tempo.point.update"},
                          {"at", {{"numerator", 0}, {"denominator", 1}}},
                          {"bpm", 240.0}}}),
        "absolute-punch-tempo-change");
    REQUIRE_FALSE(tempoRevision.empty());
    const Project afterTempoEdit = session->snapshot(user);
    REQUIRE(afterTempoEdit.tempoMap.size() == 1);
    CHECK(afterTempoEdit.tempoMap.front().bpm == doctest::Approx(240.0));
    const auto& absoluteClipAfterTempoEdit = afterTempoEdit.clips.front();
    CHECK(absoluteClipAfterTempoEdit.start == MusicalTime{2});
    CHECK(absoluteClipAfterTempoEdit.length == MusicalTime{2});
    CHECK(absoluteClipAfterTempoEdit.absoluteFrameAnchor == 24'000);
    CHECK(absoluteClipAfterTempoEdit.absoluteDurationFrames == 24'000);

    auto request = takeRequest(afterTempoEdit, "00000000-0000-4000-8000-000000000061",
        24'000, 60'000, {{"audio.main", 1, std::nullopt}}, AudioTakeMode::punch);
    std::vector<float> input = rangeValues(36'000, 0.4F, 0.000001F);
    const auto captured = captureTake(*session, user, request, input, input, 3, false, 4'096);
    CHECK(captured.state == AudioTakeState::finalized);
    const auto pending = session->listRecoverableAudioTakes(user, "main");
    REQUIRE(pending.ok);
    REQUIRE(pending.takes.size() == 1);
    const auto accepted = session->acceptAudioTake(user,
        acceptRequest(pending.takes.front(), true, false));
    REQUIRE(accepted.ok);

    const Project after = session->snapshot(user);
    const auto preserved = std::find_if(after.clips.begin(), after.clips.end(),
        [&](const Clip& clip) { return clip.id == beforeTempoEdit.clips.front().id; });
    REQUIRE(preserved != after.clips.end());
    CHECK(preserved->assetId == originalAssetId);
    CHECK(preserved->absoluteFrameAnchor == 24'000);
    CHECK(preserved->absoluteDurationFrames == 24'000);
    CHECK(preserved->sourceStartFrame == 0);
    CHECK(preserved->sourceEndFrame == 24'000);
    REQUIRE(preserved->playbackMask.size() == 1);
    CHECK(preserved->playbackMask.front().anchorFrame == 24'000);
    REQUIRE(preserved->playbackMask.front().windows.size() == 1);
    CHECK(preserved->playbackMask.front().windows.front() == PlaybackWindow{24'000, 36'288});
    const auto recorded = std::find_if(after.clips.begin(), after.clips.end(),
        [&](const Clip& clip) { return clip.extensions.rawValues.contains("audio_take_provenance"); });
    REQUIRE(recorded != after.clips.end());
    CHECK(recorded->absoluteFrameAnchor == 24'000);
    CHECK(recorded->absoluteDurationFrames == 12'288);

    const auto beforeAudio = renderProject(afterTempoEdit, session->projectRoot(), 60'000, "audio.main");
    const auto afterAudio = renderProject(after, session->projectRoot(), 60'000, "audio.main");
    for (std::size_t frame = 0; frame < 60'000; ++frame) {
        float expected = beforeAudio[frame].l;
        if (frame >= 24'000 && frame < 36'288)
            expected = input[frame - 24'000];
        CHECK(afterAudio[frame].l == doctest::Approx(expected));
        CHECK(afterAudio[frame].r == doctest::Approx(
            frame >= 24'000 && frame < 36'288 ? input[frame - 24'000] : beforeAudio[frame].r));
    }
}

TEST_CASE("p3-audio-recording: contiguous storage segments become one editable clip without losing PCM") {
    ScratchRoot scratch("segments");
    auto session = createSession(scratch.path / "project.divisi", audioProject());
    const auto user = ClientContext::trustedStudio();
    const Project before = session->snapshot(user);
    constexpr std::uint64_t boundary = 3'840'000;
    constexpr std::uint64_t totalFrames = boundary + 16;
    auto request = takeRequest(before, "00000000-0000-4000-8000-000000000051",
        0, totalFrames, {{"audio.main", 0, std::nullopt}});
    request.ringSlots = 1'024;
    std::vector<float> pcm(static_cast<std::size_t>(totalFrames), 0.25F);
    pcm[boundary - 1] = 0.375F;
    pcm[boundary] = 0.625F;
    pcm.back() = 0.875F;
    const auto captured = captureTake(*session, user, request, pcm, pcm,
                                      std::nullopt, false, 4'096);
    REQUIRE(captured.files.size() >= 2);
    std::set<std::string, std::less<>> segmentDirectories;
    for (const auto& file : captured.files)
        segmentDirectories.insert(std::filesystem::path(file.relativePath).parent_path().filename().string());
    CHECK(segmentDirectories.size() >= 2);

    const auto listed = session->listRecoverableAudioTakes(user, "main");
    REQUIRE(listed.ok);
    REQUIRE(listed.takes.size() == 1);
    const auto accepted = session->acceptAudioTake(user,
        acceptRequest(listed.takes.front(), false, false));
    REQUIRE(accepted.ok);
    const auto after = session->snapshot(user);
    std::vector<const Clip*> takeClips;
    for (const auto& clip : after.clips) {
        if (clip.extensions.rawValues.contains("audio_take_provenance")) takeClips.push_back(&clip);
    }
    REQUIRE(takeClips.size() == 1);
    CHECK(takeClips.front()->absoluteFrameAnchor == 0);
    CHECK(takeClips.front()->absoluteDurationFrames == totalFrames);
    const auto decoded = load_project_assets(after, session->projectRoot());
    REQUIRE(decoded.has_value());
    const auto& combined = decoded->at(takeClips.front()->assetId);
    REQUIRE(combined.samples.size() == totalFrames);
    CHECK(combined.samples[boundary - 1].l == doctest::Approx(0.375F));
    CHECK(combined.samples[boundary].l == doctest::Approx(0.625F));
    CHECK(combined.samples.back().l == doctest::Approx(0.875F));
}
