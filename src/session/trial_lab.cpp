#include <divisi/trial_lab.hpp>

#include <divisi/catalog.hpp>
#include <divisi/mastering.hpp>
#include <divisi/commands.hpp>
#include <divisi/media.hpp>
#include <divisi/timeline_clock.hpp>

#include "assets_internal.hpp"
#include "session_internal.hpp"

#include <nlohmann/json.hpp>
#include <openssl/evp.h>

#include <cerrno>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <stdexcept>
#include <filesystem>
#include <fcntl.h>
#include <limits>
#include <map>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>
#include <sys/stat.h>
#include <unistd.h>

namespace divisi {
namespace {

using Json = nlohmann::json;
constexpr std::uint64_t kMaxTrialFrames = 960'000;
constexpr std::uint64_t kMaxReferenceCandidates = 16;
constexpr std::uint64_t kMaxReferenceSegmentFrames = 12'000'000;
constexpr std::uint64_t kMaxReferenceTotalFrames = 64'000'000;
constexpr std::string_view kRecipeExtension = "trial_faust";

[[nodiscard]] TrialLabError trialError(TrialLabErrorCode code, std::string message) {
    return {code, std::move(message)};
}

void progress(const TrialProgressCallback& callback, TrialProgressPhase phase,
              std::uint64_t completed = 0, std::uint64_t total = 0) noexcept {
    if (!callback) return;
    try { callback(TrialProgress{phase, completed, total}); } catch (...) {}
}

[[nodiscard]] bool stopped(std::stop_token stop) noexcept { return stop.stop_requested(); }

[[nodiscard]] bool validHash(std::string_view value) noexcept {
    if (value.size() != 64U) return false;
    return std::all_of(value.begin(), value.end(), [](unsigned char ch) {
        return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
    });
}

[[nodiscard]] std::string digestBytes(std::span<const unsigned char> bytes) {
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned int length = 0;
    EVP_MD_CTX* context = EVP_MD_CTX_new();
    if (context == nullptr) return {};
    const bool ok = EVP_DigestInit_ex(context, EVP_sha256(), nullptr) == 1 &&
        EVP_DigestUpdate(context, bytes.data(), bytes.size()) == 1 &&
        EVP_DigestFinal_ex(context, digest.data(), &length) == 1;
    EVP_MD_CTX_free(context);
    if (!ok || length != 32U) return {};
    constexpr char hex[] = "0123456789abcdef";
    std::string result(64, '0');
    for (std::size_t i = 0; i < 32U; ++i) {
        result[i * 2U] = hex[digest[i] >> 4U];
        result[i * 2U + 1U] = hex[digest[i] & 0x0fU];
    }
    return result;
}

[[nodiscard]] std::string digestString(std::string_view value) {
    return digestBytes(std::span<const unsigned char>(
        reinterpret_cast<const unsigned char*>(value.data()), value.size()));
}

[[nodiscard]] std::string digestRegularFile(const std::filesystem::path& path) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return {};
    struct stat status{};
    if (::fstat(fd, &status) != 0 || !S_ISREG(status.st_mode)) {
        (void)::close(fd);
        return {};
    }
    EVP_MD_CTX* context = EVP_MD_CTX_new();
    if (context == nullptr) {
        (void)::close(fd);
        return {};
    }
    bool ok = EVP_DigestInit_ex(context, EVP_sha256(), nullptr) == 1;
    std::array<unsigned char, 64U * 1024U> buffer{};
    while (ok) {
        const ssize_t count = ::read(fd, buffer.data(), buffer.size());
        if (count > 0) ok = EVP_DigestUpdate(context, buffer.data(), static_cast<std::size_t>(count)) == 1;
        else if (count == 0) break;
        else if (errno != EINTR) ok = false;
    }
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned int length = 0;
    if (ok) ok = EVP_DigestFinal_ex(context, digest.data(), &length) == 1 && length == 32U;
    EVP_MD_CTX_free(context);
    (void)::close(fd);
    if (!ok) return {};
    constexpr char hex[] = "0123456789abcdef";
    std::string result(64, '0');
    for (std::size_t i = 0; i < 32U; ++i) {
        result[i * 2U] = hex[digest[i] >> 4U];
        result[i * 2U + 1U] = hex[digest[i] & 0x0fU];
    }
    return result;
}

[[nodiscard]] std::expected<std::filesystem::path, TrialLabError> canonicalRoot(
    const std::filesystem::path& root) {
    std::error_code error;
    auto canonical = std::filesystem::canonical(root, error);
    if (error || !std::filesystem::is_directory(canonical, error) || error) {
        return std::unexpected(trialError(TrialLabErrorCode::invalidRequest,
            "trial project root must be an existing directory"));
    }
    return canonical;
}

struct StageGuard {
    std::filesystem::path directory;
    bool released{false};
    ~StageGuard() {
        if (released || directory.empty()) return;
        std::error_code ignored;
        std::filesystem::remove_all(directory, ignored);
    }
};

[[nodiscard]] std::expected<std::filesystem::path, TrialLabError> makeStage(
    const std::filesystem::path& root) {
    std::string pattern = (root / ".divisi-trial-XXXXXX").string();
    std::vector<char> mutablePattern(pattern.begin(), pattern.end());
    mutablePattern.push_back('\0');
    char* created = ::mkdtemp(mutablePattern.data());
    if (created == nullptr) {
        return std::unexpected(trialError(TrialLabErrorCode::artifactFailure,
            "could not create private trial staging directory"));
    }
    return std::filesystem::path(created);
}

[[nodiscard]] bool privateArtifactPath(const std::filesystem::path& root,
                                       const std::filesystem::path& stage,
                                       const std::filesystem::path& artifact) {
    std::error_code error;
    const auto canonicalStage = std::filesystem::canonical(stage, error);
    if (error) return false;
    struct stat directoryStatus{};
    struct stat artifactStatus{};
    if (::lstat(stage.c_str(), &directoryStatus) != 0 || !S_ISDIR(directoryStatus.st_mode) ||
        (directoryStatus.st_mode & 0077) != 0 ||
        ::lstat(artifact.c_str(), &artifactStatus) != 0 || !S_ISREG(artifactStatus.st_mode)) {
        return false;
    }
    return canonicalStage.parent_path() == root && canonicalStage.filename().string().starts_with(".divisi-trial-") &&
           artifact.parent_path() == stage && artifact.filename() == "printed.wav";
}

[[nodiscard]] const Asset* findAssetById(const Project& project, std::string_view id) {
    const auto found = std::find_if(project.assets.begin(), project.assets.end(),
        [id](const Asset& asset) { return asset.id == id; });
    return found == project.assets.end() ? nullptr : &*found;
}

[[nodiscard]] const Track* findTrackById(const Project& project, std::string_view id) {
    const auto found = std::find_if(project.tracks.begin(), project.tracks.end(),
        [id](const Track& track) { return track.id == id; });
    return found == project.tracks.end() ? nullptr : &*found;
}

[[nodiscard]] const Clip* findClipById(const Project& project, std::string_view id) {
    const auto found = std::find_if(project.clips.begin(), project.clips.end(),
        [id](const Clip& clip) { return clip.id == id; });
    return found == project.clips.end() ? nullptr : &*found;
}

struct ClipAudioSelection {
    const Clip* clip{};
    const Track* track{};
    const Asset* asset{};
    std::uint64_t frameCount{};
};

[[nodiscard]] std::expected<ClipAudioSelection, TrialLabError> selectAudioClip(
    const Project& project, std::string_view clipId,
    std::optional<TrackKind> requiredTrackKind = std::nullopt,
    bool allowClipGain = false) {
    const Clip* clip = findClipById(project, clipId);
    if (clip == nullptr) {
        return std::unexpected(trialError(TrialLabErrorCode::unsupportedSelection,
            "selected audio clip does not exist in the pinned project"));
    }
    const Track* track = findTrackById(project, clip->trackId);
    if (track == nullptr || (track->kind != TrackKind::audio && track->kind != TrackKind::reference) ||
        (requiredTrackKind && track->kind != *requiredTrackKind)) {
        return std::unexpected(trialError(TrialLabErrorCode::unsupportedSelection,
            "selected clip must belong to the required audio/reference track"));
    }
    if (clip->assetId.empty() || !clip->patternId.empty() || clip->loop || clip->transpose != 0 ||
        !std::isfinite(clip->gain) || clip->gain < 0.0 || clip->gain > 64.0 ||
        (!allowClipGain && clip->gain != 1.0) ||
        !clip->playbackMask.empty() || clip->sourceOffset != MusicalTime{}) {
        return std::unexpected(trialError(TrialLabErrorCode::unsupportedSelection,
            "selected clip has an unsupported loop, gain, offset, transpose, or playback mask"));
    }
    const Asset* asset = findAssetById(project, clip->assetId);
    if (asset == nullptr || !validHash(asset->contentHash) ||
        asset->uri != "assets/" + asset->contentHash || asset->frames == 0 ||
        asset->sampleRate == 0 || asset->channels == 0 || asset->channels > 2 ||
        clip->sourceStartFrame >= clip->sourceEndFrame || clip->sourceEndFrame > asset->frames) {
        return std::unexpected(trialError(TrialLabErrorCode::missingAsset,
            "selected clip asset or its source-frame provenance is invalid"));
    }
    if (project.sampleRate == 0 || asset->sampleRate != project.sampleRate) {
        return std::unexpected(trialError(TrialLabErrorCode::unsupportedSelection,
            "selected clip sample rate differs from the project rate; implicit resampling is disabled"));
    }
    try {
        std::uint64_t durationFrames = 0;
        if (clip->timebase == ClipTimebase::musical) {
            const TimelineClock clock(project, project.sampleRate);
            const std::uint64_t startFrame = clock.frame_at(clip->start);
            const std::uint64_t endFrame = clock.frame_at(clip->start + clip->length);
            if (endFrame <= startFrame) {
                return std::unexpected(trialError(TrialLabErrorCode::unsupportedSelection,
                    "selected musical clip maps to a zero or reversed frame interval"));
            }
            durationFrames = endFrame - startFrame;
        } else if (clip->timebase == ClipTimebase::absolute) {
            if (clip->absoluteDurationFrames == 0 ||
                clip->absoluteDurationFrames > std::numeric_limits<std::uint64_t>::max() -
                                                   clip->absoluteFrameAnchor) {
                return std::unexpected(trialError(TrialLabErrorCode::unsupportedSelection,
                    "selected absolute clip has an invalid frame anchor or duration"));
            }
            // Absolute clips are anchored in project frames. Their cached QN
            // start/length may legitimately become stale after a tempo edit.
            durationFrames = clip->absoluteDurationFrames;
        } else {
            return std::unexpected(trialError(TrialLabErrorCode::unsupportedSelection,
                "selected clip has an unsupported timebase"));
        }
        if (clip->sourceEndFrame - clip->sourceStartFrame != durationFrames) {
            return std::unexpected(trialError(TrialLabErrorCode::unsupportedSelection,
                "clip source frame span does not exactly match its project-time duration"));
        }
        return ClipAudioSelection{clip, track, asset, durationFrames};
    } catch (const std::exception& error) {
        return std::unexpected(trialError(TrialLabErrorCode::unsupportedSelection,
            std::string("selected clip time mapping is invalid: ") + error.what()));
    }
}

[[nodiscard]] std::expected<std::vector<Asset>, TrialLabError> selectedAssets(
    std::span<const ClipAudioSelection> selections) {
    std::vector<Asset> result;
    std::set<std::string, std::less<>> seen;
    result.reserve(selections.size());
    for (const auto& selection : selections) {
        if (selection.asset == nullptr) {
            return std::unexpected(trialError(TrialLabErrorCode::missingAsset,
                "selected asset metadata is unavailable"));
        }
        if (seen.insert(selection.asset->id).second) result.push_back(*selection.asset);
    }
    return result;
}

[[nodiscard]] bool finiteSamples(std::span<const Stereo> samples) noexcept {
    return std::all_of(samples.begin(), samples.end(), [](const Stereo& sample) {
        return std::isfinite(sample.l) && std::isfinite(sample.r);
    });
}

[[nodiscard]] std::string dependencyHash(const Project& project,
                                         const ClipAudioSelection& selection,
                                         std::string_view sourceHash,
                                         std::string_view faustVersion,
                                         std::string_view cxxVersion,
                                         std::string_view bubblewrapVersion,
                                         std::string_view serializedPreset) {
    const Json binding{
        {"project_id", project.id}, {"source_revision", project.revisionId},
        {"track_id", selection.track->id}, {"clip_id", selection.clip->id},
        {"asset_id", selection.asset->id}, {"asset_hash", selection.asset->contentHash},
        {"asset_sample_rate", selection.asset->sampleRate},
        {"source_start_frame", selection.clip->sourceStartFrame},
        {"source_end_frame", selection.clip->sourceEndFrame},
        {"frame_count", selection.frameCount}, {"project_rate", project.sampleRate},
        {"source_hash", sourceHash}, {"faust_version", faustVersion},
        {"cxx_version", cxxVersion}, {"bubblewrap_version", bubblewrapVersion},
        {"preset", serializedPreset},
    };
    return digestString(binding.dump());
}

[[nodiscard]] bool sameParameters(std::span<const FaustParameterDescription> a,
                                  std::span<const FaustParameterDescription> b) noexcept {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (a[i].id != b[i].id || a[i].defaultValue != b[i].defaultValue ||
            a[i].minimum != b[i].minimum || a[i].maximum != b[i].maximum ||
            a[i].step != b[i].step || a[i].value != b[i].value) return false;
    }
    return true;
}

