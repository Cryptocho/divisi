#include "session_internal.hpp"
#include "assets_internal.hpp"

#include <divisi/commands.hpp>
#include <divisi/media.hpp>
#include <divisi/timeline_clock.hpp>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <limits>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace divisi {
namespace session_detail {

using Json = nlohmann::json;


[[nodiscard]] SessionResult failed(std::string code, std::string message) {
    SessionResult result;
    result.code = std::move(code);
    result.message = std::move(message);
    return result;
}

[[nodiscard]] std::string managedAssetUri(std::string_view hash) {
    return "assets/" + std::string(hash);
}

[[nodiscard]] std::string mediaTypeFor(const std::filesystem::path& path) {
    std::string extension = path.extension().string();
    std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    if (extension == ".wav" || extension == ".wave") return "audio/wav";
    if (extension == ".aif" || extension == ".aiff") return "audio/aiff";
    if (extension == ".flac") return "audio/flac";
    if (extension == ".ogg" || extension == ".oga") return "audio/ogg";
    if (extension == ".mp3") return "audio/mpeg";
    if (extension == ".caf") return "audio/x-caf";
    if (extension == ".au" || extension == ".snd") return "audio/basic";
    return "audio";
}

[[nodiscard]] AudioMetadata decodeMetadata(const std::filesystem::path& path) {
    auto decoded = decode_audio_file(path);
    if (!decoded) throw std::runtime_error(decoded.error().message);
    const auto sourceRate = decoded->sourceSampleRate != 0
        ? decoded->sourceSampleRate : decoded->sampleRate;
    if (sourceRate == 0 || decoded->sourceChannels == 0 || decoded->sourceFrames == 0) {
        throw std::runtime_error("decoded audio has no valid original sample metadata");
    }
    return {sourceRate, decoded->sourceChannels, decoded->sourceFrames};
}

[[nodiscard]] Asset makeAsset(std::string id, std::string hash,
                              std::string mediaType, const AudioMetadata& metadata) {
    Asset asset;
    asset.id = std::move(id);
    asset.contentHash = std::move(hash);
    asset.mediaType = std::move(mediaType);
    asset.uri = managedAssetUri(asset.contentHash);
    asset.sampleRate = metadata.sampleRate;
    asset.channels = metadata.channels;
    asset.frames = metadata.frames;
    return asset;
}

[[nodiscard]] bool sameAssetData(const Asset& a, const Asset& b) noexcept {
    return a.id == b.id && a.contentHash == b.contentHash &&
           a.mediaType == b.mediaType && a.uri == b.uri &&
           a.sampleRate == b.sampleRate && a.channels == b.channels &&
           a.frames == b.frames;
}

void collectIds(const Project& project, std::set<std::string, std::less<>>& ids) {
    ids.insert(project.id);
    for (const auto& output : project.outputs) ids.insert(output.id);
    for (const auto& track : project.tracks) {
        ids.insert(track.id);
        for (const auto& send : track.sends) ids.insert(send.id);
    }
    for (const auto& device : project.devices) {
        ids.insert(device.id);
        for (const auto& pad : device.pads) ids.insert(pad.id);
    }
    for (const auto& pattern : project.patterns) {
        ids.insert(pattern.id);
        for (const auto& note : pattern.notes) ids.insert(note.id);
    }
    for (const auto& clip : project.clips) ids.insert(clip.id);
    for (const auto& item : project.automation) ids.insert(item.id);
    for (const auto& item : project.modulations) ids.insert(item.id);
    for (const auto& asset : project.assets) ids.insert(asset.id);
}

[[nodiscard]] std::string commandFailure(const OperationResult& operation) {
    if (operation.issues.empty()) return "command batch was rejected";
    const auto& issue = operation.issues.front();
    return issue.path + ": " + issue.message;
}

[[nodiscard]] std::vector<TempoSegment> tempoSegments(const Project& project) {
    std::vector<TempoPoint> points = project.tempoMap;
    std::stable_sort(points.begin(), points.end(), [](const TempoPoint& a, const TempoPoint& b) {
        const auto left = static_cast<long double>(a.at.numerator) / a.at.denominator;
        const auto right = static_cast<long double>(b.at.numerator) / b.at.denominator;
        return left < right;
    });
    if (points.empty()) throw std::runtime_error("project tempo map is empty");

    std::vector<TempoSegment> segments;
    segments.reserve(points.size() + 1);
    long double seconds = 0.0L;
    long double previousBeat = static_cast<long double>(points.front().at.numerator) /
                               static_cast<long double>(points.front().at.denominator);
    long double previousBpm = static_cast<long double>(points.front().bpm);
    if (!std::isfinite(previousBeat) || !std::isfinite(previousBpm) || previousBpm <= 0.0L) {
        throw std::runtime_error("project tempo map contains invalid data");
    }
    segments.push_back({previousBeat, seconds, previousBpm});
    for (std::size_t index = 1; index < points.size(); ++index) {
        const auto& point = points[index];
        const long double beat = static_cast<long double>(point.at.numerator) /
                                 static_cast<long double>(point.at.denominator);
        const long double bpm = static_cast<long double>(point.bpm);
        if (!std::isfinite(beat) || !std::isfinite(bpm) || bpm <= 0.0L || beat <= previousBeat) {
            throw std::runtime_error("project tempo map contains reversed or invalid points");
        }
        seconds += (beat - previousBeat) * (60.0L / previousBpm);
        previousBeat = beat;
        previousBpm = bpm;
        segments.push_back({beat, seconds, bpm});
    }
    if (segments.front().beat > 0.0L) {
        segments.insert(segments.begin(), {0.0L, 0.0L, segments.front().bpm});
    } else if (segments.front().beat < 0.0L) {
        const long double offset = -segments.front().beat * (60.0L / segments.front().bpm);
        for (auto& segment : segments) segment.seconds += offset;
    }
    return segments;
}

[[nodiscard]] long double beatValue(const MusicalTime& time) {
    if (time.denominator <= 0) throw std::runtime_error("musical time denominator must be positive");
    return static_cast<long double>(time.numerator) / static_cast<long double>(time.denominator);
}

[[nodiscard]] std::uint64_t frameAtBeat(const std::vector<TempoSegment>& segments,
                                        const MusicalTime& time, std::uint32_t sampleRate) {
    const long double beat = beatValue(time);
    if (beat < 0.0L || sampleRate == 0) throw std::runtime_error("invalid audio clip placement");
    const auto it = std::upper_bound(segments.begin(), segments.end(), beat,
        [](long double value, const TempoSegment& segment) { return value < segment.beat; });
    const auto& segment = it == segments.begin() ? segments.front() : *(it - 1);
    const long double seconds = segment.seconds +
        (beat - segment.beat) * (60.0L / segment.bpm);
    const long double exactFrame = seconds * static_cast<long double>(sampleRate);
    if (!std::isfinite(exactFrame) || exactFrame < 0.0L ||
        exactFrame > static_cast<long double>(std::numeric_limits<std::uint64_t>::max() - 1U)) {
        throw std::runtime_error("audio clip position is outside the renderable frame range");
    }
    return static_cast<std::uint64_t>(std::floor(exactFrame + 0.5L));
}

[[nodiscard]] long double beatAtFrame(const std::vector<TempoSegment>& segments,
                                      std::uint64_t frame, std::uint32_t sampleRate) {
    if (sampleRate == 0) throw std::runtime_error("project sample rate is zero");
    const long double seconds = static_cast<long double>(frame) / static_cast<long double>(sampleRate);
    const auto it = std::upper_bound(segments.begin(), segments.end(), seconds,
        [](long double value, const TempoSegment& segment) { return value < segment.seconds; });
    const auto& segment = it == segments.begin() ? segments.front() : *(it - 1);
    return segment.beat + (seconds - segment.seconds) * (segment.bpm / 60.0L);
}

[[nodiscard]] MusicalTime musicalLengthForFrames(const std::vector<TempoSegment>& segments,
                                                 FrameInterval interval,
                                                 std::uint32_t sampleRate) {
    if (interval.duration == 0 || interval.duration >
        std::numeric_limits<std::uint64_t>::max() - interval.start) {
        throw std::runtime_error("audio clip duration is invalid");
    }
    constexpr std::int64_t denominator = 1'000'000;
    const auto endFrame = interval.start + interval.duration;
    const long double beats = beatAtFrame(segments, endFrame, sampleRate) -
                              beatAtFrame(segments, interval.start, sampleRate);
    if (!std::isfinite(beats) || beats <= 0.0L ||
        beats > static_cast<long double>(std::numeric_limits<std::int64_t>::max()) /
                    static_cast<long double>(denominator)) {
        throw std::runtime_error("audio clip duration cannot be represented as musical time");
    }
    const auto numerator = std::max<std::int64_t>(1, static_cast<std::int64_t>(std::llround(
        beats * static_cast<long double>(denominator))));
    return MusicalTime{numerator, denominator};
}

[[nodiscard]] std::uint64_t outputDurationFrames(std::uint64_t sourceFrames,
                                                std::uint32_t sourceRate,
                                                std::uint32_t outputRate) {
    if (sourceFrames == 0 || sourceRate == 0 || outputRate == 0) {
        throw std::runtime_error("audio source frame duration is invalid");
    }
    const long double exact = static_cast<long double>(sourceFrames) * outputRate / sourceRate;
    if (!std::isfinite(exact) || exact > static_cast<long double>(
            std::numeric_limits<std::uint64_t>::max() - 1U)) {
        throw std::runtime_error("audio source duration is outside the renderable frame range");
    }
    return std::max<std::uint64_t>(1, static_cast<std::uint64_t>(std::ceil(exact)));
}

[[nodiscard]] MusicalTime clockMusicalLengthForFrames(
    const TimelineClock& clock, std::uint64_t startFrame, std::uint64_t durationFrames) {
    if (durationFrames == 0 ||
        durationFrames > std::numeric_limits<std::uint64_t>::max() - startFrame) {
        throw std::runtime_error("audio clip duration is invalid");
    }
    const long double beats = clock.at_frame(startFrame + durationFrames).qn -
                              clock.at_frame(startFrame).qn;
    constexpr std::int64_t denominator = 1'000'000;
    if (!std::isfinite(beats) || beats <= 0.0L ||
        beats > static_cast<long double>(std::numeric_limits<std::int64_t>::max()) /
                    static_cast<long double>(denominator)) {
        throw std::runtime_error("audio clip duration cannot be represented as musical time");
    }
    const auto numerator = std::max<std::int64_t>(1, static_cast<std::int64_t>(std::llround(
        beats * static_cast<long double>(denominator))));
    return MusicalTime{numerator, denominator};
}

[[nodiscard]] std::int32_t nextTrackOrder(const Project& project) {
    std::int64_t maximum = -1;
    for (const auto& track : project.tracks) maximum = std::max(maximum, static_cast<std::int64_t>(track.order));
    if (maximum >= std::numeric_limits<std::int32_t>::max()) {
        throw std::runtime_error("track order is exhausted");
    }
    return static_cast<std::int32_t>(maximum + 1);
}

[[nodiscard]] std::string sourceTrackName(const std::filesystem::path& path,
                                         std::string_view fallback) {
    auto name = path.stem().string();
    if (name.empty()) name = std::string(fallback);
    if (name.size() > 160) name.resize(160);
    return name;
}

[[nodiscard]] std::filesystem::path checkedCacheDirectory(const std::filesystem::path& root) {
    const auto cache = root / "cache";
    std::error_code error;
    auto status = std::filesystem::symlink_status(cache, error);
    if (error && error != std::errc::no_such_file_or_directory) {
        throw std::runtime_error("could not inspect the project staging directory");
    }
    if (status.type() == std::filesystem::file_type::not_found) {
        error.clear();
        std::filesystem::create_directories(cache, error);
        if (error) throw std::runtime_error("could not create the project staging directory");
        status = std::filesystem::symlink_status(cache, error);
    }
    if (error || std::filesystem::is_symlink(status) || !std::filesystem::is_directory(status)) {
        throw std::runtime_error("project staging directory must be a real directory");
    }
    return cache;
}


[[nodiscard]] AssetStatus statusForAsset(const Repository& repository, const Asset& asset) {
    AssetStatus status;
    status.assetId = asset.id;
    status.sha256 = asset.contentHash;
    status.mediaType = asset.mediaType;
    status.sampleRate = asset.sampleRate;
    status.channels = asset.channels;
    status.frames = asset.frames;
    if (asset.contentHash.empty()) {
        status.status = "error";
        status.message = "asset has no verified SHA-256";
        return status;
    }
    try {
        if (asset.uri != managedAssetUri(asset.contentHash)) {
            status.status = "error";
            status.message = "asset URI is not the canonical managed content path";
            return status;
        }
        const auto path = repository.assetPath(asset.contentHash);
        std::error_code error;
        const auto fileStatus = std::filesystem::symlink_status(path, error);
        if (error && error != std::errc::no_such_file_or_directory) {
            status.status = "error";
            status.message = "managed asset could not be inspected";
        } else if (fileStatus.type() == std::filesystem::file_type::not_found) {
            status.status = "missing";
            status.message = "managed asset bytes are missing";
        } else if (std::filesystem::is_symlink(fileStatus) || !std::filesystem::is_regular_file(fileStatus)) {
            status.status = "mismatch";
            status.message = "managed asset is not a regular immutable file";
        } else if (!repository.verifyAsset(asset.contentHash)) {
            status.status = "mismatch";
            status.message = "managed asset SHA-256 does not match the project reference";
        } else {
            status.status = "available";
            status.message = "managed asset hash verified";
        }
    } catch (const std::exception&) {
        status.status = "error";
        status.message = "asset reference could not be verified";
    }
    return status;
}

[[nodiscard]] std::string addOrReuseAsset(Project& project, const Asset& incoming,
                                           const std::function<std::string()>& makeId,
                                           std::string* error) {
    const auto existing = std::find_if(project.assets.begin(), project.assets.end(), [&](const Asset& asset) {
        return asset.contentHash == incoming.contentHash;
    });
    if (existing != project.assets.end()) {
        if (existing->uri != incoming.uri) {
            if (error) *error = "an existing asset with this hash needs an explicit same-hash relink";
            return {};
        }
        existing->mediaType = incoming.mediaType;
        existing->sampleRate = incoming.sampleRate;
        existing->channels = incoming.channels;
        existing->frames = incoming.frames;
        return existing->id;
    }
    Asset copy = incoming;
    copy.id = makeId();
    const auto id = copy.id;
    project.assets.push_back(std::move(copy));
    return id;
}

[[nodiscard]] std::string importFailureMessage(const std::exception& error) {
    const std::string text = error.what();
    if (text.find("same hash is corrupt") != std::string::npos ||
        text.find("SHA-256 verification") != std::string::npos) {
        return "managed content is corrupt; use explicit replacement with a different hash";
    }
    return text.empty() ? "asset operation failed" : text;
}

} // namespace session_detail
using namespace session_detail;

