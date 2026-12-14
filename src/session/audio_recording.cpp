#include "session_internal.hpp"
#include "assets_internal.hpp"
#include "../recording/audio_storage.hpp"

#include <divisi/media.hpp>
#include <divisi/timeline_clock.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace divisi {
namespace {

using session_detail::addOrReuseAsset;
using session_detail::collectIds;
using session_detail::failed;
using session_detail::makeAsset;

constexpr std::size_t kMaximumTakeFiles = 8'192;
constexpr std::uint64_t kMaximumTakeFrames = 20'000'000;
constexpr std::uint64_t kMaximumRoutedFrames = 50'000'000;

struct FrameRange {
    std::uint64_t start{};
    std::uint64_t end{};
};


struct StagedDirectory {
    std::filesystem::path path;
    ~StagedDirectory() {
        if (path.empty()) return;
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }
};

[[nodiscard]] SessionResult failure(std::string code, std::string message,
                                     std::string_view branch = {},
                                     std::string_view revision = {}) {
    auto result = failed(std::move(code), std::move(message));
    result.branch = std::string(branch);
    result.revisionId = std::string(revision);
    return result;
}

[[nodiscard]] bool safeId(std::string_view value) noexcept {
    if (value.empty() || value.size() > 96 || value == "." || value == "..") return false;
    return std::all_of(value.begin(), value.end(), [](unsigned char ch) {
        return std::isalnum(ch) != 0 || ch == '-' || ch == '_' || ch == '.';
    });
}

[[nodiscard]] bool allDigits(std::string_view value) noexcept {
    return !value.empty() && std::all_of(value.begin(), value.end(), [](unsigned char ch) {
        return ch >= '0' && ch <= '9';
    });
}

[[nodiscard]] bool validRelativeTakePath(std::string_view value,
                                         std::string_view takeId) {
    if (!safeId(takeId) || value.empty() || value.find('\\') != std::string_view::npos ||
        value.find('\0') != std::string_view::npos) return false;
    const std::filesystem::path path{std::string(value)};
    if (path.is_absolute() || path.has_root_path() || path.generic_string() != value) return false;
    std::array<std::string, 4> parts;
    std::size_t count = 0;
    for (const auto& component : path) {
        if (count == parts.size()) return false;
        parts[count++] = component.string();
    }
    if (count != parts.size() || parts[0] != "recordings" || parts[1] != takeId) return false;
    const std::string_view segment(parts[2]);
    if (segment.size() != 16 || !segment.starts_with("segment-") ||
        !allDigits(segment.substr(8))) return false;
    const std::string_view filename(parts[3]);
    return filename.size() == 23 && filename.starts_with("track-") &&
        allDigits(filename.substr(6, 4)) && filename.substr(10, 5) == "-run-" &&
        allDigits(filename.substr(15, 4)) && filename.substr(19) == ".wav";
}

[[nodiscard]] bool lowerSha256(std::string_view hash) noexcept {
    return hash.size() == 64 && std::all_of(hash.begin(), hash.end(), [](unsigned char ch) {
        return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
    });
}

[[nodiscard]] std::optional<std::filesystem::path> verifiedTakePath(
    const std::filesystem::path& projectRoot, std::string_view relativePath,
    std::string_view takeId) {
    if (!validRelativeTakePath(relativePath, takeId)) return std::nullopt;
    std::error_code error;
    const auto canonicalRoot = std::filesystem::canonical(projectRoot, error);
    if (error) return std::nullopt;
    const auto rootStatus = std::filesystem::status(canonicalRoot, error);
    if (error || !std::filesystem::is_directory(rootStatus)) return std::nullopt;

    const std::filesystem::path relative{std::string(relativePath)};
    auto current = canonicalRoot;
    std::size_t index = 0;
    for (const auto& component : relative) {
        current /= component;
        const auto status = std::filesystem::symlink_status(current, error);
        if (error || std::filesystem::is_symlink(status) ||
            status.type() == std::filesystem::file_type::not_found) return std::nullopt;
        const bool final = ++index == 4;
        if (final ? !std::filesystem::is_regular_file(status)
                  : !std::filesystem::is_directory(status)) return std::nullopt;
    }
    const auto canonicalFile = std::filesystem::canonical(current, error);
    if (error) return std::nullopt;
    auto rootIt = canonicalRoot.begin();
    auto fileIt = canonicalFile.begin();
    for (; rootIt != canonicalRoot.end(); ++rootIt, ++fileIt) {
        if (fileIt == canonicalFile.end() || *rootIt != *fileIt) return std::nullopt;
    }
    return canonicalFile;
}

[[nodiscard]] bool exactIdentity(const AudioTakeReport& report,
                                 std::string_view takeId,
                                 std::string_view projectId,
                                 std::string_view sessionIdentity,
                                 std::uint64_t sessionEpoch,
                                 std::string_view branch,
                                 std::string_view expectedHead) noexcept {
    return report.takeId == takeId && report.projectId == projectId &&
        report.sessionIdentity == sessionIdentity && report.sessionEpoch == sessionEpoch &&
        report.branch == branch && report.expectedHead == expectedHead;
}

[[nodiscard]] recording::AudioTakeRecoveryResult recoverReports(
    const std::filesystem::path& root, std::string_view projectId) {
    auto storage = make_audio_take_storage(root);
    if (auto* privateStorage = dynamic_cast<recording::AudioTakeStorageImpl*>(storage.get()))
        return privateStorage->recover_with_diagnostics(projectId);
    recording::AudioTakeRecoveryResult result;
    std::string error;
    result.takes = storage->recover(projectId, error);
    if (!error.empty())
        result.diagnostics.push_back({std::nullopt,
            "One or more private recovery entries could not be verified."});
    return result;
}

[[nodiscard]] const recording::AudioTakeRecoveryDiagnostic* diagnosticForTake(
    const recording::AudioTakeRecoveryResult& recovery, std::string_view takeId) noexcept {
    const auto found = std::find_if(recovery.diagnostics.begin(), recovery.diagnostics.end(),
        [&](const auto& diagnostic) {
            return diagnostic.takeId && *diagnostic.takeId == takeId;
        });
    return found == recovery.diagnostics.end() ? nullptr : &*found;
}

[[nodiscard]] const recording::AudioTakeRecoveryDiagnostic* rootDiagnostic(
    const recording::AudioTakeRecoveryResult& recovery) noexcept {
    const auto found = std::find_if(recovery.diagnostics.begin(), recovery.diagnostics.end(),
        [](const auto& diagnostic) { return !diagnostic.takeId; });
    return found == recovery.diagnostics.end() ? nullptr : &*found;
}

[[nodiscard]] std::optional<AudioTakeReport> findReport(
    const std::vector<AudioTakeReport>& reports, std::string_view takeId,
    std::string_view projectId, std::string_view sessionIdentity,
    std::uint64_t sessionEpoch, std::string_view branch,
    std::string_view expectedHead, bool& ambiguous) {
    std::optional<AudioTakeReport> found;
    for (const auto& report : reports) {
        if (report.takeId != takeId) continue;
        if (!exactIdentity(report, takeId, projectId, sessionIdentity, sessionEpoch,
                           branch, expectedHead)) continue;
        if (found) {
            ambiguous = true;
            return std::nullopt;
        }
        found = report;
    }
    return found;
}

[[nodiscard]] std::string takeReasonName(AudioTakeReason reason) {
    switch (reason) {
    case AudioTakeReason::none: return "none";
    case AudioTakeReason::userStop: return "userStop";
    case AudioTakeReason::rangeComplete: return "rangeComplete";
    case AudioTakeReason::cancelled: return "cancelled";
    case AudioTakeReason::sourceDisconnected: return "sourceDisconnected";
    case AudioTakeReason::clockDiscontinuity: return "clockDiscontinuity";
    case AudioTakeReason::clockMismatch: return "clockMismatch";
    case AudioTakeReason::sampleRateMismatch: return "sampleRateMismatch";
    case AudioTakeReason::outputUnavailable: return "outputUnavailable";
    case AudioTakeReason::writerFailure: return "writerFailure";
    case AudioTakeReason::inputOverflow: return "inputOverflow";
    case AudioTakeReason::invalidInput: return "invalidInput";
    }
    return "unknown";
}

[[nodiscard]] std::string gapReasonName(AudioTakeGapReason reason) {
    switch (reason) {
    case AudioTakeGapReason::inputOverflow: return "inputOverflow";
    case AudioTakeGapReason::missingInput: return "missingInput";
    case AudioTakeGapReason::invalidChannel: return "invalidChannel";
    case AudioTakeGapReason::clockUnavailable: return "clockUnavailable";
    case AudioTakeGapReason::interrupted: return "interrupted";
    }
    return "unknown";
}

[[nodiscard]] bool validReport(const AudioTakeReport& report,
                               const Project& project, std::string& why) {
    if (!safeId(report.takeId)) {
        why = "take ID is invalid";
        return false;
    }
    if (report.state != AudioTakeState::finalized &&
        report.state != AudioTakeState::interrupted) {
        why = "take is not in a recoverable finalized or interrupted state";
        return false;
    }
    if (report.requestedRange.empty() || report.actualRange.empty() ||
        report.requestedRange.endFrame - report.requestedRange.startFrame > kMaximumTakeFrames ||
        report.actualRange.startFrame < report.requestedRange.startFrame ||
        report.actualRange.endFrame > report.requestedRange.endFrame ||
        report.actualRange.endFrame <= report.actualRange.startFrame) {
        why = "take timeline range is invalid or exceeds the per-route acceptance frame limit";
        return false;
    }
    if (report.sampleRate == 0 || report.sampleRate != project.sampleRate) {
        why = "take sample rate differs from the current project rate";
        return false;
    }
    if (report.routes.empty() || report.routes.size() > 64 ||
        report.files.empty() || report.files.size() > kMaximumTakeFiles) {
        why = "take route or file count is outside the supported bound";
        return false;
    }
    std::set<std::string, std::less<>> routeIds;
    for (const auto& route : report.routes) {
        if (route.trackId.empty() || !routeIds.insert(route.trackId).second) {
            why = "take contains an invalid or duplicate track route";
            return false;
        }
        const auto track = std::find_if(project.tracks.begin(), project.tracks.end(),
            [&](const Track& item) { return item.id == route.trackId; });
        if (track == project.tracks.end() || track->kind != TrackKind::audio) {
            why = "a routed audio track no longer exists in the current project";
            return false;
        }
    }
    const std::uint64_t allowedMask = report.routes.size() == 64
        ? std::numeric_limits<std::uint64_t>::max()
        : ((std::uint64_t{1} << report.routes.size()) - 1U);
    for (const auto& gap : report.gaps) {
        if (gap.startFrame >= gap.endFrame ||
            gap.startFrame < report.requestedRange.startFrame ||
            gap.endFrame > report.requestedRange.endFrame ||
            (gap.routeMask & ~allowedMask) != 0) {
            why = "take contains invalid gap metadata";
            return false;
        }
    }
    if (report.residualFromFrame &&
        (*report.residualFromFrame < report.requestedRange.startFrame ||
         *report.residualFromFrame > report.requestedRange.endFrame)) {
        why = "take residual boundary is outside the armed range";
        return false;
    }

    std::set<std::string, std::less<>> paths;
    std::map<std::string, std::vector<FrameRange>, std::less<>> trackRanges;
    std::map<std::string, std::uint64_t, std::less<>> framesByContentHash;
    std::uint64_t routedFrames = 0;
    for (const auto& file : report.files) {
        if (!routeIds.contains(file.trackId) || !file.complete ||
            !lowerSha256(file.sha256) || file.sampleRate != report.sampleRate ||
            file.channels != 2 || file.frames == 0 || file.startFrame >= file.endFrame ||
            file.endFrame - file.startFrame != file.frames ||
            file.startFrame < report.requestedRange.startFrame ||
            file.endFrame > report.requestedRange.endFrame ||
            file.startFrame < report.actualRange.startFrame ||
            file.endFrame > report.actualRange.endFrame ||
            !validRelativeTakePath(file.relativePath, report.takeId) ||
            !paths.insert(file.relativePath).second) {
            why = "take contains an incomplete, unsafe, or inconsistent PCM segment";
            return false;
        }
        if (file.frames > kMaximumRoutedFrames - routedFrames) {
            why = "routed take PCM exceeds the 50,000,000-frame private recovery budget";
            return false;
        }
        routedFrames += file.frames;
        const auto [hashEntry, inserted] = framesByContentHash.emplace(file.sha256, file.frames);
        if (!inserted && hashEntry->second != file.frames) {
            why = "the same verified audio hash has inconsistent frame metadata";
            return false;
        }
        trackRanges[file.trackId].push_back({file.startFrame, file.endFrame});
    }
    std::set<std::string, std::less<>> existingHashes;
    for (const auto& asset : project.assets) {
        if (!asset.contentHash.empty()) existingHashes.insert(asset.contentHash);
    }
    std::uint64_t uniqueNewFrames = 0;
    for (const auto& [hash, frames] : framesByContentHash) {
        if (existingHashes.contains(hash)) continue;
        if (frames > kMaximumTakeFrames - uniqueNewFrames) {
            why = "unique verified take PCM exceeds the 20,000,000-frame acceptance limit";
            return false;
        }
        uniqueNewFrames += frames;
    }
    for (auto& [trackId, ranges] : trackRanges) {
        (void)trackId;
        std::sort(ranges.begin(), ranges.end(), [](const FrameRange& a, const FrameRange& b) {
            return a.start < b.start || (a.start == b.start && a.end < b.end);
        });
        for (std::size_t index = 1; index < ranges.size(); ++index) {
            if (ranges[index].start < ranges[index - 1].end) {
                why = "take contains overlapping PCM spans for one track";
                return false;
            }
        }
    }
    return true;
}

[[nodiscard]] bool isPartial(const AudioTakeReport& report) {
    if (report.state == AudioTakeState::interrupted || report.unknownResidual ||
        report.droppedFrames != 0 || !report.gaps.empty() ||
        report.actualRange.startFrame != report.requestedRange.startFrame ||
        report.actualRange.endFrame != report.requestedRange.endFrame) return true;
    std::map<std::string, std::vector<FrameRange>, std::less<>> ranges;
    for (const auto& file : report.files) ranges[file.trackId].push_back({file.startFrame, file.endFrame});
    for (const auto& route : report.routes) {
        auto found = ranges.find(route.trackId);
        if (found == ranges.end()) return true;
        auto& spans = found->second;
        std::sort(spans.begin(), spans.end(), [](const FrameRange& a, const FrameRange& b) {
            return a.start < b.start || (a.start == b.start && a.end < b.end);
        });
        std::uint64_t covered = report.requestedRange.startFrame;
        for (const auto& span : spans) {
            if (span.start > covered) return true;
            covered = std::max(covered, span.end);
        }
        if (covered < report.requestedRange.endFrame) return true;
    }
    return false;
}

[[nodiscard]] std::map<std::string, std::vector<FrameRange>, std::less<>> validRangesByTrack(
    const AudioTakeReport& report) {
    std::map<std::string, std::vector<FrameRange>, std::less<>> result;
    for (const auto& file : report.files) result[file.trackId].push_back({file.startFrame, file.endFrame});
    for (auto& [trackId, ranges] : result) {
        (void)trackId;
        std::sort(ranges.begin(), ranges.end(), [](const FrameRange& a, const FrameRange& b) {
            return a.start < b.start || (a.start == b.start && a.end < b.end);
        });
        std::vector<FrameRange> merged;
        for (const auto& range : ranges) {
            if (!merged.empty() && merged.back().end == range.start) merged.back().end = range.end;
            else merged.push_back(range);
        }
        ranges = std::move(merged);
    }
    return result;
}

[[nodiscard]] bool frameRangeForClip(const Clip& clip, const TimelineClock& clock,
                                     FrameRange& range) {
    if (clip.timebase == ClipTimebase::absolute) {
        if (clip.absoluteDurationFrames == 0 ||
            clip.absoluteDurationFrames > std::numeric_limits<std::uint64_t>::max() -
                                              clip.absoluteFrameAnchor) return false;
        range = {clip.absoluteFrameAnchor, clip.absoluteFrameAnchor + clip.absoluteDurationFrames};
        return true;
    }
    try {
        range.start = clock.frame_at(clip.start);
        range.end = clock.frame_at(clip.start + clip.length);
    } catch (...) {
        return false;
    }
    return range.end > range.start;
}

[[nodiscard]] std::optional<std::uint64_t> sourceFrameAt(
    std::uint64_t timelineFrame, std::uint64_t clipStart,
    std::uint64_t sourceStart, std::uint32_t sourceRate,
    std::uint32_t projectRate) noexcept {
    if (timelineFrame < clipStart || sourceRate == 0 || projectRate == 0) return std::nullopt;
    const std::uint64_t delta = timelineFrame - clipStart;
    const std::uint64_t divisor = std::gcd(sourceRate, projectRate);
    const std::uint64_t numeratorFactor = sourceRate / divisor;
    const std::uint64_t denominatorFactor = projectRate / divisor;
    if (delta % denominatorFactor != 0) return std::nullopt;
    const std::uint64_t wholeUnits = delta / denominatorFactor;
    if (wholeUnits > (std::numeric_limits<std::uint64_t>::max() - sourceStart) /
                         numeratorFactor) return std::nullopt;
    return sourceStart + wholeUnits * numeratorFactor;
}

[[nodiscard]] bool setClipFrameInterval(Clip& clip, FrameRange range,
                                        const Clip& originalClip, FrameRange originalRange,
                                        const TimelineClock& clock) {
    if (range.start >= range.end) return false;
    try {
        const auto startAtFrame = clock.time_at_frame(range.start);
        const auto endAtFrame = clock.time_at_frame(range.end);
        if (!startAtFrame || !endAtFrame || *endAtFrame <= *startAtFrame) return false;
        if (clip.timebase == ClipTimebase::absolute) {
            clip.start = *startAtFrame;
            clip.length = *endAtFrame - *startAtFrame;
            clip.absoluteFrameAnchor = range.start;
            clip.absoluteDurationFrames = range.end - range.start;
            return true;
        }
        const MusicalTime originalEnd = originalClip.start + originalClip.length;
        clip.start = range.start == originalRange.start ? originalClip.start : *startAtFrame;
        const MusicalTime end = range.end == originalRange.end ? originalEnd : *endAtFrame;
        if (end <= clip.start) return false;
        clip.length = end - clip.start;
        return true;
    } catch (...) {
        return false;
    }
}

[[nodiscard]] bool applyPunchPreflight(
    Project& candidate, const Project& before,
    const std::map<std::string, std::vector<FrameRange>, std::less<>>& validRanges,
    const TimelineClock& clock, std::string& error,
    const std::function<std::string(std::string_view)>& makeId) {
    std::map<std::string, std::uint32_t, std::less<>> sourceRates;
    for (const auto& asset : before.assets) sourceRates.emplace(asset.id, asset.sampleRate);
    std::vector<Clip> kept;
    kept.reserve(candidate.clips.size() + 8);
    std::set<std::string, std::less<>> usedIds;
    collectIds(before, usedIds);

    for (const auto& clip : before.clips) {
        const auto ranges = validRanges.find(clip.trackId);
        if (clip.assetId.empty() || ranges == validRanges.end()) {
            kept.push_back(clip);
            continue;
        }
        FrameRange original;
        if (!frameRangeForClip(clip, clock, original)) {
            error = "Punch cannot safely inspect an existing audio clip's timeline range.";
            return false;
        }
        std::vector<FrameRange> remainders;
        std::uint64_t cursor = original.start;
        bool touched = false;
        for (const auto& valid : ranges->second) {
            if (valid.end <= original.start || valid.start >= original.end) continue;
            touched = true;
            const auto cutStart = std::max(valid.start, original.start);
            const auto cutEnd = std::min(valid.end, original.end);
            if (cutStart > cursor) remainders.push_back({cursor, cutStart});
            cursor = std::max(cursor, cutEnd);
        }
        if (!touched) {
            kept.push_back(clip);
            continue;
        }
        if (cursor < original.end) remainders.push_back({cursor, original.end});
        if (remainders.empty()) continue;
        if (clip.loop) {
            error = "Punch overlaps a looping source whose original loop period cannot be preserved by an exact split. Render/flatten that loop or move the punch range before arming.";
            return false;
        }

        const auto rateIt = sourceRates.find(clip.assetId);
        if (rateIt == sourceRates.end() || rateIt->second == 0) {
            error = "Punch cannot preserve an overlapping clip with missing source-rate metadata.";
            return false;
        }
        const auto asset = std::find_if(before.assets.begin(), before.assets.end(),
            [&](const Asset& value) { return value.id == clip.assetId; });
        if (asset == before.assets.end()) {
            error = "Punch cannot preserve an overlapping clip whose asset is missing.";
            return false;
        }
        const std::uint64_t originalSourceEnd = clip.sourceEndFrame == 0
            ? asset->frames : clip.sourceEndFrame;
        if (clip.sourceStartFrame >= originalSourceEnd || originalSourceEnd > asset->frames) {
            error = "Punch cannot preserve an overlapping clip with an invalid source range.";
            return false;
        }

        for (std::size_t pieceIndex = 0; pieceIndex < remainders.size(); ++pieceIndex) {
            const auto piece = remainders[pieceIndex];
            Clip preserved = clip;
            std::uint64_t sourceStart = clip.sourceStartFrame;
            std::uint64_t sourceEnd = originalSourceEnd;
            if (piece.start > original.start) {
                const auto phase = sourceFrameAt(piece.start, original.start, clip.sourceStartFrame,
                                                 rateIt->second, before.sampleRate);
                if (!phase) {
                    error = "Punch split would change this clip's sample phase. Shorten or move the punch boundary to an exact source-frame phase, then retry.";
                    return false;
                }
                sourceStart = *phase;
            }
            if (piece.end < original.end) {
                const auto phase = sourceFrameAt(piece.end, original.start, clip.sourceStartFrame,
                                                 rateIt->second, before.sampleRate);
                if (!phase) {
                    error = "Punch split would change this clip's sample phase. Shorten or move the punch boundary to an exact source-frame phase, then retry.";
                    return false;
                }
                // Keep the original right interpolation neighbour on the last
                // retained sample; the timeline interval itself still ends at
                // the exact punch boundary.
                sourceEnd = std::min(originalSourceEnd,
                    *phase < originalSourceEnd ? *phase + 1U : *phase);
            }
            if (sourceStart >= sourceEnd) continue;
            preserved.sourceStartFrame = sourceStart;
            preserved.sourceEndFrame = sourceEnd;
            if (!setClipFrameInterval(preserved, piece, clip, original, clock)) {
                error = "Punch split cannot be represented by the current project timeline clock.";
                return false;
            }
            if (pieceIndex != 0) {
                preserved.id = makeId("clip");
                usedIds.insert(preserved.id);
            }
            kept.push_back(std::move(preserved));
        }
    }
    candidate.clips = std::move(kept);
    return true;
}

[[nodiscard]] std::optional<std::string> validateArbitraryPunchPhases(
    const Project& project, const std::set<std::string, std::less<>>& routeIds,
    FrameRange requested, const TimelineClock& clock) {
    for (const auto& clip : project.clips) {
        if (clip.assetId.empty() || !routeIds.contains(clip.trackId)) continue;
        FrameRange range;
        if (!frameRangeForClip(clip, clock, range))
            return "Punch cannot safely inspect an overlapping audio clip's timeline range.";
        if (range.end <= requested.start || range.start >= requested.end) continue;
        if (clip.loop)
            return "Punch may be interrupted at any frame, but an overlapping looped source cannot retain its exact period after split. Render/flatten it or move the punch range before arming.";
        const auto asset = std::find_if(project.assets.begin(), project.assets.end(),
            [&](const Asset& value) { return value.id == clip.assetId; });
        if (asset == project.assets.end() || asset->sampleRate == 0 || project.sampleRate == 0)
            return "Punch overlaps a clip with missing source-rate metadata; relink or repair it before arming.";
        const auto divisor = std::gcd(asset->sampleRate, project.sampleRate);
        if (project.sampleRate / divisor > 1U) {
            return "Punch may be interrupted at any frame, but an overlapping " +
                std::to_string(asset->sampleRate) + " Hz source in a " +
                std::to_string(project.sampleRate) +
                " Hz project has non-integral split phases. Convert the source to the project rate or move the punch range before arming.";
        }
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<std::string> assetFrameBudgetError(
    const Project& project, std::uint64_t additionalFrames) {
    const AssetLoadOptions limits{};
    std::uint64_t total = 0;
    for (const auto& asset : project.assets) {
        const std::uint64_t frames = asset.frames == 0
            ? limits.maxFramesPerAsset : asset.frames;
        if (frames > limits.maxFramesPerAsset)
            return "An existing project asset exceeds Session's per-asset PCM frame limit; repair or replace it before recording.";
        if (frames > limits.maxTotalFrames - total)
            return "Existing project assets exceed Session's total PCM frame limit; remove or consolidate assets before recording.";
        total += frames;
    }
    if (additionalFrames > limits.maxTotalFrames - total)
        return "This take could exceed Session's 100,000,000-frame decoded-asset budget. Shorten the range or use fewer distinct input routes before arming.";
    return std::nullopt;
}
[[nodiscard]] nlohmann::json takeProvenance(const AudioTakeReport& report,
                                             std::size_t routeIndex,
                                             bool partial, bool recovered,
                                             bool ownsGapMetadata,
                                             std::string_view gapMetadataOwner) {
    nlohmann::json result{{"take_id", report.takeId}, {"reason", takeReasonName(report.reason)},
                          {"partial", partial}, {"recovered", recovered},
                          {"route_index", routeIndex}, {"gap_count", report.gaps.size()},
                          {"gap_metadata_ref", std::string(gapMetadataOwner)},
                          {"unknown_residual", report.unknownResidual},
                          {"dropped_frames", report.droppedFrames},
                          {"requested_start_frame", report.requestedRange.startFrame},
                          {"requested_end_frame", report.requestedRange.endFrame},
                          {"actual_start_frame", report.actualRange.startFrame},
                          {"actual_end_frame", report.actualRange.endFrame}};
    if (ownsGapMetadata) {
        nlohmann::json routes = nlohmann::json::array();
        for (const auto& route : report.routes) routes.push_back(route.trackId);
        result["routes"] = std::move(routes);
        nlohmann::json gaps = nlohmann::json::array();
        for (const auto& gap : report.gaps) {
            gaps.push_back({{"start_frame", gap.startFrame}, {"end_frame", gap.endFrame},
                            {"route_mask", gap.routeMask}, {"reason", gapReasonName(gap.reason)},
                            {"exact", gap.exact}});
        }
        result["gaps"] = std::move(gaps);
    }
    if (report.residualFromFrame) result["residual_from_frame"] = *report.residualFromFrame;
    return result;
}

[[nodiscard]] bool recoveredReport(const AudioTakeReport& report) noexcept;

[[nodiscard]] AudioTakeSummary summarize(const AudioTakeReport& report) {
    AudioTakeSummary summary;
    summary.takeId = report.takeId;
    summary.projectId = report.projectId;
    summary.sessionIdentity = report.sessionIdentity;
    summary.branch = report.branch;
    summary.expectedHead = report.expectedHead;
    summary.sessionEpoch = report.sessionEpoch;
    summary.mode = report.mode;
    summary.requestedRange = report.requestedRange;
    summary.actualRange = report.actualRange;
    summary.state = report.state;
    summary.reason = report.reason;
    summary.sampleRate = report.sampleRate;
    summary.capturedFrames = report.capturedFrames;
    summary.droppedFrames = report.droppedFrames;
    summary.partial = isPartial(report);
    summary.recovered = recoveredReport(report);
    summary.routes = report.routes;
    summary.gaps = report.gaps;
    summary.unknownResidual = report.unknownResidual;
    summary.residualFromFrame = report.residualFromFrame;
    return summary;
}

[[nodiscard]] std::string acceptedLabel(std::string_view takeId) {
    return "Accept audio take " + std::string(takeId);
}


[[nodiscard]] std::optional<std::filesystem::path> createStagingDirectory(
    const std::filesystem::path& root,
    const std::function<std::string(std::string_view)>& makeId) {
    for (std::size_t attempt = 0; attempt < 8; ++attempt) {
        const auto path = root / (".session-take-stage-" + makeId("take"));
        std::error_code error;
        const bool created = std::filesystem::create_directory(path, error);
        if (created) return path;
        if (error && error != std::errc::file_exists) return std::nullopt;
    }
    return std::nullopt;
}

[[nodiscard]] bool recoveredReport(const AudioTakeReport& report) noexcept {
    return report.state == AudioTakeState::interrupted ||
        (report.reason != AudioTakeReason::none &&
         report.reason != AudioTakeReason::userStop &&
         report.reason != AudioTakeReason::rangeComplete);
}
} // namespace

std::optional<std::string> validate_audio_take_placement(
    const Project& project, const AudioTakeRequest& request) {
    std::string requestError;
    if (!AudioTakeRecorder::validate_request(request, project, requestError))
        return requestError.empty()
            ? std::optional<std::string>("The finite audio take request is invalid.")
            : std::optional<std::string>(std::move(requestError));
    if (request.projectId != project.id)
        return "The take request belongs to a different project snapshot.";
    if (request.expectedHead.empty() || request.expectedHead != project.revisionId)
        return "The take request is stale; refresh the project head before arming.";
    if (project.sampleRate == 0 || request.sampleRate != project.sampleRate)
        return "Audio take rate must match the project's absolute-frame rate.";
    if (request.sourceChannels == 0 || request.routes.empty() || request.routes.size() > 64)
        return "Select at least one valid input route, with no more than 64 routes.";
    if (request.mode != AudioTakeMode::record && request.mode != AudioTakeMode::punch)
        return "The requested audio take mode is unsupported.";

    std::set<std::string, std::less<>> routeIds;
    for (const auto& route : request.routes) {
        if (route.trackId.empty() || !routeIds.insert(route.trackId).second)
            return "Audio take routes must use distinct existing track IDs.";
        const auto track = std::find_if(project.tracks.begin(), project.tracks.end(),
            [&](const Track& item) { return item.id == route.trackId; });
        if (track == project.tracks.end() || track->kind != TrackKind::audio)
            return "Every audio take route must target an existing audio track.";
        if (route.inputLeftChannel >= request.sourceChannels ||
            (route.inputRightChannel && *route.inputRightChannel >= request.sourceChannels))
            return "An audio take route selects a channel outside the configured source.";
    }
    std::set<std::pair<std::uint8_t, std::optional<std::uint8_t>>> uniqueInputMaps;
    for (const auto& route : request.routes)
        uniqueInputMaps.emplace(route.inputLeftChannel, route.inputRightChannel);
    const std::uint64_t requestedFrames = request.endFrame - request.startFrame;
    if (uniqueInputMaps.size() != 0 &&
        requestedFrames > std::numeric_limits<std::uint64_t>::max() / uniqueInputMaps.size())
        return "The take's route-frame estimate overflows the decoded-asset budget.";
    const std::uint64_t potentialNewFrames =
        requestedFrames * static_cast<std::uint64_t>(uniqueInputMaps.size());
    if (request.routes.size() != 0 &&
        requestedFrames > kMaximumRoutedFrames / request.routes.size())
        return "This take could exceed the bounded private routed-PCM frame budget. Shorten the range or route fewer tracks before arming.";
    if (const auto budget = assetFrameBudgetError(project, potentialNewFrames)) return budget;
    if (potentialNewFrames > kMaximumTakeFrames)
        return "This take could exceed Session's 20,000,000 unique routed-PCM frame limit. Shorten the range or use fewer distinct input routes before arming.";

    if (request.mode != AudioTakeMode::punch) return std::nullopt;
    try {
        TimelineClock clock(project, project.sampleRate);
        const FrameRange requested{request.startFrame, request.endFrame};
        if (const auto unsupported = validateArbitraryPunchPhases(project, routeIds,
                                                                  requested, clock))
            return unsupported;
        std::map<std::string, std::vector<FrameRange>, std::less<>> validRanges;
        for (const auto& route : request.routes)
            validRanges[route.trackId].push_back(requested);
        Project candidate = project;
        std::set<std::string, std::less<>> generatedIds;
        collectIds(project, generatedIds);
        std::uint64_t nextId = 0;
        const auto makeId = [&generatedIds, &nextId](std::string_view prefix) {
            while (true) {
                std::string id = "audio-preflight-" + std::string(prefix) + "-" +
                    std::to_string(nextId++);
                if (generatedIds.insert(id).second) return id;
            }
        };
        std::string error;
        if (!applyPunchPreflight(candidate, project, validRanges, clock, error, makeId))
            return error;
    } catch (const std::exception&) {
        return "The current tempo map cannot safely represent the requested punch placement.";
    } catch (...) {
        return "The requested punch placement could not be validated safely.";
    }
    return std::nullopt;
}



AudioTakeListResult Session::listRecoverableAudioTakes(const ClientContext& client,
                                                       std::string_view branchName) const {
    impl_->requireOwnerThread();
    AudioTakeListResult result;
    try {
        if (!client.trustedUser) {
            result.code = "PERMISSION_DENIED";
            result.message = "audio take recovery requires a trusted Studio user";
            return result;
        }
        const std::string branch = impl_->resolveBranch(branchName, client);
        if (!impl_->canRead(client, branch)) {
            result.code = "PERMISSION_DENIED";
            result.message = "client cannot inspect takes for this branch";
            return result;
        }
        const auto project = impl_->repository->projectMetadata();
        const auto recovery = recoverReports(impl_->repository->root(), project.projectId);
        for (const auto& report : recovery.takes) {
            if (report.projectId != project.projectId || report.branch != branch ||
                (report.state != AudioTakeState::finalized &&
                 report.state != AudioTakeState::interrupted)) continue;
            result.takes.push_back(summarize(report));
        }
        for (const auto& diagnostic : recovery.diagnostics)
            result.diagnostics.push_back({diagnostic.takeId, diagnostic.message});
        std::sort(result.takes.begin(), result.takes.end(),
                  [](const AudioTakeSummary& a, const AudioTakeSummary& b) {
                      return a.takeId < b.takeId;
                  });
        result.ok = true;
        if (!result.diagnostics.empty()) {
            result.code = "TAKE_STORE_PARTIAL";
            result.message = "Some private recovery entries could not be verified.";
        }
    } catch (const std::exception&) {
        result.code = "TAKE_STORE_UNAVAILABLE";
        result.message = "the project's private audio take store could not be inspected";
    } catch (...) {
        result.code = "TAKE_STORE_UNAVAILABLE";
        result.message = "the project's private audio take store could not be inspected";
    }
    return result;
}

SessionResult Session::discardAudioTake(const ClientContext& client,
                                        const AudioTakeDiscard& request) {
    impl_->requireOwnerThread();
    const auto finish = [this](SessionResult result) {
        impl_->notifyPending();
        return result;
    };
    std::string branch;
    try {
        if (!client.trustedUser) return finish(failure(
            "PERMISSION_DENIED", "discarding a take requires a trusted Studio user"));
        if (request.takeId.empty() || request.projectId.empty() || request.branch.empty() ||
            request.expectedHead.empty()) return finish(failure(
                "INVALID_REQUEST", "take ID, project, branch, and current expected head are required"));
        branch = impl_->resolveBranch(request.branch, client);
        if (!impl_->canWrite(client, branch)) return finish(failure(
            "PERMISSION_DENIED", "client cannot discard takes for this branch", branch));
        const auto metadata = impl_->repository->projectMetadata();
        if (request.projectId != metadata.projectId) return finish(failure(
            "STALE_TAKE", "take belongs to a different project", branch));
        const auto head = impl_->repository->head(branch).headRevision;
        if (request.expectedHead != head) return finish(failure(
            "STALE_REVISION", "discard confirmation is stale; refresh the branch before retrying",
            branch, head));
        const std::string reportBase = request.takeBaseRevision.empty()
            ? request.expectedHead : request.takeBaseRevision;
        const auto recovery = recoverReports(impl_->repository->root(), metadata.projectId);
        bool ambiguous = false;
        const auto report = findReport(recovery.takes, request.takeId, request.projectId,
            request.sessionIdentity, request.sessionEpoch, branch, reportBase, ambiguous);
        if (ambiguous) return finish(failure(
            "AMBIGUOUS_TAKE", "private take store returned a duplicate take identity", branch, head));
        if (!report) {
            if (const auto* diagnostic = diagnosticForTake(recovery, request.takeId))
                return finish(failure("TAKE_UNAVAILABLE", diagnostic->message, branch, head));
            if (const auto* diagnostic = rootDiagnostic(recovery))
                return finish(failure("TAKE_STORE_UNAVAILABLE", diagnostic->message, branch, head));
            return finish(failure(
                "STALE_TAKE", "take identity no longer matches the selected project and branch",
                branch, head));
        }
        auto storage = make_audio_take_storage(impl_->repository->root());
        std::string error;
        if (!storage->discard(metadata.projectId, request.takeId, error)) return finish(failure(
            "TAKE_DISCARD_FAILED", "the private take could not be safely discarded", branch, head));
        SessionResult result;
        result.ok = true;
        result.branch = branch;
        result.revisionId = head;
        return finish(std::move(result));
    } catch (const std::exception&) {
        return finish(failure("TAKE_STORE_UNAVAILABLE",
            "the project's private audio take store could not be accessed", branch));
    } catch (...) {
        return finish(failure("TAKE_STORE_UNAVAILABLE",
            "the project's private audio take store could not be accessed", branch));
    }
}

SessionResult Session::acceptAudioTake(const ClientContext& client,
                                       const AudioTakeAcceptance& request) {
    impl_->requireOwnerThread();
    const auto finish = [this](SessionResult result) {
        impl_->notifyPending();
        return result;
    };
    std::string branch;
    try {
        if (!client.trustedUser) return finish(failure(
            "PERMISSION_DENIED", "accepting a take requires a trusted Studio user"));
        if (request.takeId.empty() || request.projectId.empty() || request.branch.empty() ||
            request.expectedHead.empty()) return finish(failure(
                "INVALID_REQUEST", "take ID, project, branch, and expected head are required"));
        branch = impl_->resolveBranch(request.branch, client);
        if (!impl_->canWrite(client, branch)) return finish(failure(
            "PERMISSION_DENIED", "client cannot accept takes for this branch", branch));
        const auto metadata = impl_->repository->projectMetadata();
        if (request.projectId != metadata.projectId) return finish(failure(
            "STALE_TAKE", "take belongs to a different project", branch));
        Project before = impl_->loadAuthorized(client, branch);
        if (before.revisionId != request.expectedHead) return finish(failure(
            "STALE_REVISION", "take acceptance view is stale; refresh the branch before retrying",
            branch, before.revisionId));

        auto storage = make_audio_take_storage(impl_->repository->root());
        auto* privateStorage = dynamic_cast<recording::AudioTakeStorageImpl*>(storage.get());
        recording::AudioTakeRecoveryResult recovery;
        if (privateStorage) {
            recovery = privateStorage->recover_with_diagnostics(metadata.projectId);
        } else {
            std::string storeError;
            recovery.takes = storage->recover(metadata.projectId, storeError);
            if (!storeError.empty()) recovery.diagnostics.push_back({std::nullopt,
                "The project's private take store could not be fully verified."});
        }
        bool ambiguous = false;
        auto foundReport = findReport(recovery.takes, request.takeId, request.projectId,
            request.sessionIdentity, request.sessionEpoch, branch, request.expectedHead, ambiguous);
        if (ambiguous) return finish(failure(
            "AMBIGUOUS_TAKE", "private take store returned a duplicate take identity",
            branch, before.revisionId));
        if (!foundReport) {
            if (const auto* diagnostic = diagnosticForTake(recovery, request.takeId))
                return finish(failure("TAKE_UNAVAILABLE", diagnostic->message,
                    branch, before.revisionId));
            if (const auto* diagnostic = rootDiagnostic(recovery))
                return finish(failure("TAKE_STORE_UNAVAILABLE", diagnostic->message,
                    branch, before.revisionId));
            return finish(failure(
                "STALE_TAKE", "take identity no longer matches the selected project, branch, and head",
                branch, before.revisionId));
        }
        AudioTakeReport report = std::move(*foundReport);
        const bool wasInterrupted = report.state == AudioTakeState::interrupted;
        const bool wasRecovered = recoveredReport(report);
        if (wasRecovered && !request.acceptRecovered) return finish(failure(
            "RECOVERY_CONFIRMATION_REQUIRED", "explicit recovered-take confirmation is required",
            branch, before.revisionId));

        if (wasInterrupted) {
            if (!privateStorage) return finish(failure(
                "TAKE_RECOVERY_UNAVAILABLE", "private take storage does not support explicit settling",
                branch, before.revisionId));
            std::string settleError;
            if (!privateStorage->settle(metadata.projectId, report.takeId, report, settleError)) {
                return finish(failure("TAKE_RECOVERY_FAILED",
                    "the interrupted take could not be safely settled; no project change was made",
                    branch, before.revisionId));
            }
        }
        if (!exactIdentity(report, request.takeId, request.projectId,
                           request.sessionIdentity, request.sessionEpoch,
                           branch, request.expectedHead)) return finish(failure(
            "STALE_TAKE", "settled take identity changed; no project change was made",
            branch, before.revisionId));

        std::string validationError;
        if (!validReport(report, before, validationError)) return finish(failure(
            "INVALID_TAKE_REPORT", std::move(validationError), branch, before.revisionId));
        const bool partial = isPartial(report);
        if (partial && !request.acceptPartial) return finish(failure(
            "PARTIAL_CONFIRMATION_REQUIRED", "explicit partial-take confirmation is required",
            branch, before.revisionId));
        if (report.files.empty()) return finish(failure(
            "EMPTY_TAKE", "the take contains no verified PCM spans to accept", branch, before.revisionId));

        Project candidate = before;
        std::set<std::string, std::less<>> usedIds;
        collectIds(candidate, usedIds);
        const auto makeUniqueId = [this, &usedIds](std::string_view prefix) {
            for (std::size_t attempt = 0; attempt < 1'000'000; ++attempt) {
                auto id = impl_->newId(prefix);
                if (usedIds.insert(id).second) return id;
            }
            throw std::runtime_error("project object IDs are exhausted");
        };
        const std::uint32_t projectRate = before.sampleRate;
        TimelineClock clock(before, projectRate);
        if (report.mode == AudioTakeMode::punch) {
            std::string punchError;
            const auto validRanges = validRangesByTrack(report);
            if (!applyPunchPreflight(candidate, before, validRanges, clock,
                                     punchError, makeUniqueId)) return finish(failure(
                "PUNCH_SPLIT_UNSUPPORTED", std::move(punchError), branch, before.revisionId));
        }

        const auto projectRoot = impl_->repository->root();
        StagedDirectory staging;
        const auto ensureStaging = [&]() -> const std::filesystem::path& {
            if (staging.path.empty()) {
                const auto created = createStagingDirectory(projectRoot, makeUniqueId);
                if (!created) throw std::runtime_error("could not create private take staging storage");
                staging.path = *created;
            }
            return staging.path;
        };

        std::map<std::string, std::vector<AudioTakeFileMetadata>, std::less<>> filesByTrack;
        for (const auto& file : report.files) filesByTrack[file.trackId].push_back(file);

        std::set<std::string, std::less<>> committedAssetIds;
        std::vector<std::string> committedClipIds;
        std::vector<std::string> committedTrackIds;
        std::map<std::string, std::size_t, std::less<>> routeIndex;
        for (std::size_t index = 0; index < report.routes.size(); ++index)
            routeIndex.emplace(report.routes[index].trackId, index);
        std::size_t stagedGroupIndex = 0;
        std::string gapMetadataOwner;
        for (const auto& route : report.routes) {
            const auto trackFiles = filesByTrack.find(route.trackId);
            if (trackFiles == filesByTrack.end()) continue;
            auto& files = trackFiles->second;
            const auto& trackId = route.trackId;
            std::sort(files.begin(), files.end(), [](const AudioTakeFileMetadata& a,
                                                     const AudioTakeFileMetadata& b) {
                return a.startFrame < b.startFrame ||
                    (a.startFrame == b.startFrame && a.endFrame < b.endFrame);
            });
            struct Group {
                std::uint64_t start{};
                std::uint64_t end{};
                std::vector<Stereo> samples;
                std::string singleHash;
                std::filesystem::path singlePath;
            } group;
            const auto commitGroup = [&](Group& value) {
                if (value.samples.empty() || value.start >= value.end ||
                    value.samples.size() != value.end - value.start)
                    throw std::runtime_error("recovered audio group has an inconsistent timeline range");
                AssetInfo assetInfo;
                if (!value.singleHash.empty()) {
                    assetInfo.sha256 = value.singleHash;
                    assetInfo.path = value.singlePath;
                } else {
                    const auto& directory = ensureStaging();
                    const auto outputPath = directory / ("group-" + std::to_string(stagedGroupIndex++) + ".wav");
                    WavOptions options;
                    options.sampleRate = report.sampleRate;
                    options.encoding = WavEncoding::float32;
                    options.maxFrames = value.end - value.start;
                    auto writer = WavWriter::open(outputPath, options);
                    if (!writer) throw std::runtime_error(writer.error().message);
                    auto written = writer->write(value.samples);
                    if (!written) throw std::runtime_error(written.error().message);
                    auto closed = writer->close();
                    if (!closed) throw std::runtime_error(closed.error().message);
                    assetInfo = impl_->repository->importAsset(outputPath);
                    if (!impl_->repository->verifyAsset(assetInfo.sha256))
                        throw std::runtime_error("combined take asset failed managed hash verification");
                }
                const session_detail::AudioMetadata audioMetadata{
                    report.sampleRate, 2, value.end - value.start};
                const auto incoming = makeAsset({}, assetInfo.sha256, "audio/wav", audioMetadata);
                std::string assetError;
                const auto assetId = addOrReuseAsset(candidate, incoming,
                    [&] { return makeUniqueId("asset"); }, &assetError);
                if (assetId.empty()) throw std::runtime_error(assetError.empty()
                    ? "take asset could not be added to the candidate" : assetError);
                committedAssetIds.insert(assetId);

                const auto startTime = clock.time_at_frame(value.start);
                const auto endTime = clock.time_at_frame(value.end);
                if (!startTime || !endTime || *endTime <= *startTime)
                    throw std::runtime_error("take span cannot be represented by the project timeline clock");
                Clip clip;
                clip.id = makeUniqueId("clip");
                clip.trackId = trackId;
                clip.start = *startTime;
                clip.length = *endTime - *startTime;
                clip.timebase = ClipTimebase::absolute;
                clip.assetId = assetId;
                clip.sourceStartFrame = 0;
                clip.sourceEndFrame = value.end - value.start;
                clip.absoluteFrameAnchor = value.start;
                clip.absoluteDurationFrames = value.end - value.start;
                const auto route = routeIndex.find(trackId);
                if (route == routeIndex.end()) throw std::runtime_error("take file has no stable route index");
                if (gapMetadataOwner.empty()) gapMetadataOwner = clip.id;
                clip.extensions.rawValues["audio_take_provenance"] =
                    takeProvenance(report, route->second, partial, wasRecovered,
                                   clip.id == gapMetadataOwner, gapMetadataOwner).dump();
                committedClipIds.push_back(clip.id);
                committedTrackIds.push_back(trackId);
                candidate.clips.push_back(std::move(clip));
                value = {};
            };

            for (const auto& file : files) {
                const auto sourcePath = verifiedTakePath(projectRoot, file.relativePath, report.takeId);
                if (!sourcePath) return finish(failure(
                    "TAKE_SOURCE_INVALID", "a private take segment path is missing, unsafe, or changed",
                    branch, before.revisionId));
                const auto importedSource = impl_->repository->importAsset(*sourcePath);
                if (importedSource.sha256 != file.sha256 ||
                    !impl_->repository->verifyAsset(file.sha256)) return finish(failure(
                        "TAKE_SOURCE_HASH_MISMATCH", "a private take segment no longer matches its verified hash",
                        branch, before.revisionId));
                DecodeOptions decodeOptions;
                decodeOptions.targetSampleRate = 0;
                decodeOptions.maxFrames = kMaximumTakeFrames;
                auto decoded = decode_audio_file(impl_->repository->assetPath(file.sha256), decodeOptions);
                if (!decoded || decoded->sampleRate != report.sampleRate ||
                    decoded->sourceSampleRate != report.sampleRate || decoded->sourceChannels != 2 ||
                    decoded->sourceFrames != file.frames || decoded->samples.size() != file.frames) {
                    return finish(failure("TAKE_SOURCE_MISMATCH",
                        "a verified take segment has an unexpected sample rate, channel count, or frame range",
                        branch, before.revisionId));
                }
                if (group.samples.empty()) {
                    group.start = file.startFrame;
                    group.end = file.endFrame;
                    group.samples = std::move(decoded->samples);
                    group.singleHash = importedSource.sha256;
                    group.singlePath = importedSource.path;
                    continue;
                }
                if (file.startFrame == group.end &&
                    file.frames <= kMaximumTakeFrames - group.samples.size()) {
                    group.end = file.endFrame;
                    group.samples.insert(group.samples.end(),
                                         decoded->samples.begin(), decoded->samples.end());
                    group.singleHash.clear();
                    group.singlePath.clear();
                    continue;
                }
                commitGroup(group);
                group.start = file.startFrame;
                group.end = file.endFrame;
                group.samples = std::move(decoded->samples);
                group.singleHash = importedSource.sha256;
                group.singlePath = importedSource.path;
            }
            commitGroup(group);
        }
        if (const auto budget = assetFrameBudgetError(candidate, 0)) return finish(failure(
            "TAKE_MEDIA_BUDGET", *budget, branch, before.revisionId));

        std::string assetLoadError;
        [[maybe_unused]] const auto pcmOwner = impl_->loadAssets(candidate, &assetLoadError);
        if (!pcmOwner) return finish(failure("UNRESOLVED_DEPENDENCY",
            "take candidate assets could not be decoded: " + assetLoadError,
            branch, before.revisionId));

        auto result = impl_->commitCandidate(client, branch, request.expectedHead,
            std::move(candidate), before, acceptedLabel(report.takeId));
        if (!result.ok) return finish(std::move(result));
        result.assetIds.assign(committedAssetIds.begin(), committedAssetIds.end());
        if (!committedClipIds.empty()) result.clipId = committedClipIds.front();
        if (!committedTrackIds.empty()) result.trackId = committedTrackIds.front();

        std::string discardError;
        if (!storage->discard(metadata.projectId, report.takeId, discardError)) {
            result.message = "Take committed, but private recovery bytes could not be reclaimed; its original pinned head prevents replay.";
        }
        return finish(std::move(result));
    } catch (const std::exception& error) {
        return finish(failure("AUDIO_TAKE_ACCEPT_FAILED",
            std::string("audio take acceptance failed without committing: ") + error.what(),
            branch));
    } catch (...) {
        return finish(failure("AUDIO_TAKE_ACCEPT_FAILED",
            "audio take acceptance failed without committing", branch));
    }
}

} // namespace divisi