[[nodiscard]] bool matchingAudio(std::span<const FaustStereoSample> a,
                                 std::span<const FaustStereoSample> b) noexcept {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        const auto close = [](float left, float right) {
            return std::isfinite(left) && std::isfinite(right) &&
                std::abs(static_cast<double>(left) - static_cast<double>(right)) <=
                    1e-6 * std::max({1.0, std::abs(static_cast<double>(left)),
                                     std::abs(static_cast<double>(right))});
        };
        if (!close(a[i].left, b[i].left) || !close(a[i].right, b[i].right) ||
            std::abs(a[i].left) > 1.0e6F || std::abs(a[i].right) > 1.0e6F) return false;
    }
    return true;
}

[[nodiscard]] TrialLabError mapFaustError(const FaustLabResult& result) {
    const auto code = result.status == FaustLabStatus::cancelled
        ? TrialLabErrorCode::cancelled
        : (result.status == FaustLabStatus::resourceLimit ||
           result.status == FaustLabStatus::cpuBudgetExceeded ||
           result.status == FaustLabStatus::timedOut)
            ? TrialLabErrorCode::resourceLimit : TrialLabErrorCode::faustFailure;
    return trialError(code, result.message.empty() ? "Faust offline test failed" : result.message);
}

[[nodiscard]] bool isTrialBranch(std::string_view branch) noexcept {
    return !branch.empty() && branch != "main";
}

[[nodiscard]] bool repositoryHasBranch(const Repository& repository, std::string_view name) {
    const auto branches = repository.branches();
    return std::any_of(branches.begin(), branches.end(), [name](const BranchInfo& branch) {
        return branch.name == name;
    });
}

[[nodiscard]] SessionResult sessionFailure(std::string code, std::string message,
                                           std::string_view branch = {},
                                           std::string_view revision = {}) {
    SessionResult result;
    result.code = std::move(code);
    result.message = std::move(message);
    result.branch = std::string(branch);
    result.revisionId = std::string(revision);
    return result;
}

[[nodiscard]] bool samePlaybackMasks(std::span<const ClipPlaybackMask> a,
                                    std::span<const ClipPlaybackMask> b) noexcept {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (a[i].schemaVersion != b[i].schemaVersion || a[i].takeId != b[i].takeId ||
            a[i].sampleRate != b[i].sampleRate || a[i].anchorFrame != b[i].anchorFrame ||
            a[i].anchorSeconds != b[i].anchorSeconds || a[i].windows != b[i].windows) return false;
    }
    return true;
}

[[nodiscard]] bool sameSelection(const ClipAudioSelection& now,
                                 const ClipAudioSelection& prepared) noexcept {
    return now.clip && prepared.clip && now.track && prepared.track && now.asset && prepared.asset &&
        now.clip->id == prepared.clip->id && now.clip->trackId == prepared.clip->trackId &&
        now.clip->assetId == prepared.clip->assetId &&
        now.clip->sourceStartFrame == prepared.clip->sourceStartFrame &&
        now.clip->sourceEndFrame == prepared.clip->sourceEndFrame &&
        now.clip->timebase == prepared.clip->timebase &&
        now.clip->start == prepared.clip->start && now.clip->length == prepared.clip->length &&
        now.clip->absoluteFrameAnchor == prepared.clip->absoluteFrameAnchor &&
        now.clip->absoluteDurationFrames == prepared.clip->absoluteDurationFrames &&
        now.clip->loop == prepared.clip->loop && now.clip->transpose == prepared.clip->transpose &&
        now.clip->gain == prepared.clip->gain && now.clip->sourceOffset == prepared.clip->sourceOffset &&
        samePlaybackMasks(now.clip->playbackMask, prepared.clip->playbackMask) &&
        now.track->id == prepared.track->id && now.track->kind == prepared.track->kind &&
        now.asset->id == prepared.asset->id && now.asset->contentHash == prepared.asset->contentHash &&
        now.asset->sampleRate == prepared.asset->sampleRate && now.asset->frames == prepared.asset->frames &&
        now.frameCount == prepared.frameCount;
}

