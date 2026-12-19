#include <divisi/demo.hpp>
#include <divisi/engine.hpp>
#include <divisi/effects.hpp>
#include <divisi/freeze.hpp>
#include <divisi/freeze_edit.hpp>
#include <divisi/journal.hpp>
#include <divisi/media.hpp>
#include <divisi/pack.hpp>
#include <divisi/session.hpp>

#include <doctest/doctest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <filesystem>
#include <limits>
#include <numbers>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <unistd.h>

namespace {

using namespace divisi;
using Json = nlohmann::json;

constexpr std::string_view kTarget = kDemoMidSawTrackId;
constexpr std::string_view kKick = kDemoKickTrackId;
constexpr std::string_view kReference = kDemoReferenceTrackId;
constexpr std::string_view kEnvelope = "p3.freeze.sidechain.envelope";
constexpr std::string_view kFilter = "p3.freeze.sidechain.filter";
constexpr std::string_view kShortFreezeTrack = "p3.freeze.shorter.independent";


struct ScratchRepository {
    std::filesystem::path base;
    std::filesystem::path root;

    ScratchRepository() {
        static std::atomic_uint64_t sequence{0};
        base = std::filesystem::temp_directory_path() /
            ("divisi-p3-freeze-" + std::to_string(::getpid()) + "-" +
             std::to_string(sequence.fetch_add(1)));
        root = base / "project.divisi";
        std::filesystem::remove_all(base);
        std::filesystem::create_directories(base);
    }
    ~ScratchRepository() {
        std::error_code ignored;
        std::filesystem::remove_all(base, ignored);
    }
};

struct Fixture {
    std::unique_ptr<Session> session;
    std::string initialRevision;
    std::string referenceAssetId;
    std::string referenceHash;
    std::filesystem::path referenceSource;
};

[[nodiscard]] SessionOptions testOptions() {
    SessionOptions options;
    options.compileCandidate = [](const Project&) -> std::optional<std::string> {
        return std::nullopt;
    };
    return options;
}

[[nodiscard]] Track* findTrackMutable(Project& project, std::string_view id) {
    const auto found = std::find_if(project.tracks.begin(), project.tracks.end(),
        [id](const Track& track) { return track.id == id; });
    return found == project.tracks.end() ? nullptr : &*found;
}

[[nodiscard]] const Track* findTrackValue(const Project& project, std::string_view id) {
    const auto found = std::find_if(project.tracks.begin(), project.tracks.end(),
        [id](const Track& track) { return track.id == id; });
    return found == project.tracks.end() ? nullptr : &*found;
}

[[nodiscard]] Clip* findClipMutable(Project& project, std::string_view trackId) {
    const auto found = std::find_if(project.clips.begin(), project.clips.end(),
        [trackId](const Clip& clip) { return clip.trackId == trackId; });
    return found == project.clips.end() ? nullptr : &*found;
}

[[nodiscard]] Project makeFreezeProject() {
    Project project = make_demo_project(DemoVariant::filter, false);
    project.name = "P3 pre-fader freeze fixture";

    auto* target = findTrackMutable(project, kTarget);
    auto* kick = findTrackMutable(project, kKick);
    auto* reference = findTrackMutable(project, kReference);
    if (!target || !kick || !reference) throw std::runtime_error("demo freeze tracks are missing");

    target->faderDb = -18.0;
    target->pan = 0.65;
    target->muted = true;
    kick->muted = false;
    // A solo on an unrelated track must not change the render context.
    if (auto* pluck = findTrackMutable(project, kDemoPluckTrackId)) pluck->solo = true;
    reference->solo = true;

    Clip* targetClip = findClipMutable(project, kTarget);
    Clip* kickClip = findClipMutable(project, kKick);
    if (!targetClip || !kickClip) throw std::runtime_error("demo freeze clips are missing");
    const std::string patternId = targetClip->patternId;
    const std::string kickPatternId = kickClip->patternId;

    std::vector<Clip> kept;
    bool keptTarget = false;
    bool keptKick = false;
    bool keptReference = false;
    for (Clip clip : project.clips) {
        if (clip.trackId == kTarget) {
            if (keptTarget) continue;
            keptTarget = true;
            clip.start = MusicalTime{0, 1};
            clip.length = MusicalTime{4, 1};
            clip.timebase = ClipTimebase::musical;
            clip.absoluteFrameAnchor = 0;
            clip.absoluteDurationFrames = 0;
            kept.push_back(std::move(clip));
        } else if (clip.trackId == kKick) {
            if (keptKick) continue;
            keptKick = true;
            clip.start = MusicalTime{0, 1};
            clip.length = MusicalTime{4, 1};
            clip.timebase = ClipTimebase::musical;
            clip.absoluteFrameAnchor = 0;
            clip.absoluteDurationFrames = 0;
            kept.push_back(std::move(clip));
        } else if (clip.trackId == kReference) {
            if (keptReference) continue;
            keptReference = true;
            clip.start = MusicalTime{0, 1};
            clip.length = MusicalTime{4, 1};
            clip.timebase = ClipTimebase::musical;
            clip.absoluteFrameAnchor = 0;
            clip.absoluteDurationFrames = 0;
            kept.push_back(std::move(clip));
        }
    }
    project.clips = std::move(kept);
    if (!keptTarget || !keptKick || !keptReference) {
        throw std::runtime_error("demo freeze fixture did not retain target, kick, and reference clips");
    }

    auto targetPattern = std::find_if(project.patterns.begin(), project.patterns.end(),
        [&](const Pattern& pattern) { return pattern.id == patternId; });
    auto kickPattern = std::find_if(project.patterns.begin(), project.patterns.end(),
        [&](const Pattern& pattern) { return pattern.id == kickPatternId; });
    if (targetPattern == project.patterns.end() || kickPattern == project.patterns.end()) {
        throw std::runtime_error("demo freeze fixture patterns are missing");
    }
    targetPattern->loopDuration = MusicalTime{4, 1};
    targetPattern->notes.clear();
    targetPattern->midiControls.clear();
    Note longNote;
    longNote.id = "p3.freeze.sustained.note";
    longNote.start = MusicalTime{0, 1};
    longNote.length = MusicalTime{4, 1};
    longNote.pitch = 52;
    longNote.velocity = 0.9;
    targetPattern->notes.push_back(longNote);

    kickPattern->loopDuration = MusicalTime{4, 1};
    kickPattern->notes.clear();
    kickPattern->midiControls.clear();
    Note kickNote;
    kickNote.id = "p3.freeze.sidechain.kick";
    kickNote.start = MusicalTime{0, 1};
    kickNote.length = MusicalTime{1, 8};
    kickNote.pitch = 36;
    kickNote.velocity = 1.0;
    kickPattern->notes.push_back(kickNote);

    // Put a real sidechain detector and its modulation on the frozen track so
    // that the retained long note is processed in the complete kick context.
    Device upstreamGain;
    upstreamGain.id = "p3.freeze.upstream.default.gain";
    upstreamGain.kind = "gain";
    kick->deviceIds.push_back(upstreamGain.id);
    Device limiter;
    limiter.id = "p3.freeze.lookahead.limiter";
    limiter.kind = "limiter";
    limiter.parameters = {{"lookahead_frames", 37.0}, {"ceiling_db", 0.0}};
    Device envelope;
    envelope.id = std::string(kEnvelope);
    envelope.kind = "envelope";
    envelope.seed = 0xACED;
    envelope.parameters = {{"attack_ms", 2.0}, {"release_ms", 450.0}};
    envelope.sidechainTrackId = std::string(kKick);
    envelope.sidechainPreFader = true;
    Device filter;
    filter.id = std::string(kFilter);
    filter.kind = "filter";
    filter.seed = 0xBEEF;
    filter.parameters = {
        {"cutoff", 4'800.0}, {"resonance", 0.70710678},
        {"mode", static_cast<double>(static_cast<std::uint8_t>(FilterMode::low_pass_24))},
        {"depth_octaves", 0.0}, {"attack_ms", 2.0}, {"release_ms", 150.0},
    };
    target->deviceIds.push_back(limiter.id);
    target->deviceIds.push_back(envelope.id);
    target->deviceIds.push_back(filter.id);
    project.devices.push_back(upstreamGain);
    project.devices.push_back(limiter);
    project.devices.push_back(envelope);
    project.devices.push_back(filter);
    project.modulations.push_back(Modulation{
        "p3.freeze.kick-to-target-cutoff", envelope.id,
        ParameterAddress{filter.id, "cutoff"}, -3.0, false, "octaves", {}});

    // The reference track now also has a recognizable A440 at frame zero; it is
    // deliberately outside the non-reference render projection.
    const auto referenceClip = findClipMutable(project, kReference);
    if (!referenceClip) throw std::runtime_error("reference clip is missing");
    auto referencePattern = std::find_if(project.patterns.begin(), project.patterns.end(),
        [&](const Pattern& pattern) { return pattern.id == referenceClip->patternId; });
    if (referencePattern == project.patterns.end() || referencePattern->notes.empty()) {
        throw std::runtime_error("reference marker note is missing");
    }
    referencePattern->notes.front().start = MusicalTime{0, 1};
    referencePattern->notes.front().length = MusicalTime{4, 1};
    return project;
}

void appendShortFreezeTrack(Project& project) {
    Track shortTrack;
    shortTrack.id = std::string(kShortFreezeTrack);
    shortTrack.name = "Short independent freeze target";
    shortTrack.kind = TrackKind::instrument;
    shortTrack.outputId = std::string(kDemoMasterTrackId);
    shortTrack.deviceIds = {"p3.freeze.shorter.synth"};
    Device synth;
    synth.id = "p3.freeze.shorter.synth";
    synth.kind = "synth";

    Pattern pattern;
    pattern.id = "p3.freeze.shorter.pattern";
    pattern.loopDuration = MusicalTime{1, 1};
    Note note;
    note.id = "p3.freeze.shorter.note";
    note.start = MusicalTime{0, 1};
    note.length = MusicalTime{1, 2};
    note.pitch = 60;
    note.velocity = 0.8;
    pattern.notes.push_back(note);

    Clip clip;
    clip.id = "p3.freeze.shorter.clip";
    clip.trackId = shortTrack.id;
    clip.start = MusicalTime{0, 1};
    clip.length = MusicalTime{1, 1};
    clip.patternId = pattern.id;
    project.tracks.push_back(std::move(shortTrack));
    project.devices.push_back(std::move(synth));
    project.patterns.push_back(std::move(pattern));
    project.clips.push_back(std::move(clip));
}

void writeReferenceTone(const std::filesystem::path& path,
                        std::uint32_t sampleRate = 48'000) {
    std::vector<Stereo> samples(sampleRate);
    for (std::size_t frame = 0; frame < samples.size(); ++frame) {
        const float value = static_cast<float>(0.35 * std::sin(
            2.0 * std::numbers::pi * 440.0 * static_cast<double>(frame) / sampleRate));
        samples[frame] = {value, value};
    }
    const auto written = write_wav(path, samples, sampleRate, WavEncoding::float32);
    if (!written) throw std::runtime_error(written.error().message);
}

[[nodiscard]] Fixture openFixture(ScratchRepository& scratch,
                                  bool maskedAbsoluteReferenceClip = false,
                                  bool withShortFreezeTrack = false,
                                  bool withLegacyDrumBinding = false) {
    const auto tonePath = scratch.base / "reference-tone.wav";
    writeReferenceTone(tonePath);
    Project project = makeFreezeProject();
    if (withShortFreezeTrack) appendShortFreezeTrack(project);
    Repository repository = Repository::create(scratch.root, project, "test", "Freeze fixture");
    const std::string initialRevision = repository.head("main").headRevision;
    const auto imported = repository.importAsset(tonePath);
    Project withReference = repository.loadRevision(initialRevision);
    Asset referenceAsset;
    referenceAsset.id = "p3.freeze.reference-tone";
    referenceAsset.contentHash = imported.sha256;
    referenceAsset.mediaType = "audio/wav";
    referenceAsset.uri = "assets/" + imported.sha256;
    referenceAsset.sampleRate = 48'000;
    referenceAsset.channels = 2;
    referenceAsset.frames = 48'000;
    withReference.assets.push_back(referenceAsset);
    Clip referenceAudio;
    referenceAudio.id = "p3.freeze.reference-audio";
    referenceAudio.trackId = std::string(kReference);
    referenceAudio.start = MusicalTime{0, 1};
    referenceAudio.length = MusicalTime{4, 1};
    referenceAudio.assetId = referenceAsset.id;
    referenceAudio.sourceEndFrame = 48'000;
    if (maskedAbsoluteReferenceClip) {
        referenceAudio.timebase = ClipTimebase::absolute;
        referenceAudio.absoluteFrameAnchor = 0;
        referenceAudio.absoluteDurationFrames = 48'000;
        referenceAudio.length = MusicalTime{2, 1};
        referenceAudio.playbackMask.push_back(makeClipPlaybackMask(
            withReference, referenceAudio, "take.p3.freeze.reference-mask", {{100, 200}}));
    }
    withReference.clips.push_back(referenceAudio);
    if (withLegacyDrumBinding) {
        for (Track& track : withReference.tracks) track.solo = false;
        Track* kickTrack = findTrackMutable(withReference, kKick);
        Clip* kickClip = findClipMutable(withReference, kKick);
        if (kickTrack == nullptr || kickClip == nullptr)
            throw std::runtime_error("legacy freeze fixture lost the kick source");
        auto kickPattern = std::find_if(withReference.patterns.begin(), withReference.patterns.end(),
            [&](const Pattern& pattern) { return pattern.id == kickClip->patternId; });
        if (kickPattern == withReference.patterns.end())
            throw std::runtime_error("legacy freeze fixture lost the kick pattern");

        Device drums;
        drums.id = "p3.freeze.legacy.drums";
        drums.kind = "drums";
        SamplePad chainPad;
        chainPad.id = "p3.freeze.legacy.chain-pad";
        chainPad.key = 36;
        chainPad.assetId = referenceAsset.id;
        chainPad.endFrame = referenceAsset.frames;
        chainPad.chokeGroup = "shared";
        SamplePad companionPad = chainPad;
        companionPad.id = "p3.freeze.legacy.companion-pad";
        companionPad.key = 38;
        companionPad.outputTrackId = std::string(kDemoChordBusTrackId);
        drums.pads = {chainPad, companionPad};
        drums.assetIds = {referenceAsset.id};
        kickTrack->deviceIds.push_back(drums.id);
        withReference.devices.push_back(drums);

        Note companionNote;
        companionNote.id = "p3.freeze.legacy.companion-note";
        companionNote.start = MusicalTime{1, 2};
        companionNote.length = MusicalTime{1, 8};
        companionNote.pitch = companionPad.key;
        companionNote.velocity = 0.8;
        kickPattern->notes.push_back(companionNote);

        const auto legacyInputs = computeFreezeCandidateInputs(
            withReference, kTarget, 1, 1234, legacyTrackFreezeSchemaVersion);
        if (!legacyInputs.closure.supported || legacyInputs.dependencyHash.empty())
            throw std::runtime_error("legacy drum freeze dependency fixture is unsupported");
        Asset freezeAsset;
        freezeAsset.id = "p3.freeze.legacy.stem";
        freezeAsset.contentHash = std::string(64, 'f');
        freezeAsset.mediaType = "audio/wav";
        freezeAsset.uri = "assets/" + freezeAsset.contentHash;
        freezeAsset.sampleRate = 48'000;
        freezeAsset.channels = 2;
        freezeAsset.frames = 96'000;
        withReference.assets.push_back(freezeAsset);
        TrackFreeze freeze;
        freeze.schemaVersion = legacyTrackFreezeSchemaVersion;
        freeze.algorithmVersion = 1;
        freeze.assetId = freezeAsset.id;
        freeze.contentHash = freezeAsset.contentHash;
        freeze.sourceRevision = "revision.p3.freeze.legacy";
        freeze.dependencyHash = legacyInputs.dependencyHash;
        freeze.sampleRate = freezeAsset.sampleRate;
        freeze.seed = 1234;
        freeze.programEndFrame = freezeAsset.frames;
        Track* target = findTrackMutable(withReference, kTarget);
        if (target == nullptr) throw std::runtime_error("legacy freeze fixture lost its target");
        target->preFaderFreeze = freeze;
    }
    const auto referenceRevision = repository.commit("main", initialRevision,
        std::move(withReference), CommitInfo{"test", "Add reference tone", {}});
    (void)referenceRevision;
    repository.close();
    auto session = Session::open(scratch.root, testOptions());
    return Fixture{std::move(session), initialRevision, referenceAsset.id,
                   imported.sha256, tonePath};
}

[[nodiscard]] Json rpc(Session& session, std::string_view method, Json params,
                       const ClientContext& client, std::string id) {
    return session.dispatch({{"jsonrpc", "2.0"}, {"id", std::move(id)},
                             {"method", std::string(method)}, {"params", std::move(params)}}, client);
}

[[nodiscard]] std::string errorCode(const Json& response) {
    if (!response.contains("error")) return {};
    return response.at("error").value("data", Json::object()).value("code", std::string{});
}

[[nodiscard]] Json commitOperations(Session& session, const ClientContext& client,
                                    Json operations, std::string label) {
    const auto before = session.state(client);
    static std::atomic_uint64_t operationSequence{0};
    const std::string key = "p3-freeze-" +
        std::to_string(operationSequence.fetch_add(1));
    const Json staged = rpc(session, "edit",
        {{"branch", before.activeBranch}, {"base_revision", before.headRevision},
         {"label", label}, {"idempotency_key", key + "-edit"}, {"ops", std::move(operations)}},
        client, key + "-stage");
    if (staged.contains("error")) return staged;
    const std::string transaction = staged.at("result").at("transaction_id").get<std::string>();
    return rpc(session, "commit",
        {{"branch", before.activeBranch}, {"transaction_id", transaction},
         {"expected_head", before.headRevision}, {"idempotency_key", key + "-commit"}},
        client, key + "-commit-call");
}

struct RenderedTap {
    std::vector<Stereo> pre;
    std::vector<Stereo> master;
};

[[nodiscard]] RenderedTap renderReferenceExcludedPre(const Project& source,
                                                      const std::filesystem::path& root,
                                                      std::string_view trackId,
                                                      std::uint64_t seed,
                                                      std::uint64_t programEndFrame,
                                                      std::uint64_t tailFrames) {
    const auto projection = make_non_reference_audio_projection(source);
    Project renderProject = projection.project ? *projection.project : source;
    for (auto& track : renderProject.tracks) track.solo = false;
    const auto decoded = load_project_assets(std::span<const Asset>(projection.assets), root);
    if (!decoded) throw std::runtime_error(decoded.error().message);
    const auto assetViews = make_audio_asset_views(*decoded);
    const std::string tapId = std::string(trackId) + "/pre";
    const std::array<std::string_view, 1> requestedTapIds{tapId};
    EngineCompileOptions options;
    options.assets = assetViews;
    options.includeReferenceTracks = false;
    options.requestedTapIds = requestedTapIds;
    EngineConfig config;
    config.sampleRate = static_cast<double>(source.sampleRate);
    config.seed = seed;
    config.maxFrames = 1024;
    std::string compileError;
    auto engine = Engine::compile(renderProject, config, options, &compileError);
    if (!engine) throw std::runtime_error(compileError);
    if (engine->latency_frames() == 0U)
        throw std::runtime_error("latency fixture did not compile a nonzero-latency graph");
    if (!engine->prepare_playback(0, programEndFrame))
        throw std::runtime_error("could not prepare the exact fenced freeze interval");
    const TapHandle tap = engine->find_tap(tapId);
    if (!tap) throw std::runtime_error("pre-fader tap unavailable in direct fixture render");

    RenderedTap result;
    result.pre.reserve(static_cast<std::size_t>(programEndFrame + tailFrames));
    result.master.reserve(static_cast<std::size_t>(programEndFrame + tailFrames));
    std::array<float, 1024> left{};
    std::array<float, 1024> right{};
    const auto capture = [&](std::uint32_t frames) {
        const auto block = engine->tap_buffer(tap);
        if (block.size() != frames) throw std::runtime_error("tap block size mismatch");
        result.pre.insert(result.pre.end(), block.begin(), block.end());
        for (std::uint32_t index = 0; index < frames; ++index)
            result.master.push_back({left[index], right[index]});
    };
    std::uint64_t cursor = 0;
    while (cursor < programEndFrame) {
        const auto frames = static_cast<std::uint32_t>(std::min<std::uint64_t>(
            1024, programEndFrame - cursor));
        if (!engine->render(left.data(), right.data(), frames))
            throw std::runtime_error("direct engine render failed");
        capture(frames);
        cursor += frames;
    }
    engine->stop(true);
    std::uint64_t tail = 0;
    while (tail < tailFrames) {
        const auto frames = static_cast<std::uint32_t>(std::min<std::uint64_t>(
            1024, tailFrames - tail));
        if (!engine->render_monitor(left.data(), right.data(), frames))
            throw std::runtime_error("direct tail render failed");
        capture(frames);
        tail += frames;
    }
    return result;
}

[[nodiscard]] double rms(std::span<const Stereo> samples) {
    long double energy = 0.0L;
    for (const Stereo sample : samples) {
        energy += static_cast<long double>(sample.l) * sample.l;
        energy += static_cast<long double>(sample.r) * sample.r;
    }
    if (samples.empty()) return 0.0;
    return std::sqrt(static_cast<double>(energy / (2.0L * samples.size())));
}

[[nodiscard]] double maxDifference(std::span<const Stereo> left,
                                   std::span<const Stereo> right) {
    if (left.size() != right.size()) return std::numeric_limits<double>::infinity();
    double maximum = 0.0;
    for (std::size_t index = 0; index < left.size(); ++index) {
        maximum = std::max(maximum, std::abs(static_cast<double>(left[index].l) - right[index].l));
        maximum = std::max(maximum, std::abs(static_cast<double>(left[index].r) - right[index].r));
    }
    return maximum;
}

[[nodiscard]] TrackFreezeRequest freezeRequest(const Session& session,
                                               const ClientContext& client) {
    const auto state = session.state(client);
    TrackFreezeRequest request;
    request.branch = state.activeBranch;
    request.expectedHead = state.headRevision;
    request.trackId = std::string(kTarget);
    request.algorithmVersion = 1;
    request.seed = 0x1234'5678ULL;
    request.tailFrames = 73;
    request.tailTruncated = true;
    return request;
}

void updateFreezeMixer(Session& session, const ClientContext& client,
                       double fader, double pan, bool muted) {
    const auto result = commitOperations(session, client, Json::array({
        {{"op", "track.update"}, {"track_id", std::string(kTarget)},
         {"fields", {{"fader_db", fader}, {"pan", pan}, {"muted", muted}}}},
    }), "Freeze post-boundary mixer edit");
    REQUIRE_FALSE(result.contains("error"));
}

} // namespace

TEST_CASE("P3 freeze edit: real pre-fader stream retains sidechain long-note material") {
    ScratchRepository scratch;
    auto fixture = openFixture(scratch);
    REQUIRE(fixture.session != nullptr);
    auto& session = *fixture.session;
    const auto user = ClientContext::trustedStudio();
    const auto snapshot = session.snapshot(user);
    const auto request = freezeRequest(session, user);

    Project dependencySnapshot = snapshot;
    for (auto& track : dependencySnapshot.tracks) track.solo = false;
    const auto sourceInputs = computeFreezeCandidateInputs(
        dependencySnapshot, request.trackId, request.algorithmVersion, request.seed);
    REQUIRE(sourceInputs.closure.supported);
    CHECK(std::find(sourceInputs.closure.sourceTrackIds.begin(),
                    sourceInputs.closure.sourceTrackIds.end(), std::string(kKick)) !=
          sourceInputs.closure.sourceTrackIds.end());
    Project unsupportedReferenceInput = snapshot;
    if (auto* reference = findTrackMutable(unsupportedReferenceInput, kReference)) {
        reference->outputId = std::string(kTarget);
    }
    const auto rejectedReferenceInput = prepare_track_freeze(
        unsupportedReferenceInput, session.projectRoot(), request);
    CHECK_FALSE(rejectedReferenceInput);
    CHECK(std::find(sourceInputs.closure.sourceTrackIds.begin(),
                    sourceInputs.closure.sourceTrackIds.end(), std::string(kReference)) ==
          sourceInputs.closure.sourceTrackIds.end());

    // A reference-only managed file is missing during prepare. It is not an
    // eligible render input and must not block the non-reference projection.
    const auto referencePath = session.assetRoot() / fixture.referenceHash;
    std::filesystem::remove(referencePath);
    auto prepared = prepare_track_freeze(snapshot, session.projectRoot(), request);
    REQUIRE(prepared);
    CHECK(prepared->trackId() == kTarget);
    CHECK(prepared->sampleRate() == snapshot.sampleRate);
    CHECK(prepared->programEndFrame() == 96'000);
    CHECK(prepared->audibleTailFrames() == request.tailFrames);
    CHECK(prepared->tailTruncated());

    const auto targetTrack = findTrackValue(snapshot, kTarget);
    REQUIRE(targetTrack != nullptr);
    CHECK(targetTrack->muted);
    CHECK(targetTrack->faderDb == doctest::Approx(-18.0));
    CHECK(targetTrack->pan == doctest::Approx(0.65));
    const auto rendered = renderReferenceExcludedPre(snapshot, session.projectRoot(),
        request.trackId, request.seed, prepared->programEndFrame(), prepared->audibleTailFrames());
    CHECK(rms(rendered.pre) > 0.001); // muted, panned, post-fader controls do not mute /pre
    CHECK(rms(std::span<const Stereo>(rendered.pre).subspan(
          static_cast<std::size_t>(prepared->programEndFrame()),
          static_cast<std::size_t>(prepared->audibleTailFrames()))) > 1.0e-10);

    Project withoutDetector = snapshot;
    std::erase_if(withoutDetector.modulations, [](const Modulation& modulation) {
        return modulation.id == "p3.freeze.kick-to-target-cutoff";
    });
    const auto noSidechain = renderReferenceExcludedPre(withoutDetector, session.projectRoot(),
        request.trackId, request.seed, prepared->programEndFrame(), prepared->audibleTailFrames());
    CHECK(maxDifference(rendered.pre, noSidechain.pre) > 1.0e-7);

    const auto committed = session.commitTrackFreeze(user, std::move(*prepared));
    CAPTURE(committed.code);
    CAPTURE(committed.message);
    REQUIRE(committed.ok);
    const auto frozen = session.snapshot(user);
    const auto frozenTrack = findTrackValue(frozen, kTarget);
    REQUIRE(frozenTrack != nullptr);
    REQUIRE(frozenTrack->preFaderFreeze.has_value());
    CHECK(frozenTrack->preFaderFreeze->sourceRevision == snapshot.revisionId);
    CHECK(frozenTrack->preFaderFreeze->programEndFrame == 96'000);
    CHECK(frozenTrack->preFaderFreeze->tailFrames == request.tailFrames);
    CHECK(frozenTrack->preFaderFreeze->tailTruncated);
    CHECK(frozenTrack->deviceIds == targetTrack->deviceIds);
    CHECK(frozen.clips.size() == snapshot.clips.size());
    CHECK(frozen.patterns.size() == snapshot.patterns.size());
    CHECK(frozenTrack->id == targetTrack->id);
    for (std::size_t index = 0; index < snapshot.clips.size(); ++index) {
        CHECK(frozen.clips[index].id == snapshot.clips[index].id);
        CHECK(frozen.clips[index].trackId == snapshot.clips[index].trackId);
        CHECK(frozen.clips[index].patternId == snapshot.clips[index].patternId);
        CHECK(frozen.clips[index].assetId == snapshot.clips[index].assetId);
    }
    for (std::size_t index = 0; index < snapshot.patterns.size(); ++index)
        CHECK(frozen.patterns[index].id == snapshot.patterns[index].id);
    for (std::size_t index = 0; index < snapshot.devices.size(); ++index)
        CHECK(frozen.devices[index].id == snapshot.devices[index].id);
    for (const Asset& asset : snapshot.assets) {
        const auto retained = std::find_if(frozen.assets.begin(), frozen.assets.end(),
            [&](const Asset& candidateAsset) {
                return candidateAsset.id == asset.id &&
                    candidateAsset.contentHash == asset.contentHash;
            });
        CHECK(retained != frozen.assets.end());
    }

    // Restore the reference bytes for pack portability; the freeze did not need
    // them to render or commit.
    std::filesystem::copy_file(fixture.referenceSource, referencePath,
        std::filesystem::copy_options::overwrite_existing);
    const auto frozenAsset = std::find_if(frozen.assets.begin(), frozen.assets.end(),
        [&](const Asset& asset) { return asset.id == frozenTrack->preFaderFreeze->assetId; });
    REQUIRE(frozenAsset != frozen.assets.end());
    CHECK(frozenAsset->contentHash == frozenTrack->preFaderFreeze->contentHash);
    DecodeOptions decodeOptions;
    decodeOptions.maxFrames = 50'000'000;
    const auto frozenPcm = decode_audio_file(session.assetRoot() / frozenAsset->contentHash, decodeOptions);
    REQUIRE(frozenPcm);
    REQUIRE(frozenPcm->samples.size() == rendered.pre.size());
    CHECK(maxDifference(frozenPcm->samples, rendered.pre) == doctest::Approx(0.0));
    CHECK(rms(std::span<const Stereo>(frozenPcm->samples.data(),
          static_cast<std::size_t>(frozenTrack->preFaderFreeze->programEndFrame))) > 0.001);

    CHECK(session.canUndo(user, "main"));
    const auto undone = session.undo(user, "main");
    REQUIRE(undone.ok);
    CHECK_FALSE(findTrackValue(session.snapshot(user), kTarget)->preFaderFreeze.has_value());
    CHECK(session.snapshot(user).patterns.front().id == snapshot.patterns.front().id);
    const auto redone = session.redo(user, "main");
    REQUIRE(redone.ok);
    REQUIRE(findTrackValue(session.snapshot(user), kTarget)->preFaderFreeze.has_value());

    // A target post-boundary fader/pan/mute edit is not a source mutation.
    updateFreezeMixer(session, user, -6.0, -0.25, false);
    const auto afterMixer = session.snapshot(user);
    const auto stillFrozen = findTrackValue(afterMixer, kTarget);
    REQUIRE(stillFrozen != nullptr);
    REQUIRE(stillFrozen->preFaderFreeze.has_value());
    Project mixerCheck = afterMixer;
    for (auto& track : mixerCheck.tracks) track.solo = false;
    CHECK(checkFreezeBinding(mixerCheck, kTarget).current);
}

TEST_CASE("P3 freeze edit: stale, denied, cancelled, source-locked, and explicit unfreeze paths") {
    ScratchRepository scratch;
    auto fixture = openFixture(scratch);
    REQUIRE(fixture.session != nullptr);
    auto& session = *fixture.session;
    const auto user = ClientContext::trustedStudio();
    auto request = freezeRequest(session, user);

    std::stop_source canceled;
    canceled.request_stop();
    const auto canceledResult = prepare_track_freeze(
        session.snapshot(user), session.projectRoot(), request, canceled.get_token());
    CHECK_FALSE(canceledResult);
    REQUIRE(canceledResult.error().code == FreezeEditError::Code::cancelled);

    auto deniedRecord = prepare_track_freeze(session.snapshot(user), session.projectRoot(), request);
    REQUIRE(deniedRecord);
    ClientContext untrusted;
    untrusted.clientId = "untrusted-freezer";
    const auto denied = session.commitTrackFreeze(untrusted, std::move(*deniedRecord));
    CHECK_FALSE(denied.ok);
    CHECK(denied.code == "PERMISSION_DENIED");
    CHECK(session.state(user).headRevision == request.expectedHead);

    auto staleRecord = prepare_track_freeze(session.snapshot(user), session.projectRoot(), request);
    REQUIRE(staleRecord);
    updateFreezeMixer(session, user, -4.0, 0.1, false);
    const auto stale = session.commitTrackFreeze(user, std::move(*staleRecord));
    CHECK_FALSE(stale.ok);
    CHECK(stale.code == "STALE_REVISION");
    CHECK_FALSE(findTrackValue(session.snapshot(user), kTarget)->preFaderFreeze.has_value());

    request = freezeRequest(session, user);
    auto record = prepare_track_freeze(session.snapshot(user), session.projectRoot(), request);
    REQUIRE(record);
    const auto committed = session.commitTrackFreeze(user, std::move(*record));
    CAPTURE(committed.code);
    CAPTURE(committed.message);
    REQUIRE(committed.ok);
    const auto freezeSnapshot = session.snapshot(user);
    const auto frozenTrack = findTrackValue(freezeSnapshot, kTarget);
    REQUIRE(frozenTrack != nullptr);
    REQUIRE(frozenTrack->preFaderFreeze.has_value());

    const ParameterAddress cutoff{std::string(kFilter), "cutoff"};
    const auto gesture = session.beginGesture(user, "main", cutoff, 4'800.0);
    CHECK_FALSE(static_cast<bool>(gesture.first));
    CHECK(gesture.second.code == "FROZEN_SOURCE_LOCKED");
    const ParameterAddress defaultUpstreamGain{"p3.freeze.upstream.default.gain", "gain_db"};
    const auto defaultGesture = session.beginGesture(user, "main", defaultUpstreamGain, 0.5);
    CHECK_FALSE(static_cast<bool>(defaultGesture.first));
    CHECK(defaultGesture.second.code == "FROZEN_SOURCE_LOCKED");

    const auto sourceEdit = commitOperations(session, user, Json::array({
        {{"op", "parameter.set"}, {"target", std::string(kFilter) + "/cutoff"},
         {"value", 6'000.0}, {"unit", "Hz"}},
    }), "Attempt frozen source edit");
    CHECK(errorCode(sourceEdit) == "FROZEN_SOURCE_LOCKED");
    CHECK(session.state(user).headRevision == committed.revisionId);

    // Unrelated metadata and mix changes remain available on a frozen project.
    updateFreezeMixer(session, user, -3.0, 0.3, true);
    const auto unrelated = commitOperations(session, user, Json::array({
        {{"op", "track.rename"}, {"track_id", std::string(kDemoPluckTrackId)},
         {"name", "Unrelated harmless rename"}},
    }), "Unrelated edit with frozen track");
    CHECK_FALSE(unrelated.contains("error"));
    const auto beforeUnfreeze = session.snapshot(user);
    const auto binding = findTrackValue(beforeUnfreeze, kTarget)->preFaderFreeze;
    REQUIRE(binding.has_value());
    const auto derivedPath = session.assetRoot() / binding->contentHash;
    REQUIRE(std::filesystem::exists(derivedPath));
    std::filesystem::remove(derivedPath); // missing derived media must not strand source

    const auto unfreeze = session.unfreezeTrack(user, "main",
        session.state(user).headRevision, kTarget);
    REQUIRE(unfreeze.ok);
    const auto restored = session.snapshot(user);
    const auto restoredTrack = findTrackValue(restored, kTarget);
    REQUIRE(restoredTrack != nullptr);
    CHECK_FALSE(restoredTrack->preFaderFreeze.has_value());
    CHECK(restoredTrack->deviceIds == findTrackValue(freezeSnapshot, kTarget)->deviceIds);
    CHECK(restored.clips.size() == freezeSnapshot.clips.size());
    CHECK(restored.patterns.size() == freezeSnapshot.patterns.size());
    CHECK(std::none_of(restored.assets.begin(), restored.assets.end(), [&](const Asset& asset) {
        return asset.id == binding->assetId;
    }));
    CHECK_FALSE(std::filesystem::exists(derivedPath));
}

TEST_CASE("P3 freeze edit: a shorter independent target ignores a longer frozen track horizon") {
    ScratchRepository scratch;
    auto fixture = openFixture(scratch, false, true);
    REQUIRE(fixture.session != nullptr);
    auto& session = *fixture.session;
    const auto user = ClientContext::trustedStudio();

    const auto longRequest = freezeRequest(session, user);
    auto longPrepared = prepare_track_freeze(session.snapshot(user),
        session.projectRoot(), longRequest);
    REQUIRE(longPrepared);
    const auto longFreeze = session.commitTrackFreeze(user, std::move(*longPrepared));
    REQUIRE_MESSAGE(longFreeze.ok, (longFreeze.code + ": " + longFreeze.message));
    const Project frozen = session.snapshot(user);
    const Track* longTrack = findTrackValue(frozen, kTarget);
    REQUIRE(longTrack != nullptr);
    REQUIRE(longTrack->preFaderFreeze.has_value());
    CHECK(longTrack->preFaderFreeze->schemaVersion == currentTrackFreezeSchemaVersion);
    CHECK(longTrack->preFaderFreeze->programEndFrame == 96'000);

    auto shortRequest = freezeRequest(session, user);
    shortRequest.expectedHead = session.state(user).headRevision;
    shortRequest.trackId = std::string(kShortFreezeTrack);
    shortRequest.tailFrames = 0;
    const auto shortPrepared = prepare_track_freeze(
        frozen, session.projectRoot(), shortRequest);
    REQUIRE_MESSAGE(shortPrepared.has_value(),
        (shortPrepared ? "" : shortPrepared.error().message));
    CHECK(shortPrepared->programEndFrame() == 24'000);
}

TEST_CASE("P3 freeze edit: legacy binding playback survives while complete pad edits stay locked") {
    ScratchRepository scratch;
    auto fixture = openFixture(scratch, false, false, true);
    REQUIRE(fixture.session != nullptr);
    auto& session = *fixture.session;
    const auto user = ClientContext::trustedStudio();
    const Project before = session.snapshot(user);
    const Track* target = findTrackValue(before, kTarget);
    REQUIRE(target != nullptr);
    REQUIRE(target->preFaderFreeze.has_value());
    CHECK(target->preFaderFreeze->schemaVersion == legacyTrackFreezeSchemaVersion);
    CHECK(checkFreezeBinding(before, kTarget).current);

    Project edited = before;
    Device* drums = findDevice(edited, "p3.freeze.legacy.drums");
    REQUIRE(drums != nullptr);
    drums->pads.back().gain = 0.25;
    const auto oldDigestAfterEdit = computeFreezeCandidateInputs(
        edited, kTarget, 1, target->preFaderFreeze->seed,
        legacyTrackFreezeSchemaVersion);
    const auto completeDigestBeforeEdit = computeFreezeCandidateInputs(
        before, kTarget, 1, target->preFaderFreeze->seed);
    const auto completeDigestAfterEdit = computeFreezeCandidateInputs(
        edited, kTarget, 1, target->preFaderFreeze->seed);
    CHECK(oldDigestAfterEdit.dependencyHash == target->preFaderFreeze->dependencyHash);
    CHECK(completeDigestAfterEdit.dependencyHash != completeDigestBeforeEdit.dependencyHash);

    const Json mutation = commitOperations(session, user, Json::array({
        {{"op", "pad.update"}, {"device_id", "p3.freeze.legacy.drums"},
         {"pad_id", "p3.freeze.legacy.companion-pad"}, {"fields", {{"gain", 0.25}}}},
    }), "Reject edits to newly bound shared drum pads");
    CHECK(errorCode(mutation) == "FROZEN_SOURCE_LOCKED");
    const Project after = session.snapshot(user);
    const Device* unchangedDrums = findDevice(after, "p3.freeze.legacy.drums");
    REQUIRE(unchangedDrums != nullptr);
    CHECK(unchangedDrums->pads.back().gain == doctest::Approx(1.0));
    CHECK(checkFreezeBinding(after, kTarget).current);
}

TEST_CASE("P3 freeze edit: tempo-derived display changes preserve absolute playback masks") {
    ScratchRepository scratch;
    auto fixture = openFixture(scratch, true);
    REQUIRE(fixture.session != nullptr);
    auto& session = *fixture.session;
    const auto user = ClientContext::trustedStudio();
    const auto before = session.snapshot(user);
    const auto findMaskedClip = [](const Project& project) -> const Clip* {
        const auto found = std::find_if(project.clips.begin(), project.clips.end(),
            [](const Clip& clip) { return clip.id == "p3.freeze.reference-audio"; });
        return found == project.clips.end() ? nullptr : &*found;
    };
    const Clip* beforeClip = findMaskedClip(before);
    REQUIRE(beforeClip != nullptr);
    REQUIRE(beforeClip->timebase == ClipTimebase::absolute);
    REQUIRE_FALSE(beforeClip->playbackMask.empty());
    const MusicalTime oldDisplayLength = beforeClip->length;
    const auto oldAnchor = beforeClip->absoluteFrameAnchor;
    const auto oldDuration = beforeClip->absoluteDurationFrames;
    const auto oldMask = beforeClip->playbackMask;

    const auto committed = commitOperations(session, user,
        Json::array({{{"op", "tempo.set"}, {"bpm", 60.0}}}),
        "Change tempo without changing absolute masked audio");
    CHECK_FALSE(committed.contains("error"));
    const Project after = session.snapshot(user);
    const Clip* afterClip = findMaskedClip(after);
    REQUIRE(afterClip != nullptr);
    CHECK(after.tempoMap.front().bpm == doctest::Approx(60.0));
    CHECK(afterClip->length != oldDisplayLength);
    CHECK(afterClip->absoluteFrameAnchor == oldAnchor);
    CHECK(afterClip->absoluteDurationFrames == oldDuration);
    CHECK(afterClip->playbackMask == oldMask);
}

TEST_CASE("P3 freeze edit: current-only and full-history packs unfreeze without the source repository") {
    ScratchRepository scratch;
    auto fixture = openFixture(scratch);
    REQUIRE(fixture.session != nullptr);
    auto& session = *fixture.session;
    const auto user = ClientContext::trustedStudio();
    const auto original = session.snapshot(user);
    const auto request = freezeRequest(session, user);
    auto prepared = prepare_track_freeze(original, session.projectRoot(), request);
    REQUIRE(prepared);
    const auto frozen = session.commitTrackFreeze(user, std::move(*prepared));
    CAPTURE(frozen.code);
    CAPTURE(frozen.message);
    REQUIRE(frozen.ok);
    const auto frozenProject = session.snapshot(user);
    const auto frozenTrack = findTrackValue(frozenProject, kTarget);
    REQUIRE(frozenTrack != nullptr);
    REQUIRE(frozenTrack->preFaderFreeze.has_value());
    const std::string freezeAssetId = frozenTrack->preFaderFreeze->assetId;
    const std::string freezeHash = frozenTrack->preFaderFreeze->contentHash;

    const auto currentPack = scratch.base / "current.divisipack";
    const auto fullPack = scratch.base / "full-history.divisipack";
    PackOptions currentOptions;
    const auto currentReport = createPack(scratch.root, currentPack, currentOptions);
    CHECK_FALSE(currentReport.includesHistory);
    CHECK(std::find(currentReport.includedAssets.begin(), currentReport.includedAssets.end(), freezeHash) !=
          currentReport.includedAssets.end());
    PackOptions historyOptions;
    historyOptions.completeHistory = true;
    const auto historyReport = createPack(scratch.root, fullPack, historyOptions);
    CHECK(historyReport.includesHistory);
    CHECK(historyReport.includedRevisions.size() >= 2);

    const auto currentDestination = scratch.base / "current-unpacked.divisi";
    const auto historyDestination = scratch.base / "history-unpacked.divisi";
    const auto currentUnpack = unpackPack(currentPack, currentDestination);
    const auto historyUnpack = unpackPack(fullPack, historyDestination);
    CHECK(currentUnpack.portable);
    CHECK(historyUnpack.portable);

    fixture.session.reset();
    std::filesystem::remove_all(scratch.root); // neither restored project may use this path

    auto currentSession = Session::open(currentDestination, testOptions());
    const auto currentState = currentSession->state(user);
    const auto currentSnapshot = currentSession->snapshot(user);
    REQUIRE(findTrackValue(currentSnapshot, kTarget)->preFaderFreeze.has_value());
    const auto currentUnfreeze = currentSession->unfreezeTrack(
        user, "main", currentState.headRevision, kTarget);
    REQUIRE(currentUnfreeze.ok);
    CHECK_FALSE(findTrackValue(currentSession->snapshot(user), kTarget)->preFaderFreeze.has_value());

    auto historySession = Session::open(historyDestination, testOptions());
    const auto historyState = historySession->state(user);
    const auto historySnapshot = historySession->snapshot(user);
    REQUIRE(findTrackValue(historySnapshot, kTarget)->preFaderFreeze.has_value());
    const auto historicSource = historySession->snapshot(user, "main", fixture.initialRevision);
    CHECK_FALSE(findTrackValue(historicSource, kTarget)->preFaderFreeze.has_value());
    CHECK(findTrackValue(historicSource, kTarget)->deviceIds ==
          findTrackValue(original, kTarget)->deviceIds);
    const auto historyUnfreeze = historySession->unfreezeTrack(
        user, "main", historyState.headRevision, kTarget);
    REQUIRE(historyUnfreeze.ok);
    const auto thawed = historySession->snapshot(user);
    CHECK_FALSE(findTrackValue(thawed, kTarget)->preFaderFreeze.has_value());
    CHECK(std::filesystem::exists(historySession->assetRoot() / freezeHash));
    CHECK(std::none_of(thawed.assets.begin(), thawed.assets.end(), [&](const Asset& asset) {
        return asset.id == freezeAssetId;
    }));
}