std::vector<AssetStatus> Session::assetStatuses(const ClientContext& client,
                                               std::string_view branchName,
                                               std::string_view revision) const {
    impl_->requireOwnerThread();
    const auto branch = impl_->resolveBranch(branchName, client);
    const auto project = impl_->loadAuthorized(client, branch, revision);
    std::vector<AssetStatus> result;
    result.reserve(project.assets.size());
    for (const auto& asset : project.assets) result.push_back(statusForAsset(*impl_->repository, asset));
    return result;
}

SessionResult Session::importAudioClip(const ClientContext& client,
                                       const AudioClipImportRequest& request) {
    impl_->requireOwnerThread();
    const auto finish = [this](SessionResult result) {
        impl_->notifyPending();
        return result;
    };
    std::string branch;
    try {
        branch = impl_->resolveBranch(request.branch, client);
        if (!client.trustedUser) return finish(failed("PERMISSION_DENIED", "audio import requires a trusted user-selected source path"));
        if (!impl_->canWrite(client, branch)) return finish(failed("PERMISSION_DENIED", "client cannot import into this branch"));
        if (request.sourcePath.empty()) return finish(failed("INVALID_REQUEST", "audio source path is required"));
        Project before = impl_->loadAuthorized(client, branch);
        if (request.expectedHead.empty() || before.revisionId != request.expectedHead) {
            auto stale = failed("STALE_REVISION", "audio import expected head is not the current branch head");
            stale.branch = branch;
            stale.revisionId = before.revisionId;
            return finish(std::move(stale));
        }

        const auto info = impl_->repository->importAsset(request.sourcePath);
        if (!impl_->repository->verifyAsset(info.sha256)) {
            return finish(failed("ASSET_IMPORT_FAILED", "Journal did not verify the imported asset"));
        }
        const AudioMetadata metadata = decodeMetadata(info.path);
        const std::uint64_t endFrame = request.sourceEndFrame == 0 ? metadata.frames : request.sourceEndFrame;
        if (request.sourceStartFrame >= endFrame || endFrame > metadata.frames) {
            return finish(failed("INVALID_EDIT", "audio source trim must be a non-empty range within original source frames"));
        }
        const TimelineClock clock(before, before.sampleRate);
        const std::uint32_t outputRate = clock.sample_rate();
        const std::uint64_t startFrame = clock.frame_at(request.start);
        const std::uint64_t durationFrames = outputDurationFrames(
            endFrame - request.sourceStartFrame, metadata.sampleRate, outputRate);
        const MusicalTime clipLength =
            clockMusicalLengthForFrames(clock, startFrame, durationFrames);

        Project operationBase = before;
        std::set<std::string, std::less<>> usedIds;
        collectIds(operationBase, usedIds);
        const auto newUniqueId = [this, &usedIds](std::string_view prefix) {
            for (std::size_t attempt = 0; attempt < 1'000'000; ++attempt) {
                auto id = impl_->newId(prefix);
                if (usedIds.insert(id).second) return id;
            }
            throw std::runtime_error("could not allocate a unique project object ID");
        };
        const Asset incoming = makeAsset({}, info.sha256, mediaTypeFor(request.sourcePath), metadata);
        std::string assetError;
        const std::string assetId = addOrReuseAsset(operationBase, incoming,
            [&] { return newUniqueId("asset"); }, &assetError);
        if (assetId.empty()) return finish(failed("ASSET_RELINK_REQUIRED", std::move(assetError)));

        std::string trackId = request.trackId;
        Json ops = Json::array();
        if (trackId.empty()) {
            trackId = newUniqueId("track");
            ops.push_back({{"op", "track.create"}, {"track", {
                {"id", trackId}, {"name", sourceTrackName(request.sourcePath,
                    request.referenceTrack ? "Reference" : "Audio")},
                {"kind", request.referenceTrack ? "reference" : "audio"},
                {"order", nextTrackOrder(operationBase)},
            }}});
        } else {
            const auto track = std::find_if(operationBase.tracks.begin(), operationBase.tracks.end(),
                [&](const Track& item) { return item.id == trackId; });
            if (track == operationBase.tracks.end()) return finish(failed("INVALID_EDIT", "audio import target track does not exist"));
            if (track->kind != TrackKind::audio && track->kind != TrackKind::reference) {
                return finish(failed("INVALID_EDIT", "audio clips require an audio or reference track"));
            }
            if (request.referenceTrack && track->kind != TrackKind::reference) {
                return finish(failed("INVALID_EDIT", "reference-track import requires a reference target"));
            }
        }
        const std::string clipId = newUniqueId("clip");
        if (durationFrames > std::numeric_limits<std::uint64_t>::max() - startFrame) {
            return finish(failed("INVALID_EDIT", "audio clip timeline range overflows"));
        }
        ops.push_back({{"op", "clip.create"}, {"clip", {
            {"id", clipId}, {"track_id", trackId},
            {"start", {{"numerator", request.start.numerator}, {"denominator", request.start.denominator}}},
            {"length", {{"numerator", clipLength.numerator}, {"denominator", clipLength.denominator}}},
            {"timebase", "absolute"}, {"asset_id", assetId},
            {"source_start_frame", request.sourceStartFrame}, {"source_end_frame", endFrame},
            {"absolute_frame_anchor", startFrame}, {"absolute_duration_frames", durationFrames},
        }}});
        auto applied = applyOperations(operationBase, ops);
        if (!applied.candidate.has_value() || !applied.issues.empty()) {
            return finish(failed("INVALID_EDIT", commandFailure(applied)));
        }
        Project candidate = std::move(applied.candidate.value());
        std::string assetLoadError;
        [[maybe_unused]] const auto pcmOwner = impl_->loadAssets(candidate, &assetLoadError);
        if (!pcmOwner) return finish(failed("UNRESOLVED_DEPENDENCY", "imported project assets could not be decoded: " + assetLoadError));

        auto result = impl_->commitCandidate(client, branch, request.expectedHead,
            std::move(candidate), before, request.label);
        if (result.ok) {
            result.assetId = assetId;
            result.clipId = clipId;
            result.trackId = trackId;
            result.contentHash = info.sha256;
        }
        return finish(std::move(result));
    } catch (const std::exception& error) {
        auto result = failed("ASSET_IMPORT_FAILED", importFailureMessage(error));
        result.branch = branch;
        return finish(std::move(result));
    }
}