struct ClipPin {
    Clip clip;
    Track track;
    Asset asset;
    std::uint64_t frameCount{};
    std::string trackId;
    std::string assetId;
    std::string assetHash;
};

[[nodiscard]] ClipPin pinSelection(const ClipAudioSelection& selection) {
    return ClipPin{*selection.clip, *selection.track, *selection.asset, selection.frameCount,
                   selection.track->id, selection.asset->id, selection.asset->contentHash};
}

[[nodiscard]] ClipAudioSelection pinnedSelection(const ClipPin& pin) noexcept {
    return ClipAudioSelection{&pin.clip, &pin.track, &pin.asset, pin.frameCount};
}

[[nodiscard]] std::expected<ClipAudioSelection, TrialLabError> revalidatePin(
    const Project& project, const ClipPin& pin, std::optional<TrackKind> requiredKind = {}) {
    auto selection = selectAudioClip(project, pin.clip.id, requiredKind, true);
    const auto prepared = pinnedSelection(pin);
    if (!selection) return std::unexpected(selection.error());
    if (!sameSelection(*selection, prepared) || selection->track->id != pin.trackId ||
        selection->asset->id != pin.assetId || selection->asset->contentHash != pin.assetHash) {
        return std::unexpected(trialError(TrialLabErrorCode::staleSnapshot,
            "selected clip or its managed source provenance changed"));
    }
    return *selection;
}

[[nodiscard]] Json makeRecipeJson(const FaustTrialReport& report,
                                  const FaustTrialRecipe& recipe) {
    const Json dependencies{
        {"faust_compiler", recipe.dependencies.faustCompiler},
        {"cxx_compiler", recipe.dependencies.cxxCompiler},
        {"bubblewrap", recipe.dependencies.bubblewrap},
        {"user_namespaces", recipe.dependencies.userNamespaces},
    };
    return Json{
        {"schema_version", recipe.schemaVersion}, {"branch", recipe.branch},
        {"source_revision", recipe.sourceRevision}, {"source", recipe.source},
        {"source_sha256", recipe.sourceSha256}, {"dependency_hash", recipe.dependencyHash},
        {"faust_version", recipe.faustVersion}, {"cxx_version", recipe.cxxVersion},
        {"bubblewrap_version", recipe.bubblewrapVersion},
        {"dependencies", dependencies}, {"preset", serializeFaustLabPreset(recipe.preset)},
        {"state_roundtrip_verified", recipe.stateRoundTripVerified},
        {"original_asset_id", recipe.originalAssetId},
        {"frozen_asset_sha256", recipe.frozenAssetSha256},
        {"sample_rate", report.sampleRate}, {"frames", report.frames},
    };
}

[[nodiscard]] bool parameterEqual(const FaustLabPreset& a, const FaustLabPreset& b) noexcept {
    if (a.formatVersion != b.formatVersion || a.sourceSha256 != b.sourceSha256 ||
        a.parameters.size() != b.parameters.size()) return false;
    for (std::size_t i = 0; i < a.parameters.size(); ++i) {
        if (a.parameters[i].id != b.parameters[i].id || a.parameters[i].value != b.parameters[i].value) return false;
    }
    return true;
}
[[nodiscard]] bool canonicalPresetMatches(const FaustLabPreset& requested,
                                         const FaustLabPreset& observed) noexcept {
    if (requested.formatVersion != observed.formatVersion ||
        requested.sourceSha256 != observed.sourceSha256 ||
        requested.parameters.size() != observed.parameters.size()) return false;
    std::set<std::string, std::less<>> seen;
    for (const auto& value : requested.parameters) {
        if (!seen.insert(value.id).second) return false;
        const auto actual = std::find_if(observed.parameters.begin(), observed.parameters.end(),
            [&](const FaustParameterValue& item) { return item.id == value.id; });
        const auto canonical = canonicalFaustLabValue(value.value);
        if (actual == observed.parameters.end() || !canonical || *canonical != actual->value) return false;
    }
    return true;
}

[[nodiscard]] bool canonicalControlsMatch(std::span<const FaustParameterValue> requested,
                                          const FaustLabPreset& observed) noexcept {
    std::set<std::string, std::less<>> seen;
    for (const auto& value : requested) {
        if (!seen.insert(value.id).second) return false;
        const auto actual = std::find_if(observed.parameters.begin(), observed.parameters.end(),
            [&](const FaustParameterValue& item) { return item.id == value.id; });
        const auto canonical = canonicalFaustLabValue(value.value);
        if (actual == observed.parameters.end() || !canonical || *canonical != actual->value) return false;
    }
    return true;
}


[[nodiscard]] std::string faustReportSeal(const FaustTrialReport& report) {
    try {
        Json parameters = Json::array();
        for (const auto& parameter : report.parameters) {
            parameters.push_back({{"id", parameter.id}, {"default", parameter.defaultValue},
                {"minimum", parameter.minimum}, {"maximum", parameter.maximum},
                {"step", parameter.step}, {"value", parameter.value}});
        }
        const Json dependencies{
            {"faust", report.dependencies.faustCompiler}, {"cxx", report.dependencies.cxxCompiler},
            {"bwrap", report.dependencies.bubblewrap}, {"userns", report.dependencies.userNamespaces},
        };
        return digestString(Json{
            {"branch", report.branch}, {"head", report.expectedHead},
            {"track", report.trackId}, {"clip", report.clipId},
            {"source", report.sourceSha256}, {"dependencies", report.dependencyHash},
            {"faust_version", report.faustVersion}, {"cxx_version", report.cxxVersion},
            {"bubblewrap_version", report.bubblewrapVersion},
            {"sample_rate", report.sampleRate}, {"frames", report.frames},
            {"lab_dependencies", dependencies}, {"roundtrip", report.stateRoundTripVerified},
            {"parameters", std::move(parameters)},
            {"preset", serializeFaustLabPreset(report.preset)},
        }.dump());
    } catch (...) { return {}; }
}

[[nodiscard]] std::string referenceReportSeal(const ReferenceTrialReport& report) {
    try {
        Json ranked = Json::array();
        for (const auto& match : report.search.rankedCandidates) {
            Json alignment = nullptr;
            if (match.alignment) {
                alignment = Json{{"reference_start", match.alignment->referenceStartFrame},
                    {"candidate_start", match.alignment->candidateStartFrame},
                    {"overlap", match.alignment->overlapFrames},
                    {"candidate_minus_reference", match.alignment->candidateMinusReferenceFrames},
                    {"downbeat_anchored", match.alignment->downbeatAnchored}};
            }
            Json uncertainty = Json::array();
            for (const auto value : match.uncertainty) uncertainty.push_back(static_cast<unsigned>(value));
            Json bands = Json::array();
            for (const auto& band : match.timbreProposal.bands) {
                bands.push_back({{"center_hz", band.centerHz}, {"q", band.q},
                    {"gain_db", band.gainDb}, {"reference_power", band.referenceRelativePower},
                    {"candidate_power", band.candidateRelativePower}});
            }
            ranked.push_back({{"candidate", match.candidateId}, {"score", match.score},
                {"confidence", match.confidence},
                {"frequency", match.components.frequencyEnvelope},
                {"brightness", match.components.temporalBrightness},
                {"pulse", match.components.pulseShape}, {"transients", match.components.transients},
                {"stereo", match.components.stereoSpread}, {"alignment", std::move(alignment)},
                {"uncertainty", std::move(uncertainty)},
                {"usable", match.usableForTimbreProposal},
                {"proposal_only", match.timbreProposal.proposalOnly},
                {"automatically_applied", match.timbreProposal.automaticallyApplied},
                {"bands", std::move(bands)}});
        }
        return digestString(Json{
            {"branch", report.branch}, {"head", report.expectedHead},
            {"reference_clip", report.referenceClipId},
            {"candidate_clips", report.candidateClipIds},
            {"algorithm_version", report.search.algorithmVersion},
            {"reference_id", report.search.referenceId},
            {"sample_rate", report.search.sampleRate},
            {"feature_hop", report.search.featureHopFrames},
            {"ranked", std::move(ranked)},
        }.dump());
    } catch (...) { return {}; }
}

[[nodiscard]] std::string referenceSelectionHash(const Project& project,
                                                  std::span<const ClipPin> pins) {
    Json selections = Json::array();
    for (const auto& pin : pins) {
        selections.push_back({{"clip_id", pin.clip.id}, {"track_id", pin.trackId},
            {"asset_id", pin.assetId}, {"asset_hash", pin.assetHash},
            {"source_start_frame", pin.clip.sourceStartFrame},
            {"source_end_frame", pin.clip.sourceEndFrame}, {"frame_count", pin.frameCount}});
    }
    return digestString(Json{{"project_id", project.id}, {"revision", project.revisionId},
                             {"selections", std::move(selections)}}.dump());
}

} // namespace

