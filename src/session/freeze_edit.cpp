#include <divisi/freeze.hpp>
#include <divisi/freeze_edit.hpp>
#include <divisi/timeline_clock.hpp>

#include "assets_internal.hpp"
#include "session_internal.hpp"

#include <cerrno>
#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <system_error>
#include <utility>
#include <stdexcept>
#include <vector>
#include <cstdlib>

#include <fcntl.h>
#include <openssl/evp.h>
#include <sys/stat.h>
#include <unistd.h>


namespace divisi {
namespace {

constexpr std::uint64_t kMaximumFreezeFrames = 50'000'000;
constexpr std::uint64_t kMaximumFreezeTailFrames = 10'000'000;
constexpr std::uint32_t kFreezeBlockFrames = 1024;

[[nodiscard]] FreezeEditError freezeError(FreezeEditError::Code code,
                                           std::string message) {
    return FreezeEditError{code, std::move(message)};
}

[[nodiscard]] std::expected<std::filesystem::path, FreezeEditError>
canonicalDirectory(const std::filesystem::path& path) {
    std::error_code error;
    const auto canonical = std::filesystem::canonical(path, error);
    if (error || !std::filesystem::is_directory(canonical, error) || error) {
        return std::unexpected(freezeError(FreezeEditError::Code::invalidRequest,
                                            "managed project root must be an existing directory"));
    }
    return canonical;
}

struct StageGuard {
    std::filesystem::path path;
    bool retained{false};
    ~StageGuard() {
        if (retained || path.empty()) return;
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }
};

[[nodiscard]] std::expected<std::filesystem::path, FreezeEditError>
createPrivateStage(const std::filesystem::path& root) {
    std::string pattern = (root / ".divisi-freeze-XXXXXX").string();
    std::vector<char> mutablePattern(pattern.begin(), pattern.end());
    mutablePattern.push_back('\0');
    char* created = ::mkdtemp(mutablePattern.data());
    if (created == nullptr) {
        return std::unexpected(freezeError(FreezeEditError::Code::renderFailure,
                                            "could not create private freeze staging directory"));
    }
    return std::filesystem::path(created);
}

[[nodiscard]] std::uint64_t checkedClipEndFrame(const Clip& clip,
                                                const TimelineClock& clock) {
    if (clip.timebase == ClipTimebase::absolute) {
        if (clip.absoluteDurationFrames == 0 ||
            clip.absoluteDurationFrames > std::numeric_limits<std::uint64_t>::max() -
                                              clip.absoluteFrameAnchor) {
            throw std::overflow_error("absolute clip endpoint is invalid");
        }
        return clip.absoluteFrameAnchor + clip.absoluteDurationFrames;
    }
    return clock.frame_at(clip.start + clip.length);
}

[[nodiscard]] const Track* trackById(const Project& project, std::string_view id) {
    const auto found = std::find_if(project.tracks.begin(), project.tracks.end(),
        [id](const Track& track) { return track.id == id; });
    return found == project.tracks.end() ? nullptr : &*found;
}
[[nodiscard]] Project unsoloedSnapshot(const Project& project) {
    Project result = project;
    for (auto& track : result.tracks) track.solo = false;
    return result;
}


[[nodiscard]] bool inputSamplesFinite(const DecodedAssets& assets) {
    for (const auto& [id, audio] : assets) {
        (void)id;
        for (const Stereo sample : audio.samples) {
            if (!std::isfinite(sample.l) || !std::isfinite(sample.r)) return false;
        }
    }
    return true;
}
[[nodiscard]] std::optional<std::string> validateEligibleAssetRecords(
    std::span<const Asset> assets) {
    for (const Asset& asset : assets) {
        const bool validHash = asset.contentHash.size() == 64 &&
            std::all_of(asset.contentHash.begin(), asset.contentHash.end(), [](unsigned char ch) {
                return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
            });
        if (!validHash || asset.uri != "assets/" + asset.contentHash ||
            asset.mediaType.empty() || asset.sampleRate == 0 || asset.channels == 0 ||
            asset.channels > 2 || asset.frames == 0) {
            return "eligible asset " + asset.id +
                " has missing or unverified managed-content metadata";
        }
    }
    return std::nullopt;
}

[[nodiscard]] std::string expectedDependencyHash(const Project& snapshot,
                                                 const TrackFreezeRequest& request,
                                                 FreezeDependencyClosure* closure = nullptr) {
    const Project context = unsoloedSnapshot(snapshot);
    const auto candidate = computeFreezeCandidateInputs(
        context, request.trackId, request.algorithmVersion, request.seed);
    if (closure) *closure = candidate.closure;
    if (!candidate.closure.supported) return {};
    return candidate.dependencyHash;
}

[[nodiscard]] bool hasFrozenSourceInClosure(const Project& project,
                                             const FreezeDependencyClosure& closure,
                                             std::string* frozenTrackId) {
    for (const auto& id : closure.sourceTrackIds) {
        const auto* track = trackById(project, id);
        if (track != nullptr && track->preFaderFreeze) {
            if (frozenTrackId) *frozenTrackId = id;
            return true;
        }
    }
    return false;
}
[[nodiscard]] std::optional<std::string> referenceSourceInClosure(
    const Project& project, const FreezeDependencyClosure& closure) {
    for (const auto& id : closure.sourceTrackIds) {
        const auto* track = trackById(project, id);
        if (track != nullptr && track->kind == TrackKind::reference) return id;
    }
    return std::nullopt;
}
[[nodiscard]] bool repositoryHasBranch(const Repository& repository,
                                       std::string_view name) {
    const auto branches = repository.branches();
    return std::any_of(branches.begin(), branches.end(),
        [name](const BranchInfo& branch) { return branch.name == name; });
}


[[nodiscard]] std::uint64_t totalOutputFrames(std::uint64_t programEnd,
                                               std::uint64_t tail) {
    if (programEnd == 0 || programEnd > kMaximumFreezeFrames ||
        tail > kMaximumFreezeTailFrames || tail > kMaximumFreezeFrames - programEnd) {
        throw std::length_error("freeze program and explicit tail exceed the bounded frame limit");
    }
    return programEnd + tail;
}

[[nodiscard]] bool sameFreeze(const TrackFreeze& left,
                              const TrackFreeze& right) noexcept {
    return left.schemaVersion == right.schemaVersion &&
        left.algorithmVersion == right.algorithmVersion &&
        left.assetId == right.assetId && left.contentHash == right.contentHash &&
        left.sourceRevision == right.sourceRevision &&
        left.dependencyHash == right.dependencyHash &&
        left.sampleRate == right.sampleRate && left.seed == right.seed &&
        left.programEndFrame == right.programEndFrame && left.tailFrames == right.tailFrames &&
        left.tailTruncated == right.tailTruncated;
}

[[nodiscard]] SessionResult freezeSessionFailure(std::string code,
                                                  std::string message,
                                                  std::string_view branch = {},
                                                  std::string_view revision = {}) {
    SessionResult result;
    result.code = std::move(code);
    result.message = std::move(message);
    result.branch = std::string(branch);
    result.revisionId = std::string(revision);
    return result;
}

[[nodiscard]] bool assetReferenced(const Project& project, std::string_view assetId) {
    if (std::any_of(project.clips.begin(), project.clips.end(), [assetId](const Clip& clip) {
            return clip.assetId == assetId;
        })) return true;
    for (const auto& device : project.devices) {
        if (std::find(device.assetIds.begin(), device.assetIds.end(), assetId) != device.assetIds.end())
            return true;
        if (std::any_of(device.pads.begin(), device.pads.end(), [assetId](const SamplePad& pad) {
                return pad.assetId == assetId;
            })) return true;
    }
    for (const auto& track : project.tracks) {
        if (track.preFaderFreeze && track.preFaderFreeze->assetId == assetId) return true;
    }
    return false;
}

[[nodiscard]] bool artifactPathIsPrivate(const std::filesystem::path& root,
                                          const std::filesystem::path& stage,
                                          const std::filesystem::path& artifact) {
    std::error_code error;
    const auto rootStatus = std::filesystem::symlink_status(root, error);
    if (error || std::filesystem::is_symlink(rootStatus) ||
        !std::filesystem::is_directory(rootStatus)) return false;
    const auto stageStatus = std::filesystem::symlink_status(stage, error);
    if (error || std::filesystem::is_symlink(stageStatus) ||
        !std::filesystem::is_directory(stageStatus)) return false;
    const auto fileStatus = std::filesystem::symlink_status(artifact, error);
    if (error || std::filesystem::is_symlink(fileStatus) ||
        !std::filesystem::is_regular_file(fileStatus)) return false;
    const auto canonicalRoot = std::filesystem::canonical(root, error);
    if (error) return false;
    const auto canonicalStage = std::filesystem::canonical(stage, error);
    if (error || canonicalStage.parent_path() != canonicalRoot) return false;
    const auto canonicalArtifact = std::filesystem::canonical(artifact, error);
    if (error || canonicalArtifact.parent_path() != canonicalStage) return false;
    return true;
}
[[nodiscard]] std::string sha256RegularFile(const std::filesystem::path& path) {
    const int descriptor = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (descriptor < 0) throw std::runtime_error("could not securely open freeze artifact for hashing");
    struct CloseDescriptor {
        int value;
        ~CloseDescriptor() { if (value >= 0) (void)::close(value); }
    } closeDescriptor{descriptor};
    struct stat status {};
    if (::fstat(descriptor, &status) != 0 || !S_ISREG(status.st_mode)) {
        throw std::runtime_error("freeze artifact is not a regular file");
    }
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context(
        EVP_MD_CTX_new(), &EVP_MD_CTX_free);
    if (!context || EVP_DigestInit_ex(context.get(), EVP_sha256(), nullptr) != 1) {
        throw std::runtime_error("could not initialize freeze artifact SHA-256");
    }
    std::array<unsigned char, 64 * 1024> buffer{};
    for (;;) {
        const auto count = ::read(descriptor, buffer.data(), buffer.size());
        if (count < 0) {
            if (errno == EINTR) continue;
            throw std::runtime_error("could not read freeze artifact for SHA-256");
        }
        if (count == 0) break;
        if (EVP_DigestUpdate(context.get(), buffer.data(), static_cast<std::size_t>(count)) != 1) {
            throw std::runtime_error("could not update freeze artifact SHA-256");
        }
    }
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned int digestSize = 0;
    if (EVP_DigestFinal_ex(context.get(), digest.data(), &digestSize) != 1 ||
        digestSize != 32U) {
        throw std::runtime_error("could not finalize freeze artifact SHA-256");
    }
    static constexpr char hex[] = "0123456789abcdef";
    std::string result(64, '0');
    for (std::size_t index = 0; index < 32; ++index) {
        result[index * 2] = hex[digest[index] >> 4U];
        result[index * 2 + 1] = hex[digest[index] & 0x0fU];
    }
    return result;
}


} // namespace

struct PreparedTrackFreeze::Impl {
    std::filesystem::path root;
    std::filesystem::path stageDirectory;
    std::filesystem::path artifactPath;
    std::string artifactHash;
    std::string projectId;
    std::string sourceRevision;
    std::string branch;
    std::string expectedHead;
    std::string trackId;
    std::string dependencyHash;
    std::vector<std::string> sourceTrackIds;
    std::vector<ParameterAddress> blockedLiveParameterAddresses;
    std::uint32_t algorithmVersion{1};
    std::uint32_t sampleRate{};
    std::uint64_t seed{};
    std::uint64_t programEndFrame{};
    std::uint64_t tailFrames{};
    bool tailTruncated{false};