SessionResult Session::relinkAssetSource(const ClientContext& client,
                                         const AssetRelinkRequest& request) {
    impl_->requireOwnerThread();
    const auto finish = [this](SessionResult result) {
        impl_->notifyPending();
        return result;
    };
    std::string branch;
    try {
        branch = impl_->resolveBranch(request.branch, client);
        if (!client.trustedUser) return finish(failed("PERMISSION_DENIED", "asset relink requires a trusted user-selected source path"));
        if (!impl_->canWrite(client, branch)) return finish(failed("PERMISSION_DENIED", "client cannot relink assets in this branch"));
        if (request.sourcePath.empty() || request.assetId.empty() || request.expectedSha256.empty()) {
            return finish(failed("INVALID_REQUEST", "asset ID, expected SHA-256, and source path are required"));
        }
        Project before = impl_->loadAuthorized(client, branch);
        if (request.expectedHead.empty() || before.revisionId != request.expectedHead) {
            auto stale = failed("STALE_REVISION", "asset relink expected head is not the current branch head");
            stale.branch = branch;
            stale.revisionId = before.revisionId;
            return finish(std::move(stale));
        }
        const auto asset = std::find_if(before.assets.begin(), before.assets.end(), [&](const Asset& item) {
            return item.id == request.assetId;
        });
        if (asset == before.assets.end()) return finish(failed("NOT_FOUND", "asset ID does not exist in this revision"));
        if (asset->contentHash != request.expectedSha256) {
            return finish(failed("STALE_ASSET_HASH", "expected SHA-256 does not match the project's asset reference"));
        }
        const auto info = impl_->repository->importAsset(request.sourcePath);
        if (info.sha256 != asset->contentHash) {
            auto mismatch = failed("HASH_MISMATCH", "relink source does not match the expected asset SHA-256");
            mismatch.branch = branch;
            mismatch.revisionId = before.revisionId;
            return finish(std::move(mismatch));
        }
        const AudioMetadata metadata = decodeMetadata(info.path);
        Project candidate = before;
        auto target = std::find_if(candidate.assets.begin(), candidate.assets.end(), [&](const Asset& item) {
            return item.id == request.assetId;
        });
        target->uri = managedAssetUri(info.sha256);
        target->mediaType = mediaTypeFor(request.sourcePath);
        target->sampleRate = metadata.sampleRate;
        target->channels = metadata.channels;
        target->frames = metadata.frames;
        if (sameAssetData(*asset, *target)) {
            SessionResult result;
            result.ok = true;
            result.branch = branch;
            result.revisionId = before.revisionId;
            result.assetId = request.assetId;
            result.contentHash = info.sha256;
            result.message = "same-hash relink restored verified managed bytes";
            return finish(std::move(result));
        }
        std::string assetLoadError;
        [[maybe_unused]] const auto pcmOwner = impl_->loadAssets(candidate, &assetLoadError);
        if (!pcmOwner) return finish(failed("UNRESOLVED_DEPENDENCY", "relinked project assets could not be decoded: " + assetLoadError));
        auto result = impl_->commitCandidate(client, branch, request.expectedHead,
            std::move(candidate), before, request.label);
        if (result.ok) {
            result.assetId = request.assetId;
            result.contentHash = info.sha256;
        }
        return finish(std::move(result));
    } catch (const std::exception& error) {
        auto result = failed("ASSET_RELINK_FAILED", importFailureMessage(error));
        result.branch = branch;
        return finish(std::move(result));
    }
}