struct PreparedFaustTrial::Impl {
    FaustTrialReport report;
    std::string reportSeal;
    std::filesystem::path root;
    std::filesystem::path stageDirectory;
    std::filesystem::path artifactPath;
    std::string artifactHash;
    std::string projectId;
    std::string originalAssetId;
    std::string source;
    ClipPin pin;
    std::vector<FaustStereoSample> preview;
    ~Impl() {
        if (stageDirectory.empty()) return;
        std::error_code ignored;
        std::filesystem::remove_all(stageDirectory, ignored);
    }
};

struct PreparedReferenceTrial::Impl {
    ReferenceTrialReport report;
    std::string reportSeal;
    std::string projectId;
    std::string selectionHash;
    std::vector<ClipPin> pins;
};

PreparedFaustTrial::PreparedFaustTrial(std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}
PreparedFaustTrial::~PreparedFaustTrial() = default;
PreparedFaustTrial::PreparedFaustTrial(PreparedFaustTrial&&) noexcept = default;
PreparedFaustTrial& PreparedFaustTrial::operator=(PreparedFaustTrial&&) noexcept = default;
PreparedFaustTrial::operator bool() const noexcept { return static_cast<bool>(impl_); }
const FaustTrialReport& PreparedFaustTrial::report() const noexcept {
    static const FaustTrialReport empty;
    return impl_ ? impl_->report : empty;
}
std::span<const FaustStereoSample> PreparedFaustTrial::preview() const noexcept {
    return impl_ ? std::span<const FaustStereoSample>(impl_->preview) : std::span<const FaustStereoSample>{};
}

PreparedReferenceTrial::PreparedReferenceTrial(std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}
PreparedReferenceTrial::~PreparedReferenceTrial() = default;
PreparedReferenceTrial::PreparedReferenceTrial(PreparedReferenceTrial&&) noexcept = default;
PreparedReferenceTrial& PreparedReferenceTrial::operator=(PreparedReferenceTrial&&) noexcept = default;
PreparedReferenceTrial::operator bool() const noexcept { return static_cast<bool>(impl_); }
const ReferenceTrialReport& PreparedReferenceTrial::report() const noexcept {
    static const ReferenceTrialReport empty;
    return impl_ ? impl_->report : empty;
}

std::expected<PreparedFaustTrial, TrialLabError> prepare_faust_trial(
    const Project& snapshot, const std::filesystem::path& projectRoot,
    const FaustTrialRequest& request, std::stop_token stop,
    TrialProgressCallback progressCallback) {
    try {
        progress(progressCallback, TrialProgressPhase::validatingSelection);
        if (stopped(stop)) {
            return std::unexpected(trialError(TrialLabErrorCode::cancelled,
                "Faust trial was cancelled before preparation"));
        }
        if (!isTrialBranch(request.branch) || request.expectedHead.empty() ||
            snapshot.id.empty() || snapshot.revisionId != request.expectedHead ||
            request.trackId.empty() || request.clipId.empty() || !request.explicitlyAuthorized) {
            return std::unexpected(trialError(
                !request.explicitlyAuthorized ? TrialLabErrorCode::notAuthorized
                                               : TrialLabErrorCode::invalidRequest,
                "Faust trial requires explicit local authorization and an exact non-main branch head"));
        }
        const auto selected = selectAudioClip(snapshot, request.clipId, TrackKind::audio);
        if (!selected) return std::unexpected(selected.error());
        if (selected->track->id != request.trackId || selected->frameCount > kMaxTrialFrames ||
            selected->frameCount > request.limits.maxFrames) {
            return std::unexpected(trialError(TrialLabErrorCode::unsupportedSelection,
                "Faust accepts only the selected track's finite clip within its bounded frame limit"));
        }
        if (request.source.empty() || request.source.size() > request.limits.maxSourceBytes ||
            request.limits.maxSourceBytes > 4096U || request.limits.maxFrames == 0 ||
            request.limits.wallTime.count() <= 0 || request.limits.cpuBudget.count() <= 0) {
            return std::unexpected(trialError(TrialLabErrorCode::resourceLimit,
                "Faust source or worker limits are empty, invalid, or exceed the bounded runner"));
        }
        const auto root = canonicalRoot(projectRoot);
        if (!root) return std::unexpected(root.error());
        if (stopped(stop)) {
            return std::unexpected(trialError(TrialLabErrorCode::cancelled,
                "Faust trial was cancelled before loading the selected asset"));
        }
        progress(progressCallback, TrialProgressPhase::loadingAudio, 0, 1);
        const auto assets = selectedAssets(std::span<const ClipAudioSelection>(&*selected, 1));
        if (!assets) return std::unexpected(assets.error());
        AssetLoadOptions loadOptions;
        loadOptions.maxFramesPerAsset = kMaxTrialFrames;
        loadOptions.maxTotalFrames = kMaxTrialFrames;
        const auto decoded = load_project_assets(*assets, *root, loadOptions);
        if (!decoded) {
            return std::unexpected(trialError(TrialLabErrorCode::missingAsset,
                "selected managed audio could not be verified or decoded: " + decoded.error().message));
        }
        const auto pcm = decoded->find(selected->asset->id);
        if (pcm == decoded->end() || pcm->second.sampleRate != snapshot.sampleRate ||
            selected->clip->sourceEndFrame > pcm->second.samples.size() ||
            !finiteSamples(pcm->second.samples)) {
            return std::unexpected(trialError(TrialLabErrorCode::missingAsset,
                "selected managed PCM metadata or samples do not match the project snapshot"));
        }
        std::vector<FaustStereoSample> input;
        input.reserve(static_cast<std::size_t>(selected->frameCount));
        for (std::uint64_t frame = selected->clip->sourceStartFrame;
             frame < selected->clip->sourceEndFrame; ++frame) {
            const Stereo sample = pcm->second.samples[static_cast<std::size_t>(frame)];
            input.push_back({sample.l, sample.r});
        }
        if (input.empty() || stopped(stop)) {
            return std::unexpected(trialError(input.empty() ? TrialLabErrorCode::unsupportedSelection
                                                            : TrialLabErrorCode::cancelled,
                input.empty() ? "selected clip contains no frames"
                              : "Faust trial was cancelled before offline execution"));
        }
        progress(progressCallback, TrialProgressPhase::runningFaust, 0, 1);
        FaustLabRequest labRequest;
        labRequest.source = std::string_view(request.source);
        labRequest.input = std::span<const FaustStereoSample>(input);
        labRequest.sampleRate = snapshot.sampleRate;
        labRequest.explicitlyAuthorized = request.explicitlyAuthorized;
        labRequest.controls = request.controls;
        labRequest.preset = request.preset;
        labRequest.limits = request.limits;
        const FaustLabResult tested = runFaustLab(labRequest, stop);
        if (!tested.ok()) return std::unexpected(mapFaustError(tested));
        if (!tested.preset || tested.sourceSha256.empty() || tested.faustVersion.empty() ||
            tested.cxxVersion.empty() || tested.bubblewrapVersion.empty() ||
            tested.output.size() != input.size() || tested.parameters.empty()) {
            return std::unexpected(trialError(TrialLabErrorCode::faustFailure,
                "Faust worker returned incomplete source, state, parameters, or audio"));
        }
        progress(progressCallback, TrialProgressPhase::verifyingStateRoundTrip, 0, 1);
        std::string serializedPreset;
        try { serializedPreset = serializeFaustLabPreset(*tested.preset); }
        catch (const std::exception& error) {
            return std::unexpected(trialError(TrialLabErrorCode::faustFailure,
                std::string("Faust worker preset is not serializable: ") + error.what()));
        }
        const auto roundTripPreset = deserializeFaustLabPreset(serializedPreset);
        if (!roundTripPreset || serializeFaustLabPreset(*roundTripPreset) != serializedPreset ||
            !parameterEqual(*tested.preset, *roundTripPreset) ||
            roundTripPreset->sourceSha256 != tested.sourceSha256) {
            return std::unexpected(trialError(TrialLabErrorCode::faustFailure,
                "Faust preset failed canonical data-only round-trip validation"));
        }
        if (request.preset && !canonicalPresetMatches(*request.preset, *tested.preset)) {
            return std::unexpected(trialError(TrialLabErrorCode::faustFailure,
                "requested source-bound Faust preset does not match the canonical worker state"));
        }
        if (!request.preset && !canonicalControlsMatch(request.controls, *tested.preset)) {
            return std::unexpected(trialError(TrialLabErrorCode::faustFailure,
                "requested Faust controls do not match the canonical worker state"));
        }
        FaustLabRequest replayRequest;
        replayRequest.source = std::string_view(request.source);
        replayRequest.input = std::span<const FaustStereoSample>(input);
        replayRequest.sampleRate = snapshot.sampleRate;
        replayRequest.explicitlyAuthorized = true;
        replayRequest.preset = *roundTripPreset;
        replayRequest.limits = request.limits;
        const FaustLabResult replayed = runFaustLab(replayRequest, stop);
        if (!replayed.ok()) return std::unexpected(mapFaustError(replayed));
        if (replayed.sourceSha256 != tested.sourceSha256 ||
            replayed.faustVersion != tested.faustVersion ||
            replayed.cxxVersion != tested.cxxVersion ||
            replayed.bubblewrapVersion != tested.bubblewrapVersion || !replayed.preset ||
            !parameterEqual(*replayed.preset, *roundTripPreset) ||
            !sameParameters(tested.parameters, replayed.parameters) ||
            !matchingAudio(tested.output, replayed.output)) {
            return std::unexpected(trialError(TrialLabErrorCode::faustFailure,
                "matching source and serialized preset did not reproduce the tested state and output"));
        }
        const FaustLabDependencyStatus dependencies = inspectFaustLabDependencies();
        if (!dependencies.ready()) {
            return std::unexpected(trialError(TrialLabErrorCode::faustFailure,
                "Faust worker dependencies changed during the offline trial"));
        }
        if (stopped(stop)) {
            return std::unexpected(trialError(TrialLabErrorCode::cancelled,
                "Faust trial was cancelled after worker verification"));
        }
        const std::string dependency = dependencyHash(snapshot, *selected,
            tested.sourceSha256, tested.faustVersion, tested.cxxVersion,
            tested.bubblewrapVersion, serializedPreset);
        if (!validHash(dependency)) {
            return std::unexpected(trialError(TrialLabErrorCode::artifactFailure,
                "could not bind the verified trial to its source dependencies"));
        }

        const auto stageDirectory = makeStage(*root);
        if (!stageDirectory) return std::unexpected(stageDirectory.error());
        StageGuard stageGuard{*stageDirectory};
        const auto artifactPath = *stageDirectory / "printed.wav";
        auto writerResult = WavWriter::open(artifactPath, WavOptions{
            .sampleRate = snapshot.sampleRate,
            .encoding = WavEncoding::float32,
            .maxFrames = tested.output.size(),
            .overwrite = false,
        });
        if (!writerResult) {
            return std::unexpected(trialError(TrialLabErrorCode::artifactFailure,
                "could not create private bounded printed PCM: " + writerResult.error().message));
        }
        WavWriter writer = std::move(*writerResult);
        std::vector<Stereo> output;
        output.reserve(replayed.output.size());
        for (const auto& sample : replayed.output) output.push_back({sample.left, sample.right});
        constexpr std::size_t kWriteBlockFrames = 4096;
        for (std::size_t offset = 0; offset < output.size(); offset += kWriteBlockFrames) {
            if (stopped(stop)) {
                return std::unexpected(trialError(TrialLabErrorCode::cancelled,
                    "Faust trial was cancelled while staging verified PCM"));
            }
            const std::size_t count = std::min(kWriteBlockFrames, output.size() - offset);
            const auto writeResult = writer.write(
                std::span<const Stereo>(output).subspan(offset, count));
            if (!writeResult) {
                return std::unexpected(trialError(TrialLabErrorCode::artifactFailure,
                    "could not write verified Faust output: " + writeResult.error().message));
            }
        }
        const auto closeResult = writer.close();
        if (!closeResult) {
            return std::unexpected(trialError(TrialLabErrorCode::artifactFailure,
                "could not finalize verified Faust output: " + closeResult.error().message));
        }
        const std::string artifactHash = digestRegularFile(artifactPath);
        if (!validHash(artifactHash) || !privateArtifactPath(*root, *stageDirectory, artifactPath)) {
            return std::unexpected(trialError(TrialLabErrorCode::artifactFailure,
                "private Faust print failed path or content verification"));
        }
        auto prepared = std::make_unique<PreparedFaustTrial::Impl>();
        prepared->report.branch = request.branch;
        prepared->report.expectedHead = request.expectedHead;
        prepared->report.trackId = request.trackId;
        prepared->report.clipId = request.clipId;
        prepared->report.sourceSha256 = tested.sourceSha256;
        prepared->report.dependencyHash = dependency;
        prepared->report.faustVersion = tested.faustVersion;
        prepared->report.cxxVersion = tested.cxxVersion;
        prepared->report.bubblewrapVersion = tested.bubblewrapVersion;
        prepared->report.sampleRate = snapshot.sampleRate;
        prepared->report.frames = tested.output.size();
        prepared->report.dependencies = dependencies;
        prepared->report.stateRoundTripVerified = true;
        prepared->report.parameters = tested.parameters;
        prepared->report.preset = *roundTripPreset;
        prepared->root = *root;
        prepared->stageDirectory = *stageDirectory;
        prepared->artifactPath = artifactPath;
        prepared->artifactHash = artifactHash;
        prepared->projectId = snapshot.id;
        prepared->originalAssetId = selected->asset->id;
        prepared->source = request.source;
        prepared->pin = pinSelection(*selected);
        prepared->reportSeal = faustReportSeal(prepared->report);
        if (prepared->reportSeal.empty()) {
            return std::unexpected(trialError(TrialLabErrorCode::artifactFailure,
                "could not seal the verified Faust report"));
        }
        prepared->preview = replayed.output;
        if (stopped(stop)) {
            return std::unexpected(trialError(TrialLabErrorCode::cancelled,
                "Faust trial was cancelled before publishing the prepared result"));
        }
        progress(progressCallback, TrialProgressPhase::complete, 1, 1);
        stageGuard.released = true;
        return PreparedFaustTrial(std::move(prepared));
    } catch (const std::exception& error) {
        return std::unexpected(trialError(TrialLabErrorCode::artifactFailure,
            std::string("Faust trial preparation failed: ") + error.what()));
    } catch (...) {
        return std::unexpected(trialError(TrialLabErrorCode::artifactFailure,
            "Faust trial preparation failed with an unknown error"));
    }
}