    ~Impl() {
        if (stageDirectory.empty()) return;
        std::error_code ignored;
        std::filesystem::remove_all(stageDirectory, ignored);
    }
};

PreparedTrackFreeze::PreparedTrackFreeze(std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}
PreparedTrackFreeze::~PreparedTrackFreeze() = default;
PreparedTrackFreeze::PreparedTrackFreeze(PreparedTrackFreeze&&) noexcept = default;
PreparedTrackFreeze& PreparedTrackFreeze::operator=(PreparedTrackFreeze&&) noexcept = default;

PreparedTrackFreeze::operator bool() const noexcept { return impl_ != nullptr; }
std::string_view PreparedTrackFreeze::branch() const noexcept {
    return impl_ ? std::string_view(impl_->branch) : std::string_view{};
}
std::string_view PreparedTrackFreeze::expectedHead() const noexcept {
    return impl_ ? std::string_view(impl_->expectedHead) : std::string_view{};
}
std::string_view PreparedTrackFreeze::trackId() const noexcept {
    return impl_ ? std::string_view(impl_->trackId) : std::string_view{};
}
std::string_view PreparedTrackFreeze::dependencyHash() const noexcept {
    return impl_ ? std::string_view(impl_->dependencyHash) : std::string_view{};
}
std::uint32_t PreparedTrackFreeze::sampleRate() const noexcept {
    return impl_ ? impl_->sampleRate : 0;
}
std::uint64_t PreparedTrackFreeze::programEndFrame() const noexcept {
    return impl_ ? impl_->programEndFrame : 0;
}
std::uint64_t PreparedTrackFreeze::audibleTailFrames() const noexcept {
    return impl_ ? impl_->tailFrames : 0;
}
bool PreparedTrackFreeze::tailTruncated() const noexcept {
    return impl_ && impl_->tailTruncated;
}

std::expected<PreparedTrackFreeze, FreezeEditError>
prepare_track_freeze(const Project& snapshot,
                     const std::filesystem::path& managedRoot,
                     const TrackFreezeRequest& request,
                     std::stop_token stop) {
    try {
        if (stop.stop_requested()) {
            return std::unexpected(freezeError(FreezeEditError::Code::cancelled,
                                                "freeze preparation was cancelled"));
        }
        if (request.branch.empty() || request.expectedHead.empty() || request.trackId.empty() ||
            request.algorithmVersion != 1 || request.tailFrames > kMaximumFreezeTailFrames ||
            snapshot.id.empty() || snapshot.revisionId.empty() ||
            snapshot.revisionId != request.expectedHead || snapshot.sampleRate == 0 ||
            snapshot.sampleRate > 768'000) {
            return std::unexpected(freezeError(FreezeEditError::Code::invalidRequest,
                                                "freeze request must identify the exact supported snapshot, track, algorithm, and bounded tail"));
        }
        const auto projectValidation = validate(snapshot);
        if (!projectValidation.ok()) {
            const auto& issue = projectValidation.issues.front();
            return std::unexpected(freezeError(FreezeEditError::Code::invalidRequest,
                "freeze snapshot failed project validation at " + issue.path + ": " + issue.message));
        }
        const auto root = canonicalDirectory(managedRoot);
        if (!root) return std::unexpected(root.error());
        const auto* target = trackById(snapshot, request.trackId);
        if (target == nullptr ||
            (target->kind != TrackKind::audio && target->kind != TrackKind::instrument)) {
            return std::unexpected(freezeError(FreezeEditError::Code::unsupportedTopology,
                                                "only an audio or instrument track can be frozen"));
        }
        if (target->preFaderFreeze) {
            return std::unexpected(freezeError(FreezeEditError::Code::invalidRequest,
                                                "track is already frozen; explicitly unfreeze before preparing another freeze"));
        }

        FreezeDependencyClosure closure;
        const auto dependencyHash = expectedDependencyHash(snapshot, request, &closure);
        if (!closure.supported || dependencyHash.empty()) {
            return std::unexpected(freezeError(FreezeEditError::Code::unsupportedTopology,
                closure.failureReason.empty() ? "track source dependency closure is unsupported"
                                              : closure.failureReason));
        }
        if (const auto referenceId = referenceSourceInClosure(snapshot, closure)) {
            return std::unexpected(freezeError(FreezeEditError::Code::unsupportedTopology,
                "source closure directly depends on unsupported reference track " + *referenceId));
        }
        std::string frozenSource;
        if (hasFrozenSourceInClosure(snapshot, closure, &frozenSource)) {
            return std::unexpected(freezeError(FreezeEditError::Code::unsupportedTopology,
                "source closure includes already-frozen track " + frozenSource + "; unfreeze it before rendering this freeze"));
        }

        const auto projection = make_non_reference_audio_projection(snapshot);
        if (const auto invalid = validateEligibleAssetRecords(
                std::span<const Asset>(projection.assets))) {
            return std::unexpected(freezeError(FreezeEditError::Code::missingInput, *invalid));
        }
        Project renderProject = projection.project ? *projection.project : snapshot;
        for (auto& track : renderProject.tracks) track.solo = false;
        const std::set<std::string, std::less<>> sourceTracks(
            closure.sourceTrackIds.begin(), closure.sourceTrackIds.end());
        std::vector<std::string_view> unrelatedFrozenTracks;
        for (const Track& track : renderProject.tracks) {
            if (track.preFaderFreeze && !sourceTracks.contains(track.id))
                unrelatedFrozenTracks.push_back(track.id);
        }
        const auto decoded = load_project_assets(std::span<const Asset>(projection.assets), *root);
        if (!decoded) {
            return std::unexpected(freezeError(FreezeEditError::Code::missingInput,
                "eligible project input could not be verified or decoded: " + decoded.error().message));
        }
        if (!inputSamplesFinite(*decoded)) {
            return std::unexpected(freezeError(FreezeEditError::Code::missingInput,
                                                "eligible project input contains non-finite samples"));
        }
        const auto views = make_audio_asset_views(*decoded);
        const std::string tapName = request.trackId + "/pre";
        const std::array<std::string_view, 1> requestedTapIds{tapName};
        EngineCompileOptions compileOptions;
        compileOptions.assets = views;
        compileOptions.includeReferenceTracks = false;
        compileOptions.requestedTapIds = requestedTapIds;
        compileOptions.ignoreFrozenProgramEndTrackIds = unrelatedFrozenTracks;
        EngineConfig engineConfig;
        engineConfig.sampleRate = static_cast<double>(snapshot.sampleRate);
        engineConfig.seed = request.seed;
        engineConfig.maxFrames = kFreezeBlockFrames;
        std::string compileError;
        auto engine = Engine::compile(renderProject, engineConfig, compileOptions, &compileError);
        if (!engine) {
            return std::unexpected(freezeError(FreezeEditError::Code::unsupportedTopology,
                compileError.empty() ? "offline engine could not compile the freeze source context"
                                     : compileError));
        }

        TimelineClock clock(renderProject, snapshot.sampleRate);
        std::uint64_t programEndFrame = 0;
        for (const Clip& clip : renderProject.clips) {
            if (!sourceTracks.contains(clip.trackId)) continue;
            programEndFrame = std::max(programEndFrame, checkedClipEndFrame(clip, clock));
        }
        const auto schedule = engine->schedule();
        for (const ScheduledNote& note : schedule.notes) {
            if (sourceTracks.contains(note.trackId)) {
                programEndFrame = std::max(programEndFrame, note.endFrame);
            }
        }
        std::uint64_t outputFrames = 0;
        try {
            outputFrames = totalOutputFrames(programEndFrame, request.tailFrames);
        } catch (const std::exception& error) {
            return std::unexpected(freezeError(FreezeEditError::Code::invalidRequest,
                                                error.what()));
        }
        const TapHandle preTap = engine->find_tap(tapName);
        if (!preTap) {
            return std::unexpected(freezeError(FreezeEditError::Code::unsupportedTopology,
                                                "engine does not expose the requested track pre-fader tap"));
        }
        if (!engine->prepare_playback(0, programEndFrame)) {
            return std::unexpected(freezeError(FreezeEditError::Code::renderFailure,
                                                "offline engine could not prepare the fenced freeze interval"));
        }
        if (stop.stop_requested()) {
            return std::unexpected(freezeError(FreezeEditError::Code::cancelled,
                                                "freeze preparation was cancelled"));
        }

        auto stage = createPrivateStage(*root);
        if (!stage) return std::unexpected(stage.error());
        StageGuard stageGuard{*stage, false};
        const auto artifact = *stage / "freeze.wav";
        WavOptions wavOptions;
        wavOptions.sampleRate = snapshot.sampleRate;
        wavOptions.encoding = WavEncoding::float32;
        wavOptions.maxFrames = outputFrames;
        auto opened = WavWriter::open(artifact, wavOptions);
        if (!opened) {
            return std::unexpected(freezeError(FreezeEditError::Code::renderFailure,
                                                "could not open private freeze artifact: " + opened.error().message));
        }
        WavWriter writer = std::move(*opened);
        std::array<float, kFreezeBlockFrames> left{};
        std::array<float, kFreezeBlockFrames> right{};
        auto captureTap = [&](std::uint32_t frames) -> std::optional<FreezeEditError> {
            const auto samples = engine->tap_buffer(preTap);
            if (samples.size() != frames) {
                return freezeError(FreezeEditError::Code::renderFailure,
                                   "pre-fader tap did not return the exact rendered block");
            }
            for (const Stereo sample : samples) {
                if (!std::isfinite(sample.l) || !std::isfinite(sample.r)) {
                    return freezeError(FreezeEditError::Code::renderFailure,
                                       "pre-fader tap produced non-finite PCM");
                }
            }
            auto written = writer.write(samples);
            if (!written) {
                return freezeError(FreezeEditError::Code::renderFailure,
                                   "freeze artifact write failed: " + written.error().message);
            }
            return std::nullopt;
        };

        std::uint64_t cursor = 0;
        while (cursor < programEndFrame) {
            if (stop.stop_requested()) {
                return std::unexpected(freezeError(FreezeEditError::Code::cancelled,
                                                    "freeze preparation was cancelled"));
            }
            const auto frames = static_cast<std::uint32_t>(std::min<std::uint64_t>(
                kFreezeBlockFrames, programEndFrame - cursor));
            if (!engine->render(left.data(), right.data(), frames) ||
                engine->frame_position() != cursor + frames) {
                return std::unexpected(freezeError(FreezeEditError::Code::renderFailure,
                                                    "offline engine failed to render the exact project-frame interval"));
            }
            if (const auto failure = captureTap(frames)) return std::unexpected(*failure);
            cursor += frames;
        }
        engine->stop(true);
        std::uint64_t tailRendered = 0;
        while (tailRendered < request.tailFrames) {
            if (stop.stop_requested()) {
                return std::unexpected(freezeError(FreezeEditError::Code::cancelled,
                                                    "freeze preparation was cancelled"));
            }
            const auto frames = static_cast<std::uint32_t>(std::min<std::uint64_t>(
                kFreezeBlockFrames, request.tailFrames - tailRendered));
            if (!engine->render_monitor(left.data(), right.data(), frames)) {
                return std::unexpected(freezeError(FreezeEditError::Code::renderFailure,
                                                    "offline engine failed while rendering the explicit tail"));
            }
            if (const auto failure = captureTap(frames)) return std::unexpected(*failure);
            tailRendered += frames;
        }
        EngineFault fault;
        if (engine->consume_fault(fault)) {
            return std::unexpected(freezeError(FreezeEditError::Code::renderFailure,
                                                "offline engine reported a processing fault during freeze render"));
        }
        auto closed = writer.close();
        if (!closed) {
            return std::unexpected(freezeError(FreezeEditError::Code::renderFailure,
                                                "freeze artifact finalization failed: " + closed.error().message));
        }
        if (writer.frames_written() != outputFrames ||
            !artifactPathIsPrivate(*root, *stage, artifact)) {
            return std::unexpected(freezeError(FreezeEditError::Code::invalidArtifact,
                                                "freeze artifact is truncated or escaped its private managed staging directory"));
        }
        DecodeOptions verifyOptions;
        verifyOptions.maxFrames = kMaximumFreezeFrames;
        auto verifiedArtifact = decode_audio_file(artifact, verifyOptions);
        if (!verifiedArtifact || verifiedArtifact->sampleRate != snapshot.sampleRate ||
            verifiedArtifact->sourceSampleRate != snapshot.sampleRate ||
            verifiedArtifact->sourceChannels != 2 ||
            verifiedArtifact->sourceFrames != outputFrames ||
            verifiedArtifact->samples.size() != outputFrames ||
            !std::all_of(verifiedArtifact->samples.begin(), verifiedArtifact->samples.end(),
                [](const Stereo sample) {
                    return std::isfinite(sample.l) && std::isfinite(sample.r);
                })) {
            return std::unexpected(freezeError(FreezeEditError::Code::invalidArtifact,
                verifiedArtifact ? "freeze artifact metadata or frame count does not match its render"
                                 : "freeze artifact could not be decoded: " + verifiedArtifact.error().message));
        }
        const std::string artifactHash = sha256RegularFile(artifact);
        if (stop.stop_requested()) {
            return std::unexpected(freezeError(FreezeEditError::Code::cancelled,
                                                "freeze preparation was cancelled"));
        }

        auto prepared = std::make_unique<PreparedTrackFreeze::Impl>();
        prepared->root = *root;
        prepared->stageDirectory = *stage;
        prepared->artifactPath = artifact;
        prepared->artifactHash = artifactHash;
        prepared->projectId = snapshot.id;
        prepared->sourceRevision = snapshot.revisionId;
        prepared->branch = request.branch;
        prepared->expectedHead = request.expectedHead;
        prepared->trackId = request.trackId;
        prepared->dependencyHash = dependencyHash;
        prepared->sourceTrackIds = closure.sourceTrackIds;
        prepared->blockedLiveParameterAddresses = closure.blockedLiveParameterAddresses;
        prepared->algorithmVersion = request.algorithmVersion;
        prepared->sampleRate = snapshot.sampleRate;
        prepared->seed = request.seed;
        prepared->programEndFrame = programEndFrame;
        prepared->tailFrames = request.tailFrames;
        prepared->tailTruncated = request.tailTruncated;
        stageGuard.retained = true;
        return PreparedTrackFreeze(std::move(prepared));
    } catch (const std::exception& error) {
        return std::unexpected(freezeError(FreezeEditError::Code::renderFailure,
                                            std::string("freeze preparation failed: ") + error.what()));
    } catch (...) {
        return std::unexpected(freezeError(FreezeEditError::Code::renderFailure,
                                            "freeze preparation failed with an unknown error"));
    }
}

SessionResult Session::commitTrackFreeze(const ClientContext& client,
                                         PreparedTrackFreeze&& prepared) {
    impl_->requireOwnerThread();
    auto value = std::move(prepared.impl_);
    if (!value) return freezeSessionFailure("INVALID_FREEZE", "prepared freeze record is empty");
    try {
        if (!client.trustedUser || client.liveEditScope) {
            return freezeSessionFailure("PERMISSION_DENIED",
                "track freeze commit requires the trusted local owner and cannot use a scoped remote edit");
        }
        if (value->branch.empty() || value->expectedHead.empty() || value->trackId.empty() ||
            value->projectId.empty() || value->sourceRevision != value->expectedHead) {
            return freezeSessionFailure("INVALID_FREEZE", "prepared freeze identity is incomplete");
        }
        const auto branch = std::string_view(value->branch);
        if (!repositoryHasBranch(*impl_->repository, branch)) {
            return freezeSessionFailure("INVALID_BRANCH", "prepared freeze branch does not exist", branch);
        }
        if (!impl_->canWrite(client, branch)) {
            return freezeSessionFailure("PERMISSION_DENIED", "client cannot write the prepared freeze branch", branch);
        }
        const auto head = impl_->repository->head(branch);
        if (head.headRevision != value->expectedHead) {
            return freezeSessionFailure("STALE_REVISION", "branch head changed after freeze preparation",
                                        branch, head.headRevision);
        }
        const auto root = canonicalDirectory(impl_->repository->root());
        if (!root || *root != value->root ||
            !artifactPathIsPrivate(*root, value->stageDirectory, value->artifactPath)) {
            return freezeSessionFailure("INVALID_FREEZE", "prepared artifact does not belong to this managed project root",
                                        branch, head.headRevision);
        }
        Project before = impl_->repository->loadRevision(head.headRevision);
        if (before.id != value->projectId || before.revisionId != value->sourceRevision) {
            return freezeSessionFailure("STALE_REVISION", "prepared project identity no longer matches the branch head",
                                        branch, head.headRevision);
        }
        const auto* target = trackById(before, value->trackId);
        if (target == nullptr || target->preFaderFreeze ||
            (target->kind != TrackKind::audio && target->kind != TrackKind::instrument)) {
            return freezeSessionFailure("INVALID_FREEZE", "target track is missing, already frozen, or unsupported",
                                        branch, head.headRevision);
        }
        const Project sourceContext = unsoloedSnapshot(before);
        const auto candidateInputs = computeFreezeCandidateInputs(
            sourceContext, value->trackId, value->algorithmVersion, value->seed);
        const FreezeDependencyClosure& closure = candidateInputs.closure;
        if (!closure.supported || candidateInputs.dependencyHash != value->dependencyHash ||
            closure.sourceTrackIds != value->sourceTrackIds ||
            closure.blockedLiveParameterAddresses != value->blockedLiveParameterAddresses) {
            return freezeSessionFailure("STALE_FREEZE", "track source dependencies changed after freeze preparation",
                                        branch, head.headRevision);
        }
        if (const auto referenceId = referenceSourceInClosure(before, closure)) {
            return freezeSessionFailure("UNSUPPORTED_TOPOLOGY",
                "source closure directly depends on unsupported reference track " + *referenceId,
                branch, head.headRevision);
        }
        for (const auto& [token, gesture] : impl_->gestures) {
            (void)token;
            if (gesture.branch != branch) continue;
            if (std::find(closure.blockedLiveParameterAddresses.begin(),
                          closure.blockedLiveParameterAddresses.end(), gesture.target) !=
                closure.blockedLiveParameterAddresses.end()) {
                return freezeSessionFailure("HUMAN_OVERRIDE",
                    "an active parameter gesture touches the freeze source closure; cancel or finish it first",
                    branch, head.headRevision);
            }
        }
        const auto projection = make_non_reference_audio_projection(before);
        if (const auto invalid = validateEligibleAssetRecords(
                std::span<const Asset>(projection.assets))) {
            return freezeSessionFailure("UNRESOLVED_DEPENDENCY", *invalid,
                                        branch, head.headRevision);
        }
        AssetLoadOptions inputOptions;
        const auto inputAssets = load_project_assets(
            std::span<const Asset>(projection.assets), *root, inputOptions);
        if (!inputAssets || !inputSamplesFinite(*inputAssets)) {
            return freezeSessionFailure("UNRESOLVED_DEPENDENCY",
                inputAssets ? "eligible source assets contain non-finite samples"
                            : "eligible source asset verification failed: " + inputAssets.error().message,
                branch, head.headRevision);
        }
        const std::uint64_t totalFrames = totalOutputFrames(value->programEndFrame, value->tailFrames);
        if (value->sampleRate != before.sampleRate ||
            !artifactPathIsPrivate(*root, value->stageDirectory, value->artifactPath)) {
            return freezeSessionFailure("INVALID_FREEZE", "prepared artifact metadata is invalid",
                                        branch, head.headRevision);
        }
        DecodeOptions verifyOptions;
        verifyOptions.maxFrames = kMaximumFreezeFrames;
        auto verified = decode_audio_file(value->artifactPath, verifyOptions);
        if (!verified || verified->sampleRate != value->sampleRate ||
            verified->sourceSampleRate != value->sampleRate || verified->sourceChannels != 2 ||
            verified->sourceFrames != totalFrames || verified->samples.size() != totalFrames ||
            !std::all_of(verified->samples.begin(), verified->samples.end(), [](const Stereo sample) {
                return std::isfinite(sample.l) && std::isfinite(sample.r);
            })) {
            return freezeSessionFailure("INVALID_FREEZE",
                verified ? "freeze artifact is truncated or mismatched"
                         : "freeze artifact failed verification: " + verified.error().message,
                branch, head.headRevision);
        }
        if (sha256RegularFile(value->artifactPath) != value->artifactHash) {
            return freezeSessionFailure("INVALID_FREEZE", "prepared artifact content changed after validation",
                                        branch, head.headRevision);
        }

        const auto imported = impl_->repository->importAsset(value->artifactPath);
        if (imported.sha256 != value->artifactHash) {
            return freezeSessionFailure("ASSET_VERIFY_FAILED", "imported freeze bytes differ from the validated artifact",
                                        branch, head.headRevision);
        }
        if (!impl_->repository->verifyAsset(imported.sha256)) {
            return freezeSessionFailure("ASSET_VERIFY_FAILED", "imported freeze content failed SHA-256 verification",
                                        branch, head.headRevision);
        }
        const auto importedAudio = decode_audio_file(impl_->repository->assetPath(imported.sha256), verifyOptions);
        if (!importedAudio || importedAudio->sampleRate != value->sampleRate ||
            importedAudio->sourceSampleRate != value->sampleRate || importedAudio->sourceChannels != 2 ||
            importedAudio->sourceFrames != totalFrames || importedAudio->samples.size() != totalFrames) {
            return freezeSessionFailure("ASSET_VERIFY_FAILED", "managed freeze asset failed PCM metadata verification",
                                        branch, head.headRevision);
        }

        Project candidate = before;
        const auto targetIt = std::find_if(candidate.tracks.begin(), candidate.tracks.end(),
            [&](const Track& track) { return track.id == value->trackId; });
        if (targetIt == candidate.tracks.end()) {
            return freezeSessionFailure("STALE_FREEZE", "target track disappeared before freeze commit",
                                        branch, head.headRevision);
        }
        const auto assetId = session_detail::addOrReuseAsset(
            candidate,
            session_detail::makeAsset(impl_->newId("freezeAsset"), imported.sha256,
                                     "audio/wav", session_detail::AudioMetadata{
                                         value->sampleRate, 2, totalFrames}),
            [&] { return impl_->newId("freezeAsset"); }, nullptr);
        if (assetId.empty()) {
            return freezeSessionFailure("ASSET_VERIFY_FAILED", "could not bind imported freeze asset",
                                        branch, head.headRevision);
        }
        TrackFreeze binding;
        binding.schemaVersion = currentTrackFreezeSchemaVersion;
        binding.algorithmVersion = value->algorithmVersion;
        binding.assetId = assetId;
        binding.contentHash = imported.sha256;
        binding.sourceRevision = value->sourceRevision;
        binding.dependencyHash = value->dependencyHash;
        binding.sampleRate = value->sampleRate;
        binding.seed = value->seed;
        binding.programEndFrame = value->programEndFrame;
        binding.tailFrames = value->tailFrames;
        binding.tailTruncated = value->tailTruncated;
        targetIt->preFaderFreeze = std::move(binding);

        auto result = impl_->commitCandidate(client, branch, head.headRevision,
            std::move(candidate), before, "Freeze track", {}, true, false, {},
            "edit", {}, VerifiedMutationCapability::verifiedFreeze);
        if (result.ok) {
            result.trackId = value->trackId;
            result.assetId = assetId;
            result.contentHash = imported.sha256;
        }
        impl_->notifyPending();
        return result;
    } catch (const std::exception& error) {
        impl_->notifyPending();
        return freezeSessionFailure("FREEZE_COMMIT_FAILED", error.what(),
                                    value->branch, value->expectedHead);
    } catch (...) {
        impl_->notifyPending();
        return freezeSessionFailure("FREEZE_COMMIT_FAILED", "unknown freeze commit failure",
                                    value->branch, value->expectedHead);
    }
}

SessionResult Session::unfreezeTrack(const ClientContext& client,
                                     std::string_view branchName,
                                     std::string_view expectedHead,
                                     std::string_view trackId,
                                     std::string label) {
    impl_->requireOwnerThread();
    try {
        if (!client.trustedUser || client.liveEditScope) {
            return freezeSessionFailure("PERMISSION_DENIED",
                "unfreeze requires the trusted local owner and cannot use a scoped remote edit");
        }
        const auto branch = impl_->resolveBranch(branchName, client);
        if (!repositoryHasBranch(*impl_->repository, branch)) {
            return freezeSessionFailure("INVALID_BRANCH", "unfreeze branch does not exist", branch);
        }
        if (!impl_->canWrite(client, branch)) {
            return freezeSessionFailure("PERMISSION_DENIED", "client cannot write this branch", branch);
        }
        const auto head = impl_->repository->head(branch);
        if (head.headRevision != expectedHead) {
            return freezeSessionFailure("STALE_REVISION", "branch head changed before unfreeze",
                                        branch, head.headRevision);
        }
        Project before = impl_->repository->loadRevision(head.headRevision);
        auto candidate = before;
        auto track = std::find_if(candidate.tracks.begin(), candidate.tracks.end(),
            [trackId](const Track& value) { return value.id == trackId; });
        if (track == candidate.tracks.end() || !track->preFaderFreeze) {
            return freezeSessionFailure("NOT_FROZEN", "target track has no pre-fader freeze",
                                        branch, head.headRevision);
        }
        const auto freezeAssetId = track->preFaderFreeze->assetId;
        track->preFaderFreeze.reset();
        if (!assetReferenced(candidate, freezeAssetId)) {
            candidate.assets.erase(std::remove_if(candidate.assets.begin(), candidate.assets.end(),
                [freezeAssetId](const Asset& asset) { return asset.id == freezeAssetId; }),
                candidate.assets.end());
        }
        const auto* originalTrack = trackById(before, trackId);
        if (originalTrack == nullptr) {
            return freezeSessionFailure("NOT_FROZEN", "target track disappeared during unfreeze",
                                        branch, head.headRevision);
        }
        const Project sourceContext = unsoloedSnapshot(before);
        const auto inputs = computeFreezeCandidateInputs(
            sourceContext, trackId, originalTrack->preFaderFreeze->algorithmVersion,
            originalTrack->preFaderFreeze->seed);
        if (!inputs.closure.supported) {
            return freezeSessionFailure("UNRESOLVED_DEPENDENCY",
                inputs.closure.failureReason.empty()
                    ? "original source closure cannot be restored"
                    : inputs.closure.failureReason,
                branch, head.headRevision);
        }
        if (const auto referenceId = referenceSourceInClosure(before, inputs.closure)) {
            return freezeSessionFailure("UNRESOLVED_DEPENDENCY",
                "original source closure depends on unsupported reference track " + *referenceId,
                branch, head.headRevision);
        }
        const auto root = canonicalDirectory(impl_->repository->root());
        if (!root) {
            return freezeSessionFailure("UNRESOLVED_DEPENDENCY", root.error().message,
                                        branch, head.headRevision);
        }
        const auto projection = make_non_reference_audio_projection(candidate);
        AssetLoadOptions inputOptions;
        const auto decoded = load_project_assets(
            std::span<const Asset>(projection.assets), *root, inputOptions);
        if (!decoded || !inputSamplesFinite(*decoded)) {
            return freezeSessionFailure("UNRESOLVED_DEPENDENCY",
                decoded ? "original source assets contain non-finite samples"
                        : "original source asset verification failed: " + decoded.error().message,
                branch, head.headRevision);
        }
        auto result = impl_->commitCandidate(client, branch, head.headRevision,
            std::move(candidate), before, std::move(label), {}, true, false, {},
            "edit", {}, VerifiedMutationCapability::verifiedFreeze);
        if (result.ok) result.trackId = std::string(trackId);
        impl_->notifyPending();
        return result;
    } catch (const std::exception& error) {
        impl_->notifyPending();
        return freezeSessionFailure("UNFREEZE_FAILED", error.what(), branchName, expectedHead);
    } catch (...) {
        impl_->notifyPending();
        return freezeSessionFailure("UNFREEZE_FAILED", "unknown unfreeze failure", branchName, expectedHead);
    }
}

std::optional<std::string> frozenSourceMutationConflict(const Project& before,
                                                         const Project& after) {
    std::map<std::string, const Track*, std::less<>> beforeTracks;
    std::map<std::string, const Track*, std::less<>> afterTracks;
    for (const auto& track : before.tracks) beforeTracks.emplace(track.id, &track);
    const Project beforeContext = unsoloedSnapshot(before);
    const Project afterContext = unsoloedSnapshot(after);
    for (const auto& track : after.tracks) afterTracks.emplace(track.id, &track);
    const auto assetForId = [](const Project& project, std::string_view assetId) -> const Asset* {
        const auto found = std::find_if(project.assets.begin(), project.assets.end(),
            [assetId](const Asset& asset) { return asset.id == assetId; });
        return found == project.assets.end() ? nullptr : &*found;
    };
    for (const auto& [id, oldTrack] : beforeTracks) {
        if (!oldTrack->preFaderFreeze) continue;
        const auto found = afterTracks.find(id);
        if (found == afterTracks.end()) return id;
        const auto* newTrack = found->second;
        if (!newTrack->preFaderFreeze || !sameFreeze(*oldTrack->preFaderFreeze,
                                                      *newTrack->preFaderFreeze)) return id;
        const auto* oldAsset = assetForId(before, oldTrack->preFaderFreeze->assetId);
        const auto* newAsset = assetForId(after, newTrack->preFaderFreeze->assetId);
        if (oldAsset == nullptr || newAsset == nullptr ||
            oldAsset->contentHash != newAsset->contentHash ||
            oldAsset->mediaType != newAsset->mediaType || oldAsset->uri != newAsset->uri ||
            oldAsset->sampleRate != newAsset->sampleRate ||
            oldAsset->channels != newAsset->channels || oldAsset->frames != newAsset->frames) return id;
        const auto oldInputs = computeFreezeCandidateInputs(beforeContext, id,
            oldTrack->preFaderFreeze->algorithmVersion, oldTrack->preFaderFreeze->seed);
        const auto newInputs = computeFreezeCandidateInputs(afterContext, id,
            oldTrack->preFaderFreeze->algorithmVersion, oldTrack->preFaderFreeze->seed);
        if (!oldInputs.closure.supported || !newInputs.closure.supported ||
            oldInputs.dependencyHash != newInputs.dependencyHash ||
            oldInputs.closure.sourceTrackIds != newInputs.closure.sourceTrackIds) return id;

    }
    for (const auto& [id, newTrack] : afterTracks) {
        if (!newTrack->preFaderFreeze) continue;
        const auto found = beforeTracks.find(id);
        if (found == beforeTracks.end() || !found->second->preFaderFreeze) return id;
    }
    return std::nullopt;
}

std::optional<std::string> frozenParameterMutationConflict(
    const Project& project, const ParameterAddress& target) {
    const Project sourceContext = unsoloedSnapshot(project);
    for (const auto& track : project.tracks) {
        if (!track.preFaderFreeze) continue;
        const auto closure = deriveFreezeDependencyClosure(sourceContext, track.id);
        if (!closure.supported) return track.id;
        if (std::find(closure.blockedLiveParameterAddresses.begin(),
                      closure.blockedLiveParameterAddresses.end(), target) !=
            closure.blockedLiveParameterAddresses.end()) return track.id;
    }
    return std::nullopt;
}

std::optional<std::string> playbackMaskMutationConflict(const Project& before,
                                                         const Project& after) {
    std::map<std::string, const Clip*, std::less<>> beforeClips;
    std::map<std::string, const Clip*, std::less<>> afterClips;
    for (const auto& clip : before.clips) beforeClips.emplace(clip.id, &clip);
    for (const auto& clip : after.clips) afterClips.emplace(clip.id, &clip);
    const auto sameAssetBytes = [](const Project& left, const Project& right,
                                   std::string_view assetId) {
        if (assetId.empty()) return true;
        const auto locate = [assetId](const Project& project) -> const Asset* {
            const auto found = std::find_if(project.assets.begin(), project.assets.end(),
                [assetId](const Asset& asset) { return asset.id == assetId; });
            return found == project.assets.end() ? nullptr : &*found;
        };
        const auto* a = locate(left);
        const auto* b = locate(right);
        return a != nullptr && b != nullptr && a->contentHash == b->contentHash &&
            a->mediaType == b->mediaType && a->sampleRate == b->sampleRate &&
            a->channels == b->channels && a->frames == b->frames;
    };
    const auto sameSource = [&](const Clip& left, const Clip& right) {
        const bool samePlacement = left.timebase == ClipTimebase::absolute
            ? left.absoluteFrameAnchor == right.absoluteFrameAnchor &&
                  left.absoluteDurationFrames == right.absoluteDurationFrames
            : left.length == right.length;
        return left.trackId == right.trackId && left.assetId == right.assetId &&
            left.patternId == right.patternId && left.timebase == right.timebase &&
            left.sourceStartFrame == right.sourceStartFrame &&
            left.sourceEndFrame == right.sourceEndFrame && left.loop == right.loop &&
            samePlacement && left.sourceOffset == right.sourceOffset &&
            sameAssetBytes(before, after, left.assetId);
    };
    const auto provenCopy = [&](const Clip& clip) {
        return std::find_if(before.clips.begin(), before.clips.end(),
            [&](const Clip& oldClip) {
                return !oldClip.playbackMask.empty() &&
                    oldClip.playbackMask == clip.playbackMask &&
                    sameSource(oldClip, clip);
            }) != before.clips.end();
    };
    for (const auto& [id, oldClip] : beforeClips) {
        if (oldClip->playbackMask.empty()) continue;
        const auto found = afterClips.find(id);
        if (found == afterClips.end()) continue;
        const auto* newClip = found->second;
        if (oldClip->playbackMask != newClip->playbackMask ||
            !sameSource(*oldClip, *newClip)) {
            return "clip " + id + " has a verified playback mask; source and mask changes require a verified recording transaction";
        }
    }
    for (const auto& [id, newClip] : afterClips) {
        if (newClip->playbackMask.empty()) continue;
        const auto found = beforeClips.find(id);
        if (found == beforeClips.end()) {
            if (!provenCopy(*newClip)) {
                return "new playback masks require a verified recording transaction; arbitrary mask injection is denied";
            }
            continue;
        }
        if (found->second->playbackMask.empty() && !provenCopy(*newClip)) {
            return "playback masks cannot be injected into an existing clip outside a verified recording transaction";
        }
    }
    return std::nullopt;
}
bool verifiedProtectedHistoryMerge(
    const Repository& repository, const Project& before, const Project& after,
    const std::vector<std::string>& additionalParents) {
    if (additionalParents.empty() || before.id != after.id || !validate(after).ok()) return false;
    try {
        std::vector<Project> parents;
        parents.reserve(additionalParents.size());
        for (const auto& id : additionalParents) {
            Project parent = repository.loadRevision(id);
            if (parent.id != after.id) return false;
            parents.push_back(std::move(parent));
        }

        const bool freezeConflict = frozenSourceMutationConflict(before, after).has_value();
        const bool maskConflict = playbackMaskMutationConflict(before, after).has_value();
        if (!freezeConflict && !maskConflict) return true;

        const auto sameOptionalFreeze = [](const std::optional<TrackFreeze>& left,
                                           const std::optional<TrackFreeze>& right) {
            if (left.has_value() != right.has_value()) return false;
            return !left || sameFreeze(*left, *right);
        };
        const auto parentHasFreezeState = [&](std::string_view trackId,
                                              const std::optional<TrackFreeze>& binding) {
            return std::any_of(parents.begin(), parents.end(), [&](const Project& parent) {
                const auto* track = trackById(parent, trackId);
                return track != nullptr && sameOptionalFreeze(track->preFaderFreeze, binding);
            });
        };

        const Project afterContext = unsoloedSnapshot(after);
        for (const Track& oldTrack : before.tracks) {
            if (!oldTrack.preFaderFreeze) continue;
            const auto* newTrack = trackById(after, oldTrack.id);
            if (newTrack == nullptr) return false;
            if (sameOptionalFreeze(oldTrack.preFaderFreeze, newTrack->preFaderFreeze)) {
                const auto binding = *oldTrack.preFaderFreeze;
                const auto check = checkFreezeBinding(afterContext, oldTrack.id, binding);
                if (!check.current) return false;
                const auto oldInputs = computeFreezeCandidateInputs(
                    unsoloedSnapshot(before), oldTrack.id, binding.algorithmVersion, binding.seed);
                const auto newInputs = computeFreezeCandidateInputs(
                    afterContext, oldTrack.id, binding.algorithmVersion, binding.seed);
                if (!oldInputs.closure.supported || !newInputs.closure.supported ||
                    oldInputs.dependencyHash != newInputs.dependencyHash) return false;
                continue;
            }
            if (!parentHasFreezeState(oldTrack.id, newTrack->preFaderFreeze)) return false;
            if (!newTrack->preFaderFreeze) {
                const auto oldBinding = *oldTrack.preFaderFreeze;
                const auto afterInputs = computeFreezeCandidateInputs(
                    afterContext, oldTrack.id, oldBinding.algorithmVersion, oldBinding.seed);
                if (!afterInputs.closure.supported ||
                    referenceSourceInClosure(after, afterInputs.closure)) return false;
                const bool sourceFromUnfrozenParent = std::any_of(
                    parents.begin(), parents.end(), [&](const Project& parent) {
                        const auto* parentTrack = trackById(parent, oldTrack.id);
                        if (parentTrack == nullptr || parentTrack->preFaderFreeze) return false;
                        const auto parentInputs = computeFreezeCandidateInputs(
                            unsoloedSnapshot(parent), oldTrack.id,
                            oldBinding.algorithmVersion, oldBinding.seed);
                        return parentInputs.closure.supported &&
                            !referenceSourceInClosure(parent, parentInputs.closure) &&
                            parentInputs.dependencyHash == afterInputs.dependencyHash;
                    });
                if (!sourceFromUnfrozenParent) return false;
            }
        }
        for (const Track& newTrack : after.tracks) {
            if (!newTrack.preFaderFreeze) continue;
            const auto* oldTrack = trackById(before, newTrack.id);
            if (oldTrack != nullptr &&
                sameOptionalFreeze(oldTrack->preFaderFreeze, newTrack.preFaderFreeze)) continue;
            if (!parentHasFreezeState(newTrack.id, newTrack.preFaderFreeze)) return false;
            const auto binding = *newTrack.preFaderFreeze;
            const auto check = checkFreezeBinding(afterContext, newTrack.id, binding);
            if (!check.current || !repository.verifyAsset(binding.contentHash)) return false;
            const auto closure = deriveFreezeDependencyClosure(afterContext, newTrack.id);
            if (!closure.supported || referenceSourceInClosure(after, closure)) return false;
            const auto source = repository.loadRevision(binding.sourceRevision);
            const auto* sourceTrack = trackById(source, newTrack.id);
            if (source.id != after.id || sourceTrack == nullptr || sourceTrack->preFaderFreeze)
                return false;
            const auto sourceInputs = computeFreezeCandidateInputs(
                unsoloedSnapshot(source), newTrack.id, binding.algorithmVersion, binding.seed);
            if (!sourceInputs.closure.supported ||
                sourceInputs.dependencyHash != binding.dependencyHash) return false;
        }

        const auto findClip = [](const Project& project, std::string_view id) -> const Clip* {
            const auto found = std::find_if(project.clips.begin(), project.clips.end(),
                [id](const Clip& clip) { return clip.id == id; });
            return found == project.clips.end() ? nullptr : &*found;
        };
        const auto matchingAsset = [](const Project& left, const Project& right,
                                      std::string_view assetId) {
            if (assetId.empty()) return true;
            const auto locate = [assetId](const Project& project) -> const Asset* {
                const auto found = std::find_if(project.assets.begin(), project.assets.end(),
                    [assetId](const Asset& asset) { return asset.id == assetId; });
                return found == project.assets.end() ? nullptr : &*found;
            };
            const auto* a = locate(left);
            const auto* b = locate(right);
            return a != nullptr && b != nullptr && a->contentHash == b->contentHash &&
                a->mediaType == b->mediaType && a->uri == b->uri &&
                a->sampleRate == b->sampleRate && a->channels == b->channels &&
                a->frames == b->frames;
        };
        const auto sameMaskedSource = [&](const Clip& candidate, const Clip& parentClip,
                                          const Project& parent) {
            return candidate.id == parentClip.id && candidate.trackId == parentClip.trackId &&
                candidate.assetId == parentClip.assetId &&
                candidate.patternId == parentClip.patternId &&
                candidate.timebase == parentClip.timebase &&
                candidate.sourceStartFrame == parentClip.sourceStartFrame &&
                candidate.sourceEndFrame == parentClip.sourceEndFrame &&
                candidate.loop == parentClip.loop && candidate.length == parentClip.length &&
                candidate.sourceOffset == parentClip.sourceOffset &&
                candidate.absoluteDurationFrames == parentClip.absoluteDurationFrames &&
                candidate.playbackMask == parentClip.playbackMask &&
                matchingAsset(after, parent, candidate.assetId);
        };
        for (const Clip& candidateClip : after.clips) {
            const Clip* oldClip = findClip(before, candidateClip.id);
            const bool sourceChanged = oldClip == nullptr ||
                oldClip->trackId != candidateClip.trackId ||
                oldClip->assetId != candidateClip.assetId ||
                oldClip->sourceStartFrame != candidateClip.sourceStartFrame ||
                oldClip->sourceEndFrame != candidateClip.sourceEndFrame ||
                oldClip->loop != candidateClip.loop ||
                oldClip->length != candidateClip.length ||
                oldClip->sourceOffset != candidateClip.sourceOffset ||
                oldClip->absoluteDurationFrames != candidateClip.absoluteDurationFrames;
            const bool oldMasked = oldClip != nullptr && !oldClip->playbackMask.empty();
            const bool newMasked = !candidateClip.playbackMask.empty();
            const bool protectedChange =
                (oldMasked && (!newMasked || oldClip->playbackMask != candidateClip.playbackMask ||
                               sourceChanged)) ||
                (newMasked && (!oldMasked || oldClip == nullptr ||
                               oldClip->playbackMask != candidateClip.playbackMask ||
                               sourceChanged));
            if (!protectedChange) continue;
            const bool fromParent = std::any_of(parents.begin(), parents.end(),
                [&](const Project& parent) {
                    const auto* parentClip = findClip(parent, candidateClip.id);
                    return parentClip != nullptr &&
                        sameMaskedSource(candidateClip, *parentClip, parent);
                });
            if (!fromParent) return false;
        }

        const auto projection = make_non_reference_audio_projection(after);
        const auto inputAssets = load_project_assets(
            std::span<const Asset>(projection.assets), repository.root());
        if (!inputAssets || !inputSamplesFinite(*inputAssets)) return false;
        return true;
    } catch (...) {
        return false;
    }
}


} // namespace divisi