SessionResult Session::replaceAsset(const ClientContext& client,
                                    const AssetReplacementRequest& request) {
    impl_->requireOwnerThread();
    const auto finish = [this](SessionResult result) {
        impl_->notifyPending();
        return result;
    };
    std::string branch;
    try {
        branch = impl_->resolveBranch(request.branch, client);
        if (!client.trustedUser) return finish(failed("PERMISSION_DENIED", "asset replacement requires a trusted user-selected source path"));
        if (!request.confirmed) return finish(failed("CONFIRMATION_REQUIRED", "asset replacement needs explicit user confirmation"));
        if (!impl_->canWrite(client, branch)) return finish(failed("PERMISSION_DENIED", "client cannot replace assets in this branch"));
        if (request.sourcePath.empty() || request.assetId.empty()) {
            return finish(failed("INVALID_REQUEST", "asset ID and replacement source path are required"));
        }
        Project before = impl_->loadAuthorized(client, branch);
        if (request.expectedHead.empty() || before.revisionId != request.expectedHead) {
            auto stale = failed("STALE_REVISION", "asset replacement expected head is not the current branch head");
            stale.branch = branch;
            stale.revisionId = before.revisionId;
            return finish(std::move(stale));
        }
        const auto original = std::find_if(before.assets.begin(), before.assets.end(), [&](const Asset& item) {
            return item.id == request.assetId;
        });
        if (original == before.assets.end()) return finish(failed("NOT_FOUND", "asset ID does not exist in this revision"));
        const auto info = impl_->repository->importAsset(request.sourcePath);
        const AudioMetadata metadata = decodeMetadata(info.path);
        Project candidate = before;
        auto target = std::find_if(candidate.assets.begin(), candidate.assets.end(), [&](const Asset& item) {
            return item.id == request.assetId;
        });
        target->contentHash = info.sha256;
        target->uri = managedAssetUri(info.sha256);
        target->mediaType = mediaTypeFor(request.sourcePath);
        target->sampleRate = metadata.sampleRate;
        target->channels = metadata.channels;
        target->frames = metadata.frames;
        for (const auto& clip : candidate.clips) {
            if (clip.assetId != request.assetId) continue;
            if (clip.sourceStartFrame >= metadata.frames ||
                (clip.sourceEndFrame != 0 && clip.sourceEndFrame > metadata.frames)) {
                return finish(failed("ASSET_RANGE_CONFLICT", "replacement is shorter than an existing clip source-frame range"));
            }
        }
        for (const auto& device : candidate.devices) {
            for (const auto& pad : device.pads) {
                if (pad.assetId == request.assetId &&
                    (pad.startFrame >= metadata.frames || pad.endFrame > metadata.frames)) {
                    return finish(failed("ASSET_RANGE_CONFLICT", "replacement is shorter than an existing sampler pad source-frame range"));
                }
            }
        }
        const auto validation = validate(candidate);
        if (!validation.ok()) return finish(failed("INVALID_EDIT", "replacement metadata failed project validation"));
        if (sameAssetData(*original, *target)) {
            SessionResult result;
            result.ok = true;
            result.branch = branch;
            result.revisionId = before.revisionId;
            result.assetId = request.assetId;
            result.contentHash = info.sha256;
            result.message = "replacement source has the same verified content hash";
            return finish(std::move(result));
        }
        std::string assetLoadError;
        [[maybe_unused]] const auto pcmOwner = impl_->loadAssets(candidate, &assetLoadError);
        if (!pcmOwner) return finish(failed("UNRESOLVED_DEPENDENCY", "replacement project assets could not be decoded: " + assetLoadError));
        auto result = impl_->commitCandidate(client, branch, request.expectedHead,
            std::move(candidate), before, request.label);
        if (result.ok) {
            result.assetId = request.assetId;
            result.contentHash = info.sha256;
        }
        return finish(std::move(result));
    } catch (const std::exception& error) {
        auto result = failed("ASSET_REPLACEMENT_FAILED", importFailureMessage(error));
        result.branch = branch;
        return finish(std::move(result));
    }
}


} // namespace divisi