std::expected<PreparedReferenceTrial, TrialLabError> prepare_reference_trial(
    const Project& snapshot, const std::filesystem::path& projectRoot,
    const ReferenceTrialRequest& request, std::stop_token stop,
    TrialProgressCallback progressCallback) {
    try {
        progress(progressCallback, TrialProgressPhase::validatingSelection);
        if (stopped(stop)) {
            return std::unexpected(trialError(TrialLabErrorCode::cancelled,
                "reference analysis was cancelled before selection validation"));
        }
        if (!isTrialBranch(request.branch) || request.expectedHead.empty() ||
            snapshot.id.empty() || snapshot.revisionId != request.expectedHead ||
            request.referenceClipId.empty() || request.candidateClipIds.empty() ||
            request.candidateClipIds.size() > kMaxReferenceCandidates ||
            request.options.maxCandidates == 0 || request.options.maxFramesPerSegment == 0 ||
            request.options.maxTotalFrames == 0) {
            return std::unexpected(trialError(TrialLabErrorCode::invalidRequest,
                "reference analysis requires an exact non-main snapshot and explicit bounded clip IDs"));
        }
        for (const auto& [candidateId, alignment] : request.candidateAlignments) {
            (void)alignment;
            if (std::find(request.candidateClipIds.begin(), request.candidateClipIds.end(),
                          candidateId) == request.candidateClipIds.end()) {
                return std::unexpected(trialError(TrialLabErrorCode::invalidRequest,
                    "candidate alignment controls may only target explicitly selected candidates"));
            }
        }
        const auto reference = selectAudioClip(snapshot, request.referenceClipId,
                                               TrackKind::reference, true);
        if (!reference) return std::unexpected(reference.error());
        std::vector<ClipAudioSelection> selections;
        selections.reserve(request.candidateClipIds.size() + 1U);
        selections.push_back(*reference);
        std::set<std::string, std::less<>> uniqueIds{request.referenceClipId};
        std::uint64_t totalFrames = reference->frameCount;
        if (reference->frameCount > std::min(request.options.maxFramesPerSegment,
                                             kMaxReferenceSegmentFrames) ||
            totalFrames > std::min(request.options.maxTotalFrames, kMaxReferenceTotalFrames)) {
            return std::unexpected(trialError(TrialLabErrorCode::resourceLimit,
                "selected reference clip exceeds the bounded analysis frame budget"));
        }
        for (const std::string& candidateId : request.candidateClipIds) {
            if (candidateId.empty() || !uniqueIds.insert(candidateId).second) {
                return std::unexpected(trialError(TrialLabErrorCode::invalidRequest,
                    "reference and candidate clip IDs must be non-empty and unique"));
            }
            const auto candidate = selectAudioClip(snapshot, candidateId, TrackKind::audio, true);
            if (!candidate) return std::unexpected(candidate.error());
            const auto segmentLimit = std::min(request.options.maxFramesPerSegment,
                                               kMaxReferenceSegmentFrames);
            const auto totalLimit = std::min(request.options.maxTotalFrames,
                                             kMaxReferenceTotalFrames);
            if (candidate->frameCount > segmentLimit || candidate->frameCount > totalLimit - totalFrames) {
                return std::unexpected(trialError(TrialLabErrorCode::resourceLimit,
                    "explicit reference/candidate selections exceed the bounded analysis frame budget"));
            }
            totalFrames += candidate->frameCount;
            selections.push_back(*candidate);
        }
        const auto root = canonicalRoot(projectRoot);
        if (!root) return std::unexpected(root.error());
        if (stopped(stop)) {
            return std::unexpected(trialError(TrialLabErrorCode::cancelled,
                "reference analysis was cancelled before managed audio loading"));
        }
        progress(progressCallback, TrialProgressPhase::loadingAudio, 0, selections.size());
        const auto assets = selectedAssets(selections);
        if (!assets) return std::unexpected(assets.error());
        AssetLoadOptions loadOptions;
        loadOptions.maxFramesPerAsset = kMaxReferenceSegmentFrames;
        loadOptions.maxTotalFrames = kMaxReferenceTotalFrames;
        const auto decoded = load_project_assets(*assets, *root, loadOptions);
        if (!decoded) {
            return std::unexpected(trialError(TrialLabErrorCode::missingAsset,
                "selected managed reference/candidate audio failed provenance or decode checks: " +
                    decoded.error().message));
        }
        std::vector<analysis::ReferenceSegment> segments;
        segments.reserve(selections.size());
        std::vector<ClipPin> pins;
        pins.reserve(selections.size());
        for (std::size_t index = 0; index < selections.size(); ++index) {
            if (stopped(stop)) {
                return std::unexpected(trialError(TrialLabErrorCode::cancelled,
                    "reference analysis was cancelled while preparing selected clips"));
            }
            const auto& selection = selections[index];
            const auto pcm = decoded->find(selection.asset->id);
            if (pcm == decoded->end() || pcm->second.sampleRate != snapshot.sampleRate ||
                selection.clip->sourceEndFrame > pcm->second.samples.size() ||
                !finiteSamples(pcm->second.samples)) {
                return std::unexpected(trialError(TrialLabErrorCode::missingAsset,
                    "selected reference/candidate PCM does not match its managed asset metadata"));
            }
            const std::uint64_t count = selection.clip->sourceEndFrame - selection.clip->sourceStartFrame;
            const auto* first = pcm->second.samples.data() +
                static_cast<std::size_t>(selection.clip->sourceStartFrame);
            analysis::ReferenceSegment segment;
            segment.id = selection.clip->id;
            segment.audio = analysis::AudioView{
                std::span<const Stereo>(first, static_cast<std::size_t>(count)), snapshot.sampleRate};
            segment.gain = selection.clip->gain;
            if (index == 0U) {
                segment.firstDownbeatFrame = request.referenceFirstDownbeatFrame;
                segment.beatRange = request.referenceBeatRange;
            } else {
                const auto alignment = request.candidateAlignments.find(selection.clip->id);
                if (alignment != request.candidateAlignments.end()) {
                    segment.firstDownbeatFrame = alignment->second.firstDownbeatFrame;
                    segment.beatRange = alignment->second.beatRange;
                    segment.alignmentAdjustmentFrames =
                        alignment->second.alignmentAdjustmentFrames;
                }
            }
            segments.push_back(std::move(segment));
            pins.push_back(pinSelection(selection));
            progress(progressCallback, TrialProgressPhase::loadingAudio, index + 1U, selections.size());
        }
        analysis::ReferenceMatchOptions options = request.options;
        options.maxCandidates = std::min(options.maxCandidates,
            static_cast<std::size_t>(kMaxReferenceCandidates));
        options.maxFramesPerSegment = std::min(options.maxFramesPerSegment,
            kMaxReferenceSegmentFrames);
        options.maxTotalFrames = std::min(options.maxTotalFrames, kMaxReferenceTotalFrames);
        options.stopToken = stop;
        if (options.maxCandidates < request.candidateClipIds.size()) {
            return std::unexpected(trialError(TrialLabErrorCode::resourceLimit,
                "selected candidate count exceeds the configured match limit"));
        }
        progress(progressCallback, TrialProgressPhase::rankingReference, 0,
                 request.candidateClipIds.size());
        const auto search = analysis::match_reference(segments.front(),
            std::span<const analysis::ReferenceSegment>(segments).subspan(1), options);
        if (!search) {
            const TrialLabErrorCode code = search.error().code == analysis::Error::Code::cancelled
                ? TrialLabErrorCode::cancelled
                : search.error().code == analysis::Error::Code::resource_limit
                    ? TrialLabErrorCode::resourceLimit : TrialLabErrorCode::referenceFailure;
            return std::unexpected(trialError(code, search.error().message));
        }
        if (stopped(stop)) {
            return std::unexpected(trialError(TrialLabErrorCode::cancelled,
                "reference analysis was cancelled before publishing the proposal"));
        }
        auto prepared = std::make_unique<PreparedReferenceTrial::Impl>();
        prepared->projectId = snapshot.id;
        prepared->report.branch = request.branch;
        prepared->report.expectedHead = request.expectedHead;
        prepared->report.referenceClipId = request.referenceClipId;
        prepared->report.candidateClipIds = request.candidateClipIds;
        prepared->report.search = *search;
        prepared->reportSeal = referenceReportSeal(prepared->report);
        if (prepared->reportSeal.empty()) {
            return std::unexpected(trialError(TrialLabErrorCode::referenceFailure,
                "could not seal the reference proposal report"));
        }
        prepared->selectionHash = referenceSelectionHash(snapshot, pins);
        prepared->pins = std::move(pins);
        progress(progressCallback, TrialProgressPhase::complete, request.candidateClipIds.size(),
                 request.candidateClipIds.size());
        return PreparedReferenceTrial(std::move(prepared));
    } catch (const std::exception& error) {
        return std::unexpected(trialError(TrialLabErrorCode::referenceFailure,
            std::string("reference trial preparation failed: ") + error.what()));
    } catch (...) {
        return std::unexpected(trialError(TrialLabErrorCode::referenceFailure,
            "reference trial preparation failed with an unknown error"));
    }
}

