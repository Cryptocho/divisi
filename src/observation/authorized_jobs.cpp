#include <divisi/authorized_jobs.hpp>

#include <divisi/commands.hpp>
#include <divisi/delivery.hpp>
#include <divisi/external.hpp>
#include <divisi/script.hpp>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <initializer_list>
#include <limits>
#include <set>
#include <stop_token>
#include <string_view>
#include <sys/stat.h>
#include <utility>
#include <vector>

namespace divisi {
namespace {
using Json = nlohmann::json;

constexpr std::uint64_t kMaximumPrerollSeconds = 300;
constexpr std::uint64_t kMaximumRenderSeconds = 30;
constexpr std::uint64_t kMaximumTailSeconds = 10;
constexpr std::uint64_t kMaximumAssetFrames = 10'000'000;
constexpr std::uint64_t kMaximumAudioBytes = 512ULL * 1024ULL * 1024ULL;
constexpr std::size_t kMaximumAssets = 128;
constexpr std::size_t kMaximumTracks = 256;
constexpr std::size_t kMaximumArtifacts = 512;
constexpr std::size_t kMaximumSummaryArtifacts = 64;
constexpr std::size_t kMaximumNotes = 1'000'000;
constexpr std::size_t kMaximumProposalBytes = 64U * 1024U;
constexpr std::size_t kMaximumProposalOperations = 256;
constexpr std::size_t kMaximumScriptSourceBytes = 16U * 1024U;
constexpr std::size_t kMaximumScriptContextBytes = 256U * 1024U;

struct RenderRequest {
    std::uint64_t startFrame{};
    std::uint64_t endFrame{};
    std::string name;
    bool mix{true};
    bool dryStems{};
    bool wetStems{};
    bool buses{};
    bool returns{};
    bool midi{};
    std::vector<std::string> trackIds;
    ExportTail tail;
};

[[nodiscard]] AuthorizedJobResult failure(std::string code, std::string message,
                                          Json details = Json::object()) {
    AuthorizedJobResult result;
    result.result = std::move(details);
    result.code = std::move(code);
    result.message = std::move(message);
    return result;
}

void redactPath(std::string& message, const std::filesystem::path& path,
                std::string_view replacement) {
    const std::string value = path.string();
    if (value.empty()) return;
    std::size_t offset = 0;
    while ((offset = message.find(value, offset)) != std::string::npos) {
        message.replace(offset, value.size(), replacement);
        offset += replacement.size();
    }
}

[[nodiscard]] bool validUtf8(std::string_view text) noexcept {
    std::size_t i = 0;
    while (i < text.size()) {
        const auto lead = static_cast<unsigned char>(text[i]);
        if (lead <= 0x7fU) {
            ++i;
            continue;
        }
        std::size_t count = 0;
        std::uint32_t code = 0;
        if (lead >= 0xc2U && lead <= 0xdfU) {
            count = 2;
            code = lead & 0x1fU;
        } else if (lead >= 0xe0U && lead <= 0xefU) {
            count = 3;
            code = lead & 0x0fU;
        } else if (lead >= 0xf0U && lead <= 0xf4U) {
            count = 4;
            code = lead & 0x07U;
        } else {
            return false;
        }
        if (i + count > text.size()) return false;
        for (std::size_t j = 1; j < count; ++j) {
            const auto byte = static_cast<unsigned char>(text[i + j]);
            if ((byte & 0xc0U) != 0x80U) return false;
            code = (code << 6U) | (byte & 0x3fU);
        }
        if ((count == 2 && code < 0x80U) || (count == 3 && code < 0x800U) ||
            (count == 4 && code < 0x10000U) || code > 0x10ffffU ||
            (code >= 0xd800U && code <= 0xdfffU)) return false;
        i += count;
    }
    return true;
}

[[nodiscard]] bool hasOnlyKeys(const Json& value,
                               std::initializer_list<std::string_view> allowed) {
    if (!value.is_object()) return false;
    for (auto it = value.begin(); it != value.end(); ++it) {
        if (std::find(allowed.begin(), allowed.end(), it.key()) == allowed.end()) return false;
    }
    return true;
}

[[nodiscard]] bool readUnsigned(const Json& object, std::string_view key,
                                std::uint64_t& result, bool required = true) {
    const auto it = object.find(key);
    if (it == object.end()) return !required;
    if (it->is_number_unsigned()) {
        result = it->get<std::uint64_t>();
        return true;
    }
    if (!it->is_number_integer()) return false;
    const auto signedValue = it->get<std::int64_t>();
    if (signedValue < 0) return false;
    result = static_cast<std::uint64_t>(signedValue);
    return true;
}

[[nodiscard]] bool readBool(const Json& object, std::string_view key, bool& result,
                            bool fallback) {
    const auto it = object.find(key);
    if (it == object.end()) {
        result = fallback;
        return true;
    }
    if (!it->is_boolean()) return false;
    result = it->get<bool>();
    return true;
}
[[nodiscard]] bool jsonWithinBound(const Json& value, std::size_t maximum,
                                   std::size_t& measured, std::size_t& nodes,
                                   std::size_t depth = 0) {
    try {
        if (++nodes > 10'000U || depth > 32U || measured > maximum) return false;
        const auto add = [&](std::size_t amount) {
            if (amount > maximum - measured) return false;
            measured += amount;
            return true;
        };
        if (value.is_string()) return add(value.get_ref<const std::string&>().size());
        if (value.is_array()) {
            if (!add(2U)) return false;
            for (const Json& item : value) {
                if (!add(1U) || !jsonWithinBound(item, maximum, measured, nodes, depth + 1U)) return false;
            }
            return true;
        }
        if (value.is_object()) {
            if (!add(2U)) return false;
            for (auto it = value.begin(); it != value.end(); ++it) {
                if (!add(it.key().size() + 4U) ||
                    !jsonWithinBound(it.value(), maximum, measured, nodes, depth + 1U)) return false;
            }
            return true;
        }
        return add(16U);
    } catch (...) {
        return false; // Malformed/exceptional JSON never bypasses the size/depth gate.
    }
}

[[nodiscard]] bool projectWithinProposalQuota(const Project& project) {
    if (project.revisionId.size() > 256U || project.tracks.size() > kMaximumTracks ||
        project.assets.size() > kMaximumAssets || project.devices.size() > 512U ||
        project.clips.size() > 100'000U || project.patterns.size() > 10'000U ||
        project.automation.size() > 100'000U) return false;
    std::uint64_t assetFrames = 0;
    for (const Asset& asset : project.assets) {
        if (asset.frames > kMaximumAssetFrames || assetFrames > kMaximumAssetFrames - asset.frames) return false;
        assetFrames += asset.frames;
    }
    std::size_t notes = 0;
    for (const Pattern& pattern : project.patterns) {
        if (pattern.notes.size() > kMaximumNotes - notes) return false;
        notes += pattern.notes.size();
    }
    return true;
}

[[nodiscard]] std::expected<RenderRequest, AuthorizedJobResult> parseRenderRequest(
    const Json& params, const Project& project) {
    if (!params.is_object() || !hasOnlyKeys(params, {
            "branch", "revision", "start_frame", "end_frame", "name", "mix", "stems",
            "buses", "returns", "midi", "track_ids", "tail"})) {
        return std::unexpected(failure("INVALID_PARAMS", "render parameters are invalid"));
    }
    const auto branch = params.find("branch");
    if (branch == params.end() || !branch->is_string() ||
        branch->get_ref<const std::string&>().empty() ||
        branch->get_ref<const std::string&>().size() > 128U) {
        return std::unexpected(failure("INVALID_PARAMS", "a bounded target branch is required"));
    }
    const auto revision = params.find("revision");
    if (revision != params.end() &&
        (!revision->is_string() || revision->get_ref<const std::string&>().size() > 256U ||
         revision->get_ref<const std::string&>() != project.revisionId)) {
        return std::unexpected(failure("REVISION_MISMATCH", "render revision does not match the pinned snapshot"));
    }

    RenderRequest request;
    if (!readUnsigned(params, "start_frame", request.startFrame) ||
        !readUnsigned(params, "end_frame", request.endFrame)) {
        return std::unexpected(failure("INVALID_PARAMS", "render frame bounds are invalid"));
    }
    const auto name = params.find("name");
    if (name == params.end() || !name->is_string()) {
        return std::unexpected(failure("INVALID_PARAMS", "render name is required"));
    }
    const std::string& nameText = name->get_ref<const std::string&>();
    if (nameText.empty() || nameText.size() > 128 || nameText == "." ||
        nameText == ".." || nameText.find('/') != std::string::npos ||
        nameText.find('\\') != std::string::npos || nameText.find('\0') != std::string::npos ||
        !validUtf8(nameText)) {
        return std::unexpected(failure("INVALID_PARAMS", "render name must be one safe UTF-8 component"));
    }
    request.name = nameText;
    if (!readBool(params, "mix", request.mix, true) ||
        !readBool(params, "buses", request.buses, false) ||
        !readBool(params, "returns", request.returns, false) ||
        !readBool(params, "midi", request.midi, false)) {
        return std::unexpected(failure("INVALID_PARAMS", "render flags must be booleans"));
    }
    const auto stems = params.find("stems");
    if (stems != params.end()) {
        if (!stems->is_string()) return std::unexpected(failure("INVALID_PARAMS", "stems must be a string"));
        const std::string& value = stems->get_ref<const std::string&>();
        if (value.size() > 16U) return std::unexpected(failure("INVALID_PARAMS", "stems selector is too long"));
        if (value == "dry" || value == "both") request.dryStems = true;
        if (value == "wet" || value == "both") request.wetStems = true;
        if (value != "dry" && value != "wet" && value != "both") {
            return std::unexpected(failure("INVALID_PARAMS", "stems must be dry, wet, or both"));
        }
    }
    const auto trackIds = params.find("track_ids");
    if (trackIds != params.end()) {
        if (!trackIds->is_array() || trackIds->size() > kMaximumTracks) {
            return std::unexpected(failure("INVALID_PARAMS", "track_ids exceeds the bounded selection"));
        }
        std::set<std::string, std::less<>> unique;
        for (const auto& value : *trackIds) {
            if (!value.is_string()) {
                return std::unexpected(failure("INVALID_PARAMS", "track_ids must be unique bounded strings"));
            }
            const std::string& id = value.get_ref<const std::string&>();
            if (id.empty() || id.size() > 128U || !unique.insert(id).second) {
                return std::unexpected(failure("INVALID_PARAMS", "track_ids must be unique bounded strings"));
            }
            request.trackIds.push_back(id);
        }
    }
    const auto tail = params.find("tail");
    if (tail != params.end()) {
        if (!hasOnlyKeys(*tail, {"mode", "frames", "max_frames", "threshold_db", "quiet_frames"})) {
            return std::unexpected(failure("INVALID_PARAMS", "tail parameters are invalid"));
        }
        const auto mode = tail->find("mode");
        if (mode == tail->end() || !mode->is_string()) {
            return std::unexpected(failure("INVALID_PARAMS", "tail mode is required"));
        }
        const auto modeText = mode->get<std::string>();
        if (modeText == "none") request.tail.mode = ExportTailMode::none;
        else if (modeText == "fixed_frames" || modeText == "fixed") request.tail.mode = ExportTailMode::fixedFrames;
        else if (modeText == "below_threshold" || modeText == "threshold") request.tail.mode = ExportTailMode::belowThreshold;
        else return std::unexpected(failure("INVALID_PARAMS", "tail mode is unsupported"));
        if (!readUnsigned(*tail, "frames", request.tail.frames, false) ||
            !readUnsigned(*tail, "max_frames", request.tail.maxFrames, false) ||
            !readUnsigned(*tail, "quiet_frames", request.tail.quietFrames, false)) {
            return std::unexpected(failure("INVALID_PARAMS", "tail frame bounds are invalid"));
        }
        const auto threshold = tail->find("threshold_db");
        if (threshold != tail->end()) {
            if (!threshold->is_number()) return std::unexpected(failure("INVALID_PARAMS", "tail threshold is invalid"));
            request.tail.thresholdDb = threshold->get<double>();
        }
    }
    return request;
}


[[nodiscard]] bool projectWithinRenderQuota(const Project& project,
                                           const RenderRequest& request,
                                           std::uint64_t& totalFrames,
                                           std::uint64_t& audioArtifacts) {
    const std::uint32_t sampleRate = project.sampleRate;
    if (sampleRate < 8'000U || sampleRate > 96'000U || project.revisionId.size() > 256U ||
        project.tracks.size() > kMaximumTracks || project.assets.size() > kMaximumAssets ||
        project.devices.size() > 512U || project.clips.size() > 100'000U ||
        project.patterns.size() > 10'000U || project.automation.size() > 100'000U) return false;
    if (request.startFrame >= request.endFrame) return false;
    const std::uint64_t maximumPreroll = static_cast<std::uint64_t>(sampleRate) * kMaximumPrerollSeconds;
    const std::uint64_t maximumSelected = static_cast<std::uint64_t>(sampleRate) * kMaximumRenderSeconds;
    const std::uint64_t selectedFrames = request.endFrame - request.startFrame;
    // startFrame is offline preroll from frame zero, not part of the selected export.
    if (request.startFrame > maximumPreroll || selectedFrames > maximumSelected) return false;
    std::uint64_t tailFrames = 0;
    if (request.tail.mode == ExportTailMode::fixedFrames) {
        tailFrames = request.tail.frames;
    } else if (request.tail.mode == ExportTailMode::belowThreshold) {
        tailFrames = request.tail.maxFrames == 0
            ? static_cast<std::uint64_t>(sampleRate) * kMaximumTailSeconds
            : request.tail.maxFrames;
    }
    const std::uint64_t maxTail = static_cast<std::uint64_t>(sampleRate) * kMaximumTailSeconds;
    if (request.tail.frames > maxTail || request.tail.maxFrames > maxTail ||
        request.tail.quietFrames > maxTail) return false;
    if (request.tail.mode == ExportTailMode::belowThreshold &&
        (!std::isfinite(request.tail.thresholdDb) || request.tail.thresholdDb < -160.0 ||
         request.tail.thresholdDb > 0.0 || request.tail.quietFrames == 0)) return false;
    if (request.tail.mode == ExportTailMode::fixedFrames && request.tail.maxFrames != 0 &&
        request.tail.maxFrames < request.tail.frames) return false;
    if (request.tail.mode == ExportTailMode::belowThreshold && request.tail.maxFrames != 0 &&
        request.tail.frames > request.tail.maxFrames) return false;
    if (tailFrames > maxTail) return false;
    // Preroll is discarded by export_snapshot; only selected and tail frames consume WAV quota.
    const std::uint64_t outputFrames = selectedFrames + tailFrames;
    totalFrames = request.endFrame + tailFrames;

    std::uint64_t assetFrames = 0;
    for (const Asset& asset : project.assets) {
        if (asset.frames > kMaximumAssetFrames || assetFrames > kMaximumAssetFrames - asset.frames) return false;
        assetFrames += asset.frames;
    }

    std::size_t eligibleTracks = 0;
    std::size_t busTracks = 0;
    std::size_t selectedNonMaster = 0;
    for (const Track& track : project.tracks) {
        if (track.kind == TrackKind::reference || track.kind == TrackKind::master) continue;
        ++eligibleTracks;
        if (track.kind == TrackKind::bus) ++busTracks;
        if (request.trackIds.empty() ||
            std::find(request.trackIds.begin(), request.trackIds.end(), track.id) != request.trackIds.end()) {
            ++selectedNonMaster;
        }
    }
    if (!request.trackIds.empty() && request.trackIds.size() > selectedNonMaster) return false;
    std::uint64_t artifacts = (request.mix ? 1U : 0U) + (request.midi ? 1U : 0U);
    if (request.dryStems) artifacts += selectedNonMaster;
    if (request.wetStems) {
        for (const Track& track : project.tracks) {
            if (track.kind != TrackKind::instrument && track.kind != TrackKind::audio) continue;
            if (request.trackIds.empty() ||
                std::find(request.trackIds.begin(), request.trackIds.end(), track.id) != request.trackIds.end()) ++artifacts;
        }
    }
    if (request.buses || request.returns) artifacts += busTracks;
    if (artifacts == 0 || artifacts > kMaximumArtifacts) return false;
    audioArtifacts = artifacts - (request.midi ? 1U : 0U);
    if (audioArtifacts == 0 && !request.midi) return false;
    if (outputFrames != 0 && audioArtifacts > kMaximumAudioBytes / 8U / outputFrames) return false;

    std::size_t notes = 0;
    for (const Pattern& pattern : project.patterns) {
        if (pattern.notes.size() > kMaximumNotes - notes) return false;
        notes += pattern.notes.size();
    }
    if (request.midi && notes > kMaximumNotes) return false;
    (void)eligibleTracks;
    return true;
}

[[nodiscard]] std::string_view artifactKind(ExportArtifactKind kind) noexcept {
    switch (kind) {
    case ExportArtifactKind::stereoMix: return "stereo_mix";
    case ExportArtifactKind::dryStem: return "dry_stem";
    case ExportArtifactKind::wetStem: return "wet_stem";
    case ExportArtifactKind::bus: return "bus";
    case ExportArtifactKind::effectReturn: return "effect_return";
    case ExportArtifactKind::midi: return "midi";
    }
    return "unknown";
}

[[nodiscard]] bool safeGeneratedFileName(std::string_view name) noexcept {
    return !name.empty() && name.size() <= 128 && name != "." && name != ".." &&
        name.find('/') == std::string_view::npos && name.find('\\') == std::string_view::npos &&
        name.find('\0') == std::string_view::npos && validUtf8(name);
}

void reportProgress(const AuthorizedJobProgressCallback& callback,
                    AuthorizedJobProgress::Phase phase,
                    std::uint64_t completed, std::uint64_t total) noexcept {
    if (!callback) return;
    try {
        callback(AuthorizedJobProgress{phase, completed, total});
    } catch (...) {
        // Progress is advisory; it must not unwind through export_snapshot.
    }
}

[[nodiscard]] std::expected<std::filesystem::path, JobAuthorityError> pinDirectory(
    const std::filesystem::path& supplied, std::uint64_t& device, std::uint64_t& inode) {
    if (supplied.empty() || !supplied.is_absolute()) {
        return std::unexpected(JobAuthorityError{JobAuthorityError::Code::invalidExportDirectory,
                                                 "export directory must be absolute and existing"});
    }
    std::error_code ec;
    const auto status = std::filesystem::symlink_status(supplied, ec);
    if (ec || std::filesystem::is_symlink(status) || !std::filesystem::is_directory(status)) {
        return std::unexpected(JobAuthorityError{JobAuthorityError::Code::invalidExportDirectory,
                                                 "export directory must be an existing directory"});
    }
    const auto canonical = std::filesystem::canonical(supplied, ec);
    if (ec || !canonical.is_absolute()) {
        return std::unexpected(JobAuthorityError{JobAuthorityError::Code::invalidExportDirectory,
                                                 "export directory could not be pinned"});
    }
    struct stat info {};
    if (::stat(canonical.c_str(), &info) != 0 || !S_ISDIR(info.st_mode)) {
        return std::unexpected(JobAuthorityError{JobAuthorityError::Code::invalidExportDirectory,
                                                 "export directory could not be pinned"});
    }
    device = static_cast<std::uint64_t>(info.st_dev);
    inode = static_cast<std::uint64_t>(info.st_ino);
    return canonical;
}

} // namespace

struct AuthorizedJobAccess {
    [[nodiscard]] static const std::filesystem::path& directory(const JobAuthority& authority) noexcept {
        return authority.exportDirectory_;
    }
    [[nodiscard]] static bool directoryMatches(const JobAuthority& authority) noexcept {
        if (authority.exportDirectory_.empty()) return false;
        std::error_code ec;
        const auto status = std::filesystem::symlink_status(authority.exportDirectory_, ec);
        if (ec || std::filesystem::is_symlink(status) || !std::filesystem::is_directory(status)) return false;
        const auto canonical = std::filesystem::canonical(authority.exportDirectory_, ec);
        if (ec || canonical != authority.exportDirectory_) return false;
        struct stat info {};
        if (::stat(canonical.c_str(), &info) != 0 || !S_ISDIR(info.st_mode)) return false;
        return static_cast<std::uint64_t>(info.st_dev) == authority.exportDevice_ &&
               static_cast<std::uint64_t>(info.st_ino) == authority.exportInode_;
    }
    [[nodiscard]] static std::stop_token revocationToken(const JobAuthority& authority) noexcept {
        return authority.revocation_->stopToken();
    }
};

void JobRevocation::revoke() noexcept { source_.request_stop(); }
bool JobRevocation::revoked() const noexcept { return source_.stop_requested(); }
std::stop_token JobRevocation::stopToken() const noexcept { return source_.get_token(); }

JobAuthority::JobAuthority(std::filesystem::path directory, std::uint64_t device,
                           std::uint64_t inode, bool scriptAllowed,
                           std::shared_ptr<JobRevocation> revocation)
    : exportDirectory_(std::move(directory)), exportDevice_(device), exportInode_(inode),
      scriptAllowed_(scriptAllowed), revocation_(std::move(revocation)) {}

std::expected<std::shared_ptr<const JobAuthority>, JobAuthorityError>
JobAuthority::issueForTrustedGate(std::optional<std::filesystem::path> exportDirectory,
                                  bool scriptAllowed,
                                  std::shared_ptr<JobRevocation> revocation) {
    if (!revocation) {
        return std::unexpected(JobAuthorityError{JobAuthorityError::Code::invalidGrant,
                                                 "a revocation handle is required"});
    }
    std::filesystem::path pinnedDirectory;
    std::uint64_t device = 0;
    std::uint64_t inode = 0;
    if (exportDirectory) {
        auto pinned = pinDirectory(*exportDirectory, device, inode);
        if (!pinned) return std::unexpected(pinned.error());
        pinnedDirectory = std::move(*pinned);
    }
    if (revocation->revoked()) {
        return std::unexpected(JobAuthorityError{JobAuthorityError::Code::invalidGrant,
                                                 "a revoked grant cannot issue authority"});
    }
    return std::shared_ptr<const JobAuthority>(new JobAuthority(
        std::move(pinnedDirectory), device, inode, scriptAllowed, std::move(revocation)));
}

bool JobAuthority::exportAllowed() const noexcept { return !exportDirectory_.empty() && !revoked(); }
bool JobAuthority::scriptAllowed() const noexcept { return scriptAllowed_ && !revoked(); }
bool JobAuthority::revoked() const noexcept { return !revocation_ || revocation_->revoked(); }

AuthorizedJobResult runAuthorizedRenderJob(
    const Project& immutableSnapshot, const std::filesystem::path& projectRoot,
    const std::shared_ptr<const JobAuthority>& authority,
    bool sessionRenderPermission, const Json& params, std::stop_token stopToken,
    AuthorizedJobProgressCallback progress) {
    if (!sessionRenderPermission) return failure("PERMISSION_DENIED", "Session render permission is required");
    if (!authority || !authority->exportAllowed()) {
        return failure(authority && authority->revoked() ? "PERMISSION_REVOKED" : "PERMISSION_DENIED",
                       "trusted export authority is unavailable");
    }
    auto parsed = parseRenderRequest(params, immutableSnapshot);
    if (!parsed) return parsed.error();
    const RenderRequest& request = *parsed;
    std::uint64_t totalFrames = 0;
    std::uint64_t audioArtifacts = 0;
    if (!projectWithinRenderQuota(immutableSnapshot, request, totalFrames, audioArtifacts)) {
        return failure("INVALID_PARAMS", "render exceeds the bounded project, frame, or artifact quota");
    }
    if (!AuthorizedJobAccess::directoryMatches(*authority)) {
        return failure("AUTHORITY_INVALID", "trusted export directory identity changed");
    }

    std::stop_source combined;
    const auto revokeToken = AuthorizedJobAccess::revocationToken(*authority);
    std::stop_callback callerCancellation(stopToken, [&combined] { combined.request_stop(); });
    std::stop_callback grantRevocation(revokeToken, [&combined] { combined.request_stop(); });
    if (stopToken.stop_requested() || revokeToken.stop_requested()) combined.request_stop();
    if (combined.stop_requested()) {
        return failure(revokeToken.stop_requested() ? "PERMISSION_REVOKED" : "CANCELLED",
                       revokeToken.stop_requested() ? "trusted job authority was revoked" : "render was cancelled");
    }

    ExportPlan plan;
    plan.startFrame = request.startFrame;
    plan.endFrame = request.endFrame;
    plan.sampleRate = 0; // Native project sample rate only.
    plan.destination = AuthorizedJobAccess::directory(*authority) / request.name;
    plan.stereoMix = request.mix;
    plan.dryStems = request.dryStems;
    plan.wetStems = request.wetStems;
    plan.buses = request.buses;
    plan.effectReturns = request.returns;
    plan.midi = request.midi;
    plan.trackIds = request.trackIds;
    plan.tail = request.tail;
    if (plan.tail.mode == ExportTailMode::belowThreshold && plan.tail.maxFrames == 0) {
        plan.tail.maxFrames = static_cast<std::uint64_t>(immutableSnapshot.sampleRate) * kMaximumTailSeconds;
    }
    if (plan.tail.mode == ExportTailMode::none) {
        plan.tail.frames = 0;
        plan.tail.maxFrames = 0;
    }
    reportProgress(progress, AuthorizedJobProgress::Phase::validating, 0, totalFrames);

    std::atomic_bool identityLost{false};
    auto exportProgress = [&](const ExportProgress& update) {
        if (revokeToken.stop_requested() || stopToken.stop_requested()) combined.request_stop();
        if (update.phase == ExportProgress::Phase::publishing) {
            if (!AuthorizedJobAccess::directoryMatches(*authority)) {
                identityLost.store(true, std::memory_order_release);
                combined.request_stop();
            }
        }
        AuthorizedJobProgress::Phase phase = AuthorizedJobProgress::Phase::rendering;
        switch (update.phase) {
        case ExportProgress::Phase::loadingAssets: phase = AuthorizedJobProgress::Phase::loadingAssets; break;
        case ExportProgress::Phase::rendering: phase = AuthorizedJobProgress::Phase::rendering; break;
        case ExportProgress::Phase::finalizing: phase = AuthorizedJobProgress::Phase::finalizing; break;
        case ExportProgress::Phase::publishing: phase = AuthorizedJobProgress::Phase::publishing; break;
        }
        const std::uint64_t completed = update.phase == ExportProgress::Phase::loadingAssets
            ? 0 : request.startFrame + update.completedFrames;
        const std::uint64_t total = request.startFrame + update.totalFrames;
        reportProgress(progress, phase, completed, total);
        // A callback may block while the directory is replaced or the grant is revoked.
        if (update.phase == ExportProgress::Phase::publishing) {
            if (revokeToken.stop_requested() || stopToken.stop_requested()) combined.request_stop();
            if (!AuthorizedJobAccess::directoryMatches(*authority)) {
                identityLost.store(true, std::memory_order_release);
                combined.request_stop();
            }
        }
    };

    const ExportResultValue exported = export_snapshot(
        immutableSnapshot, projectRoot, plan, combined.get_token(), exportProgress);
    if (!exported) {
        if (identityLost.load(std::memory_order_acquire)) {
            return failure("AUTHORITY_INVALID", "trusted export directory identity changed before publication");
        }
        if (revokeToken.stop_requested() || authority->revoked()) {
            return failure("PERMISSION_REVOKED", "trusted job authority was revoked");
        }
        if (stopToken.stop_requested() || exported.error().code == DeliveryError::Code::cancelled) {
            return failure("CANCELLED", "render was cancelled before publication");
        }
        const std::string detail = exported.error().message.empty()
            ? "export failed" : exported.error().message;
        std::string safeDetail = detail;
        redactPath(safeDetail, projectRoot, "<project>");
        redactPath(safeDetail, AuthorizedJobAccess::directory(*authority), "<export-directory>");
        const ExternalDependencyDiagnostic dependency =
            inspectExternalDependencyDiagnostic(immutableSnapshot, detail);
        if (dependency.unresolved) {
            Json affected{{"affected_device_ids", dependency.affected.deviceIds},
                          {"affected_track_ids", dependency.affected.trackIds}};
            return failure("UNRESOLVED_DEPENDENCY", std::move(safeDetail),
                           std::move(affected));
        }
        return failure("EXPORT_FAILED", safeDetail + "; no export was published");
    }

    AuthorizedJobResult result;
    result.succeeded = true;
    result.code = "OK";
    result.message = "render published";
    result.published = true;
    Json artifacts = Json::array();
    std::size_t included = 0;
    for (const ExportArtifact& artifact : exported->manifest.artifacts) {
        if (included >= kMaximumSummaryArtifacts) break;
        if (!safeGeneratedFileName(artifact.fileName)) continue;
        Json summary{{"kind", artifactKind(artifact.kind)},
                     {"file_name", artifact.fileName},
                     {"frames", artifact.frames},
                     {"sample_rate", artifact.sampleRate}};
        if (artifact.kind != ExportArtifactKind::midi) summary["channels"] = 2;
        artifacts.push_back(std::move(summary));
        ++included;
    }
    result.result = Json{
        {"revision", immutableSnapshot.revisionId},
        {"name", request.name},
        {"published", true},
        {"shape", {{"start_frame", exported->manifest.startFrame},
                   {"end_frame", exported->manifest.endFrame},
                   {"tail_frames", exported->manifest.tailFrames},
                   {"sample_rate", exported->manifest.sampleRate}}},
        {"start_frame", exported->manifest.startFrame},
        {"end_frame", exported->manifest.endFrame},
        {"tail_frames", exported->manifest.tailFrames},
        {"sample_rate", exported->manifest.sampleRate},
        {"artifact_count", exported->manifest.artifacts.size()},
        {"artifacts", std::move(artifacts)},
        {"artifacts_truncated", exported->manifest.artifacts.size() > included},
    };
    return result;
}

AuthorizedJobResult runAuthorizedScriptProposalJob(
    const Project& immutableSnapshot,
    const std::shared_ptr<const JobAuthority>& authority,
    bool sessionExecutePermission, bool sessionBranchWritePermission,
    const Json& params, const std::stop_token& stopToken,
    const AuthorizedJobProgressCallback& progress) {
    if (!sessionExecutePermission || !sessionBranchWritePermission) {
        return failure("PERMISSION_DENIED", "Session execute permission and branch write scope are required");
    }
    if (!authority || !authority->scriptAllowed()) {
        return failure(authority && authority->revoked() ? "PERMISSION_REVOKED" : "PERMISSION_DENIED",
                       "trusted script authority is unavailable");
    }
    if (!params.is_object() || !hasOnlyKeys(params, {"branch", "base_revision", "source", "context"})) {
        return failure("INVALID_PARAMS", "script proposal parameters are invalid");
    }
    const auto branch = params.find("branch");
    const auto baseRevision = params.find("base_revision");
    const auto source = params.find("source");
    if (branch == params.end() || !branch->is_string() ||
        branch->get_ref<const std::string&>().empty() ||
        branch->get_ref<const std::string&>().size() > 128U ||
        baseRevision == params.end() || !baseRevision->is_string() ||
        source == params.end() || !source->is_string()) {
        return failure("INVALID_PARAMS", "branch, base_revision, and source are required");
    }
    const std::string pinnedRevision = baseRevision->get<std::string>();
    if (pinnedRevision.empty() || pinnedRevision.size() > 256U ||
        pinnedRevision != immutableSnapshot.revisionId) {
        return failure("REVISION_MISMATCH", "base_revision does not match the pinned snapshot");
    }
    if (!projectWithinProposalQuota(immutableSnapshot)) {
        return failure("RESOURCE_LIMIT", "pinned project exceeds bounded proposal validation limits");
    }
    const std::string& sourceText = source->get_ref<const std::string&>();
    if (sourceText.size() > kMaximumScriptSourceBytes) {
        return failure("INVALID_PARAMS", "script source exceeds its byte limit");
    }
    Json emptyContext = Json::object();
    const Json* context = &emptyContext;
    const auto suppliedContext = params.find("context");
    if (suppliedContext != params.end()) {
        if (!suppliedContext->is_object()) return failure("INVALID_PARAMS", "script context must be a JSON object");
        context = &*suppliedContext;
    }
    std::size_t contextBytes = 0;
    std::size_t contextNodes = 0;
    if (!jsonWithinBound(*context, kMaximumScriptContextBytes, contextBytes, contextNodes)) {
        return failure("INVALID_PARAMS", "script context exceeds its bounded JSON limits");
    }


    std::stop_source combined;
    const auto revokeToken = AuthorizedJobAccess::revocationToken(*authority);
    std::stop_callback callerCancellation(stopToken, [&combined] { combined.request_stop(); });
    std::stop_callback grantRevocation(revokeToken, [&combined] { combined.request_stop(); });
    if (stopToken.stop_requested() || revokeToken.stop_requested()) combined.request_stop();
    if (combined.stop_requested()) {
        return failure(revokeToken.stop_requested() ? "PERMISSION_REVOKED" : "CANCELLED",
                       revokeToken.stop_requested() ? "trusted job authority was revoked" : "script proposal was cancelled");
    }

    reportProgress(progress, AuthorizedJobProgress::Phase::proposing, 0, 1);
    const ScriptResult proposal = proposeScriptOperations(
        sourceText, true, *context, combined.get_token());
    if (!proposal) {
        if (revokeToken.stop_requested() || authority->revoked()) {
            return failure("PERMISSION_REVOKED", "trusted job authority was revoked");
        }
        if (stopToken.stop_requested() || proposal.error == ScriptError::cancelled) {
            return failure("CANCELLED", "script proposal was cancelled");
        }
        return failure("SCRIPT_FAILED", "script proposal failed or sandbox is unavailable");
    }
    if (!proposal.operations.is_array() || proposal.operations.size() > kMaximumProposalOperations ||
        proposal.operations.dump().size() > kMaximumProposalBytes) {
        return failure("INVALID_PROPOSAL", "script proposal exceeds operation limits");
    }
    reportProgress(progress, AuthorizedJobProgress::Phase::validatingProposal, 0, 1);
    if (revokeToken.stop_requested() || authority->revoked()) {
        return failure("PERMISSION_REVOKED", "trusted job authority was revoked");
    }
    if (stopToken.stop_requested()) return failure("CANCELLED", "script proposal was cancelled");
    const OperationResult validated = applyOperations(immutableSnapshot, proposal.operations);
    if (!validated.ok()) return failure("INVALID_PROPOSAL", "proposed operations do not validate on the pinned project");
    if (revokeToken.stop_requested() || authority->revoked()) {
        return failure("PERMISSION_REVOKED", "trusted job authority was revoked");
    }
    if (stopToken.stop_requested()) return failure("CANCELLED", "script proposal was cancelled");

    AuthorizedJobResult result;
    result.succeeded = true;
    result.code = "OK";
    result.message = "validated operations proposed; project was not modified";
    result.result = Json{{"base_revision", pinnedRevision},
                         {"proposed_ops", proposal.operations},
                         {"operation_count", proposal.operations.size()}};
    reportProgress(progress, AuthorizedJobProgress::Phase::validatingProposal, 1, 1);
    return result;
}

} // namespace divisi