std::optional<FaustTrialRecipe> read_faust_trial_recipe(const Clip& clip) noexcept {
    try {
        const auto found = clip.extensions.rawValues.find(kRecipeExtension);
        if (found == clip.extensions.rawValues.end() || found->second.empty() ||
            found->second.size() > 32U * 1024U) return std::nullopt;
        const Json value = Json::parse(found->second);
        if (!value.is_object() || value.value("schema_version", 0U) != 1U ||
            (value.contains("bubblewrap_version") &&
             (!value["bubblewrap_version"].is_string() ||
              value["bubblewrap_version"].get_ref<const std::string&>().empty() ||
              value["bubblewrap_version"].get_ref<const std::string&>().size() > 64U)) ||
            !value.contains("source") || !value["source"].is_string() ||
            !value.contains("source_sha256") || !value["source_sha256"].is_string() ||
            !value.contains("dependency_hash") || !value["dependency_hash"].is_string() ||
            !value.contains("preset") || !value["preset"].is_string() ||
            !value.contains("dependencies") || !value["dependencies"].is_object() ||
            !value.contains("state_roundtrip_verified") || !value["state_roundtrip_verified"].is_boolean() ||
            !value.contains("original_asset_id") || !value["original_asset_id"].is_string() ||
            !value.contains("frozen_asset_sha256") || !value["frozen_asset_sha256"].is_string()) {
            return std::nullopt;
        }
        FaustTrialRecipe recipe;
        recipe.schemaVersion = 1;
        recipe.branch = value.value("branch", std::string{});
        recipe.sourceRevision = value.value("source_revision", std::string{});
        recipe.source = value.at("source").get<std::string>();
        recipe.sourceSha256 = value.at("source_sha256").get<std::string>();
        recipe.dependencyHash = value.at("dependency_hash").get<std::string>();
        recipe.faustVersion = value.value("faust_version", std::string{});
        recipe.cxxVersion = value.value("cxx_version", std::string{});
        recipe.bubblewrapVersion = value.value("bubblewrap_version", std::string{});
        recipe.originalAssetId = value.at("original_asset_id").get<std::string>();
        recipe.frozenAssetSha256 = value.at("frozen_asset_sha256").get<std::string>();
        recipe.stateRoundTripVerified = value.at("state_roundtrip_verified").get<bool>();
        const Json& dependencies = value.at("dependencies");
        if (!dependencies.contains("faust_compiler") || !dependencies["faust_compiler"].is_boolean() ||
            !dependencies.contains("cxx_compiler") || !dependencies["cxx_compiler"].is_boolean() ||
            !dependencies.contains("bubblewrap") || !dependencies["bubblewrap"].is_boolean() ||
            !dependencies.contains("user_namespaces") || !dependencies["user_namespaces"].is_boolean()) {
            return std::nullopt;
        }
        recipe.dependencies.faustCompiler = dependencies.at("faust_compiler").get<bool>();
        recipe.dependencies.cxxCompiler = dependencies.at("cxx_compiler").get<bool>();
        recipe.dependencies.bubblewrap = dependencies.at("bubblewrap").get<bool>();
        recipe.dependencies.userNamespaces = dependencies.at("user_namespaces").get<bool>();
        const auto preset = deserializeFaustLabPreset(value.at("preset").get<std::string>());
        if (!preset) return std::nullopt;
        recipe.preset = *preset;
        if (recipe.branch.empty() || !isTrialBranch(recipe.branch) || recipe.sourceRevision.empty() ||
            recipe.source.empty() || recipe.source.size() > 4096U ||
            recipe.sourceSha256 != digestString(recipe.source) ||
            recipe.preset.sourceSha256 != recipe.sourceSha256 ||
            !validHash(recipe.dependencyHash) || !validHash(recipe.frozenAssetSha256) ||
            recipe.originalAssetId.empty() || recipe.faustVersion.empty() || recipe.cxxVersion.empty() ||
            !recipe.stateRoundTripVerified || !recipe.dependencies.ready()) return std::nullopt;
        return recipe;
    } catch (...) {
        return std::nullopt;
    }
}

SessionResult Session::commitFaustTrial(const ClientContext& client,
                                        PreparedFaustTrial&& prepared,
                                        std::string_view expectedHead) {
    impl_->requireOwnerThread();
    auto value = std::move(prepared.impl_);
    const auto fail = [&](std::string code, std::string message,
                          std::string_view branch = {}, std::string_view revision = {}) {
        return sessionFailure(std::move(code), std::move(message), branch, revision);
    };
    const auto finish = [this](SessionResult result) {
        impl_->notifyPending();
        return result;
    };
    if (!value) return finish(fail("INVALID_TRIAL", "prepared Faust trial is empty or already consumed"));
    try {
        const auto branch = std::string_view(value->report.branch);
        if (!client.trustedUser || client.liveEditScope) {
            return finish(fail("PERMISSION_DENIED",
                "Faust print requires trusted local Studio ownership and cannot use remote scoped edits", branch));
        }
        if (!isTrialBranch(branch) || value->report.expectedHead.empty() ||
            expectedHead != value->report.expectedHead || value->report.clipId.empty() ||
            value->report.trackId.empty() || value->projectId.empty() || value->source.empty() ||
            value->report.sourceSha256 != digestString(value->source) ||
            !value->report.stateRoundTripVerified || !value->report.dependencies.ready() ||
            !validHash(value->report.dependencyHash) || !validHash(value->artifactHash) ||
            value->report.faustVersion.empty() || value->report.cxxVersion.empty() ||
            value->report.bubblewrapVersion.empty() ||
            value->report.preset.sourceSha256 != value->report.sourceSha256 ||
            value->reportSeal.empty() || faustReportSeal(value->report) != value->reportSeal) {
            return finish(fail("INVALID_TRIAL", "prepared Faust identity or verified state is invalid", branch));
        }
        if (!repositoryHasBranch(*impl_->repository, branch)) {
            return finish(fail("INVALID_BRANCH", "prepared Faust trial branch no longer exists", branch));
        }
        if (!impl_->canWrite(client, branch)) {
            return finish(fail("PERMISSION_DENIED", "client cannot write the prepared Faust trial branch", branch));
        }
        const auto currentHead = impl_->repository->head(branch).headRevision;
        if (currentHead != value->report.expectedHead) {
            return finish(fail("STALE_REVISION", "trial branch head changed after Faust preparation",
                               branch, currentHead));
        }
        const auto root = canonicalRoot(impl_->repository->root());
        if (!root || *root != value->root ||
            !privateArtifactPath(*root, value->stageDirectory, value->artifactPath)) {
            return finish(fail("INVALID_TRIAL", "prepared Faust artifact is outside its private project staging directory",
                               branch, currentHead));
        }
        Project before = impl_->repository->loadRevision(currentHead);
        if (before.id != value->projectId || before.revisionId != value->report.expectedHead) {
            return finish(fail("STALE_REVISION", "prepared Faust project identity no longer matches the trial head",
                               branch, currentHead));
        }
        const auto selection = selectAudioClip(before, value->report.clipId, TrackKind::audio);
        if (!selection || !sameSelection(*selection, pinnedSelection(value->pin)) ||
            selection->track->id != value->report.trackId ||
            selection->asset->id != value->originalAssetId) {
            return finish(fail("STALE_TRIAL", selection ?
                "selected clip provenance changed after Faust preparation" : selection.error().message,
                branch, currentHead));
        }
        std::string serializedPreset;
        try { serializedPreset = serializeFaustLabPreset(value->report.preset); }
        catch (...) {
            return finish(fail("INVALID_TRIAL", "prepared Faust preset cannot be serialized", branch, currentHead));
        }
        const auto roundTrip = deserializeFaustLabPreset(serializedPreset);
        if (!roundTrip || !parameterEqual(*roundTrip, value->report.preset) ||
            dependencyHash(before, *selection, value->report.sourceSha256,
                           value->report.faustVersion, value->report.cxxVersion,
                           value->report.bubblewrapVersion, serializedPreset) !=
                value->report.dependencyHash) {
            return finish(fail("INVALID_TRIAL", "prepared Faust source, preset, or input dependency binding failed",
                               branch, currentHead));
        }
        if (!impl_->repository->verifyAsset(selection->asset->contentHash)) {
            return finish(fail("UNRESOLVED_DEPENDENCY",
                "selected source asset failed managed-content verification before print commit",
                branch, currentHead));
        }
        DecodeOptions decodeOptions;
        decodeOptions.maxFrames = kMaxTrialFrames;
        const auto artifact = decode_audio_file(value->artifactPath, decodeOptions);
        if (!artifact || artifact->sampleRate != value->report.sampleRate ||
            artifact->sourceSampleRate != value->report.sampleRate || artifact->sourceChannels != 2 ||
            artifact->sourceFrames != value->report.frames || artifact->samples.size() != value->report.frames ||
            value->report.frames != selection->frameCount || !finiteSamples(artifact->samples) ||
            digestRegularFile(value->artifactPath) != value->artifactHash) {
            return finish(fail("INVALID_TRIAL", artifact ?
                "prepared Faust PCM hash, rate, duration, or sample validation failed"
                : "prepared Faust PCM could not be decoded: " + artifact.error().message,
                branch, currentHead));
        }
        const auto imported = impl_->repository->importAsset(value->artifactPath);
        if (imported.sha256 != value->artifactHash || !impl_->repository->verifyAsset(imported.sha256)) {
            return finish(fail("ASSET_VERIFY_FAILED", "managed Faust print did not match the validated output hash",
                               branch, currentHead));
        }
        DecodeOptions verifyOptions;
        verifyOptions.maxFrames = kMaxTrialFrames;
        const auto managed = decode_audio_file(impl_->repository->assetPath(imported.sha256), verifyOptions);
        if (!managed || managed->sampleRate != value->report.sampleRate ||
            managed->sourceSampleRate != value->report.sampleRate || managed->sourceChannels != 2 ||
            managed->sourceFrames != value->report.frames || managed->samples.size() != value->report.frames ||
            !finiteSamples(managed->samples)) {
            return finish(fail("ASSET_VERIFY_FAILED", "managed Faust PCM failed post-import verification",
                               branch, currentHead));
        }
        Project candidate = before;
        Clip* printed = findClip(candidate, value->report.clipId);
        if (printed == nullptr || printed->assetId != value->originalAssetId) {
            return finish(fail("STALE_TRIAL", "selected clip disappeared before Faust print commit",
                               branch, currentHead));
        }
        std::set<std::string, std::less<>> usedIds;
        session_detail::collectIds(candidate, usedIds);
        const auto newAssetId = [this, &usedIds]() {
            for (std::size_t attempt = 0; attempt < 100'000U; ++attempt) {
                auto id = impl_->newId("trialAsset");
                if (usedIds.insert(id).second) return id;
            }
            throw std::runtime_error("could not allocate a unique printed asset ID");
        };
        const auto assetId = session_detail::addOrReuseAsset(candidate,
            session_detail::makeAsset({}, imported.sha256, "audio/wav",
                session_detail::AudioMetadata{value->report.sampleRate, 2, value->report.frames}),
            newAssetId, nullptr);
        if (assetId.empty()) {
            return finish(fail("ASSET_RELINK_REQUIRED", "printed asset conflicts with project asset metadata",
                               branch, currentHead));
        }
        FaustTrialRecipe recipe;
        recipe.branch = value->report.branch;
        recipe.sourceRevision = value->report.expectedHead;
        recipe.source = value->source;
        recipe.sourceSha256 = value->report.sourceSha256;
        recipe.dependencyHash = value->report.dependencyHash;
        recipe.faustVersion = value->report.faustVersion;
        recipe.cxxVersion = value->report.cxxVersion;
        recipe.bubblewrapVersion = value->report.bubblewrapVersion;
        recipe.frozenAssetSha256 = imported.sha256;
        recipe.originalAssetId = value->originalAssetId;
        recipe.preset = *roundTrip;
        recipe.dependencies = value->report.dependencies;
        recipe.stateRoundTripVerified = true;
        printed->assetId = assetId;
        printed->sourceStartFrame = 0;
        printed->sourceEndFrame = value->report.frames;
        printed->extensions.rawValues[std::string(kRecipeExtension)] =
            makeRecipeJson(value->report, recipe).dump(-1, ' ', false, Json::error_handler_t::strict);
        const auto result = impl_->commitCandidate(client, branch, value->report.expectedHead,
            std::move(candidate), before, "Print verified Faust trial");
        if (result.ok) {
            auto committed = result;
            committed.assetId = assetId;
            committed.clipId = value->report.clipId;
            committed.trackId = value->report.trackId;
            committed.contentHash = imported.sha256;
            return finish(std::move(committed));
        }
        return finish(result);
    } catch (const std::exception& error) {
        return finish(fail("TRIAL_COMMIT_FAILED", error.what(), value->report.branch,
                           value->report.expectedHead));
    } catch (...) {
        return finish(fail("TRIAL_COMMIT_FAILED", "Faust print commit failed with an unknown error",
                           value->report.branch, value->report.expectedHead));
    }
}

SessionResult Session::applyReferenceTrial(const ClientContext& client,
                                           PreparedReferenceTrial&& prepared,
                                           std::string_view candidateClipId,
                                           std::string_view targetTrackId,
                                           std::string_view expectedHead) {
    impl_->requireOwnerThread();
    auto value = std::move(prepared.impl_);
    const auto fail = [&](std::string code, std::string message,
                          std::string_view branch = {}, std::string_view revision = {}) {
        return sessionFailure(std::move(code), std::move(message), branch, revision);
    };
    const auto finish = [this](SessionResult result) {
        impl_->notifyPending();
        return result;
    };
    if (!value) return finish(fail("INVALID_TRIAL", "prepared reference proposal is empty or already consumed"));
    try {
        const auto branch = std::string_view(value->report.branch);
        if (value->reportSeal.empty() || referenceReportSeal(value->report) != value->reportSeal) {
            return finish(fail("INVALID_TRIAL", "prepared reference report or proposal was modified", branch));
        }
        if (!client.trustedUser || client.liveEditScope) {
            return finish(fail("PERMISSION_DENIED",
                "reference proposal application requires trusted local Studio ownership", branch));
        }
        if (!isTrialBranch(branch) || expectedHead.empty() ||
            expectedHead != value->report.expectedHead || candidateClipId.empty() || targetTrackId.empty()) {
            return finish(fail("INVALID_TRIAL", "reference proposal must remain on its exact non-main trial head", branch));
        }
        if (!repositoryHasBranch(*impl_->repository, branch)) {
            return finish(fail("INVALID_BRANCH", "reference trial branch no longer exists", branch));
        }
        if (!impl_->canWrite(client, branch)) {
            return finish(fail("PERMISSION_DENIED", "client cannot write the reference trial branch", branch));
        }
        const auto currentHead = impl_->repository->head(branch).headRevision;
        if (currentHead != value->report.expectedHead) {
            return finish(fail("STALE_REVISION", "trial branch head changed after reference analysis",
                               branch, currentHead));
        }
        Project before = impl_->repository->loadRevision(currentHead);
        if (before.id != value->projectId || before.revisionId != value->report.expectedHead ||
            value->pins.size() != value->report.candidateClipIds.size() + 1U ||
            referenceSelectionHash(before, value->pins) != value->selectionHash) {
            return finish(fail("STALE_TRIAL", "reference selection provenance no longer matches the prepared report",
                               branch, currentHead));
        }
        for (std::size_t index = 0; index < value->pins.size(); ++index) {
            const auto kind = index == 0 ? TrackKind::reference : TrackKind::audio;
            const auto selection = revalidatePin(before, value->pins[index], kind);
            if (!selection) {
                return finish(fail("STALE_TRIAL", selection.error().message, branch, currentHead));
            }
            if (!impl_->repository->verifyAsset(selection->asset->contentHash)) {
                return finish(fail("UNRESOLVED_DEPENDENCY",
                    "selected reference/candidate asset failed managed-content verification",
                    branch, currentHead));
            }
        }
        if (value->report.referenceClipId.empty() ||
            value->report.search.referenceId != value->report.referenceClipId ||
            value->report.search.rankedCandidates.size() != value->report.candidateClipIds.size() ||
            value->report.search.sampleRate != before.sampleRate) {
            return finish(fail("INVALID_TRIAL", "reference report does not match its pinned explicit selections",
                               branch, currentHead));
        }
        const auto match = std::find_if(value->report.search.rankedCandidates.begin(),
            value->report.search.rankedCandidates.end(), [candidateClipId](const auto& item) {
                return item.candidateId == candidateClipId;
            });
        if (match == value->report.search.rankedCandidates.end() || !match->usableForTimbreProposal ||
            !match->timbreProposal.proposalOnly || match->timbreProposal.automaticallyApplied ||
            match->timbreProposal.bands.empty() || match->timbreProposal.bands.size() > mastering_band_count) {
            return finish(fail("INVALID_PROPOSAL", "selected candidate has no usable explicit bounded mastering proposal",
                               branch, currentHead));
        }
        const Track* target = findTrackById(before, targetTrackId);
        if (target == nullptr || target->kind == TrackKind::reference) {
            return finish(fail("INVALID_TARGET", "mastering proposal target must be an existing non-reference track",
                               branch, currentHead));
        }
        if (!catalog_device("mastering")) {
            return finish(fail("DEVICE_UNAVAILABLE", "mastering device is not registered in the device catalog",
                               branch, currentHead));
        }
        Json parameters = Json::object();
        Json units = Json::object();
        const auto addParameter = [&](std::string key, double numeric) -> bool {
            const ParamSpec* spec = catalog_parameter("mastering", key);
            if (spec == nullptr || !std::isfinite(numeric) || numeric < spec->min || numeric > spec->max) return false;
            parameters[key] = numeric;
            units[key] = spec->unit;
            return true;
        };
        for (std::size_t index = 0; index < match->timbreProposal.bands.size(); ++index) {
            const auto& band = match->timbreProposal.bands[index];
            const std::string prefix = "band" + std::to_string(index + 1U) + "_";
            if (!std::isfinite(band.centerHz) || !std::isfinite(band.gainDb) || !std::isfinite(band.q) ||
                band.centerHz < 20.0 || band.centerHz > 20'000.0 || band.gainDb < -6.0 || band.gainDb > 6.0 ||
                band.q < 0.25 || band.q > 4.0 ||
                !addParameter(prefix + "enabled", 1.0) ||
                !addParameter(prefix + "center_hz", band.centerHz) ||
                !addParameter(prefix + "gain_db", band.gainDb) ||
                !addParameter(prefix + "q", band.q)) {
                return finish(fail("INVALID_PROPOSAL", "mastering proposal contains an out-of-range catalog parameter",
                                   branch, currentHead));
            }
        }
        std::set<std::string, std::less<>> usedIds;
        session_detail::collectIds(before, usedIds);
        std::string deviceId;
        for (std::size_t attempt = 0; attempt < 100'000U; ++attempt) {
            auto id = impl_->newId("device");
            if (usedIds.insert(id).second) { deviceId = std::move(id); break; }
        }
        if (deviceId.empty()) throw std::runtime_error("could not allocate a unique mastering device ID");
        const Json op{
            {"op", "device.create"},
            {"device", {
                {"id", deviceId}, {"kind", "mastering"}, {"algorithm_version", 1},
                {"track_id", std::string(targetTrackId)}, {"parameters", std::move(parameters)},
                {"parameter_units", std::move(units)},
            }},
        };
        auto applied = applyOperations(before, Json::array({op}));
        if (!applied.candidate || !applied.issues.empty()) {
            return finish(fail("INVALID_PROPOSAL", session_detail::commandFailure(applied), branch, currentHead));
        }
        auto result = impl_->commitCandidate(client, branch, value->report.expectedHead,
            std::move(*applied.candidate), before, "Apply reference mastering proposal");
        if (result.ok) {
            result.deviceId = deviceId;
            result.trackId = std::string(targetTrackId);
        }
        return finish(std::move(result));
    } catch (const std::exception& error) {
        return finish(fail("REFERENCE_APPLY_FAILED", error.what(), value->report.branch,
                           value->report.expectedHead));
    } catch (...) {
        return finish(fail("REFERENCE_APPLY_FAILED", "reference proposal application failed with an unknown error",
                           value->report.branch, value->report.expectedHead));
    }
}

} // namespace divisi
