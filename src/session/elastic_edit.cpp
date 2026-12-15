#include "session_internal.hpp"
#include "assets_internal.hpp"

#include <divisi/elastic_edit.hpp>
#include <divisi/journal.hpp>
#include <divisi/media.hpp>
#include <divisi/timeline_clock.hpp>
#include <divisi/commands.hpp>

#include <nlohmann/json.hpp>

#include <chrono>
#include <array>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <cstddef>
#include <limits>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <stop_token>

#include <unistd.h>

namespace divisi {
using namespace session_detail;
namespace {

using Json = nlohmann::json;
constexpr std::string_view kProvenanceKey = "divisi.elastic_edit";
constexpr std::uint32_t kProvenanceVersion = 1;
constexpr std::uint64_t kMaxDecodedAssetFrames = 50'000'000;
constexpr std::uint64_t kMaxSourceFrames = 10'000'000;
constexpr std::uint64_t kMaxTargetFrames = 10'000'000;
constexpr std::uint64_t kMaxIntermediateFrames = 20'000'000;
constexpr std::uint32_t kMaxKnots = 64;

struct EditFault final : std::runtime_error {
    EditFault(std::string errorCode, std::string message)
        : std::runtime_error(std::move(message)), code(std::move(errorCode)) {}
    std::string code;
};

[[noreturn]] void reject(std::string code, std::string message) {
    throw EditFault(std::move(code), std::move(message));
}

[[nodiscard]] ElasticEditError as_error(const EditFault& fault) {
    return {fault.code, fault.what()};
}


[[nodiscard]] bool valid_hash(std::string_view hash) noexcept {
    if (hash.size() != 64) return false;
    for (const char ch : hash) {
        if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'))) return false;
    }
    return true;
}

[[nodiscard]] Json time_json(const MusicalTime& time) {
    return Json{{"numerator", time.numerator}, {"denominator", time.denominator}};
}

[[nodiscard]] MusicalTime parse_time(const Json& json) {
    return MusicalTime(json.at("numerator").get<std::int64_t>(),
                       json.at("denominator").get<std::int64_t>());
}
[[nodiscard]] Json optional_time_json(const std::optional<MusicalTime>& time) {
    return time ? time_json(*time) : Json(nullptr);
}

[[nodiscard]] Json clip_json(const Clip& clip, bool includeElasticProvenance) {
    Json extensions = Json::object();
    for (const auto& [key, raw] : clip.extensions.rawValues) {
        if (!includeElasticProvenance && key == kProvenanceKey) continue;
        // Preserve unknown extension text byte-for-byte rather than interpreting it.
        extensions[key] = raw;
    }
    return Json{
        {"id", clip.id}, {"track_id", clip.trackId},
        {"start", time_json(clip.start)}, {"length", time_json(clip.length)},
        {"timebase", clip.timebase == ClipTimebase::absolute ? "absolute" : "musical"},
        {"pattern_id", clip.patternId}, {"asset_id", clip.assetId},
        {"source_start_frame", clip.sourceStartFrame},
        {"source_end_frame", clip.sourceEndFrame}, {"loop", clip.loop},
        {"transpose", clip.transpose}, {"gain", clip.gain},
        {"source_offset", time_json(clip.sourceOffset)},
        {"absolute_frame_anchor", clip.absoluteFrameAnchor},
        {"absolute_duration_frames", clip.absoluteDurationFrames},
        {"extensions", std::move(extensions)},
    };
}

[[nodiscard]] bool same_elastic_clip_identity(const Clip& clip,
                                              const Json& persistedClip) {
    Json current = clip_json(clip, false);
    if (clip.timebase != ClipTimebase::absolute || !persistedClip.is_object() ||
        persistedClip.value("timebase", std::string{}) != "absolute") {
        return current == persistedClip;
    }
    Json expected = persistedClip;
    // Absolute clips' musical display coordinates are derived from their fixed
    // frame endpoints and may change when the tempo map changes.
    current.erase("start");
    current.erase("length");
    expected.erase("start");
    expected.erase("length");
    return current == expected;
}

[[nodiscard]] Clip clip_from_json(const Json& json) {
    Clip clip;
    clip.id = json.at("id").get<std::string>();
    clip.trackId = json.at("track_id").get<std::string>();
    clip.start = parse_time(json.at("start"));
    clip.length = parse_time(json.at("length"));
    const auto timebase = json.at("timebase").get<std::string>();
    if (timebase == "absolute") clip.timebase = ClipTimebase::absolute;
    else if (timebase == "musical") clip.timebase = ClipTimebase::musical;
    else reject("INVALID_PROVENANCE", "elastic source clip has an unknown timebase");
    clip.patternId = json.at("pattern_id").get<std::string>();
    clip.assetId = json.at("asset_id").get<std::string>();
    clip.sourceStartFrame = json.at("source_start_frame").get<std::uint64_t>();
    clip.sourceEndFrame = json.at("source_end_frame").get<std::uint64_t>();
    clip.loop = json.at("loop").get<bool>();
    clip.transpose = json.at("transpose").get<std::int32_t>();
    clip.gain = json.at("gain").get<double>();
    clip.sourceOffset = parse_time(json.at("source_offset"));
    clip.absoluteFrameAnchor = json.at("absolute_frame_anchor").get<std::uint64_t>();
    clip.absoluteDurationFrames = json.at("absolute_duration_frames").get<std::uint64_t>();
    for (auto it = json.at("extensions").begin(); it != json.at("extensions").end(); ++it) {
        clip.extensions.rawValues.emplace(it.key(), it.value().get<std::string>());
    }
    return clip;
}

[[nodiscard]] const Clip& require_clip(const Project& project, std::string_view clipId) {
    const auto found = std::find_if(project.clips.begin(), project.clips.end(),
        [&](const Clip& clip) { return clip.id == clipId; });
    if (found == project.clips.end()) reject("NOT_FOUND", "elastic edit clip does not exist in the authorized snapshot");
    return *found;
}

void require_unmasked_clip(const Clip& clip) {
    if (!clip.playbackMask.empty()) {
        reject("UNSUPPORTED_PLAYBACK_MASK",
               "elastic editing cannot bake a clip with take playback masks");
    }
}

[[nodiscard]] const Track& require_audio_track(const Project& project, std::string_view trackId) {
    const auto found = std::find_if(project.tracks.begin(), project.tracks.end(),
        [&](const Track& track) { return track.id == trackId; });
    if (found == project.tracks.end() || found->kind != TrackKind::audio) {
        reject("INVALID_EDIT", "elastic editing requires a clip on an audio track");
    }
    return *found;
}

[[nodiscard]] const Asset& require_asset(const Project& project, std::string_view assetId) {
    const auto found = std::find_if(project.assets.begin(), project.assets.end(),
        [&](const Asset& asset) { return asset.id == assetId; });
    if (found == project.assets.end()) reject("MISSING_SOURCE", "elastic source asset is absent from the snapshot");
    if (!valid_hash(found->contentHash) || found->uri != "assets/" + found->contentHash ||
        found->sampleRate == 0 || found->frames == 0 ||
        (found->channels != 1 && found->channels != 2)) {
        reject("UNSAFE_SOURCE", "elastic source must be a canonical managed audio asset with valid metadata");
    }
    return *found;
}

struct SourceDescription {
    Clip originalClip;
    std::string assetId;
    std::string originalAssetId;
    std::string contentHash;
    std::uint64_t startFrame{};
    std::uint64_t endFrame{};
    bool assetAlreadyRetained{false};
    std::optional<Json> previousProvenance;
};

[[nodiscard]] Json parse_provenance(const Clip& clip) {
    const auto found = clip.extensions.rawValues.find(kProvenanceKey);
    if (found == clip.extensions.rawValues.end()) return Json{};
    Json provenance;
    try {
        provenance = Json::parse(found->second);
    } catch (const std::exception&) {
        reject("INVALID_PROVENANCE", "elastic provenance is malformed; refusing a compounding edit or restore");
    }
    if (!provenance.is_object() || provenance.value("schema_version", 0U) != kProvenanceVersion) {
        reject("INVALID_PROVENANCE", "elastic provenance version is unsupported");
    }
    return provenance;
}

[[nodiscard]] std::optional<Json> maybe_provenance(const Clip& clip) {
    if (!clip.extensions.rawValues.contains(kProvenanceKey)) return std::nullopt;
    return parse_provenance(clip);
}

[[nodiscard]] SourceDescription resolve_source(const Project& project, const Clip& current) {
    SourceDescription source;
    if (const auto provenance = maybe_provenance(current)) {
        if (provenance->value("bake_mode", std::string{}) != "current-relative-tempo-absolute") {
            reject("INVALID_PROVENANCE", "elastic result is not a recognized current-relative tempo bake");
        }
        if (!provenance->contains("output_clip") ||
            !same_elastic_clip_identity(current, provenance->at("output_clip"))) {
            reject("ALTERED_ELASTIC_EDIT", "elastic result clip was changed after baking; refusing to compound it");
        }
        const std::string recordedOutputHash =
            provenance->at("output_content_hash").get<std::string>();
        const Asset& outputAsset = require_asset(project, current.assetId);
        if (outputAsset.contentHash != recordedOutputHash) {
            reject("ALTERED_ELASTIC_EDIT", "elastic result hash no longer matches its project asset metadata");
        }
        source.originalClip = clip_from_json(provenance->at("original_clip"));
        source.assetId = provenance->at("source_asset_id").get<std::string>();
        source.originalAssetId = provenance->contains("original_source_asset_id")
            ? provenance->at("original_source_asset_id").get<std::string>()
            : source.originalClip.assetId;
        source.contentHash = provenance->at("source_content_hash").get<std::string>();
        source.startFrame = provenance->at("source_start_frame").get<std::uint64_t>();
        source.endFrame = provenance->at("source_end_frame").get<std::uint64_t>();
        source.assetAlreadyRetained = provenance->value(
            "source_asset_retained", source.assetId != source.originalAssetId);
        source.previousProvenance = *provenance;
        if (source.originalClip.id != current.id ||
            source.originalClip.assetId != source.originalAssetId ||
            source.originalClip.sourceStartFrame != source.startFrame ||
            (source.originalClip.sourceEndFrame != 0 && source.originalClip.sourceEndFrame != source.endFrame)) {
            reject("INVALID_PROVENANCE", "elastic provenance does not match its preserved original clip");
        }
        if (source.originalClip.extensions.rawValues.contains(kProvenanceKey)) {
            reject("INVALID_PROVENANCE", "elastic provenance cannot recursively reference itself");
        }
    } else {
        source.originalClip = current;
        source.assetId = current.assetId;
        source.originalAssetId = current.assetId;
        source.startFrame = current.sourceStartFrame;
        source.endFrame = current.sourceEndFrame;
    }
    const Asset& asset = require_asset(project, source.assetId);
    if (source.contentHash.empty()) source.contentHash = asset.contentHash;
    if (source.contentHash != asset.contentHash) {
        reject("STALE_SOURCE_HASH", "preserved source asset hash no longer matches the project snapshot");
    }
    if (source.endFrame == 0) source.endFrame = asset.frames;
    if (source.startFrame >= source.endFrame || source.endFrame > asset.frames) {
        reject("INVALID_SOURCE_TRIM", "elastic source trim is empty or outside the original asset");
    }
    if (current.loop || source.originalClip.loop) {
        reject("UNSUPPORTED_LOOP", "looped audio clips are not stretchable; disable looping or render a finite source first");
    }
    if (!current.patternId.empty() || !source.originalClip.patternId.empty()) {
        reject("INVALID_EDIT", "elastic editing accepts normal audio clips, not pattern clips");
    }
    return source;
}

[[nodiscard]] std::uint64_t checked_frame_add(std::uint64_t start, std::uint64_t duration) {
    if (duration > std::numeric_limits<std::uint64_t>::max() - start) {
        reject("FRAME_OVERFLOW", "elastic target frame interval overflows uint64");
    }
    return start + duration;
}

[[nodiscard]] long double qn_value(const MusicalTime& time) {
    return static_cast<long double>(time.numerator) / static_cast<long double>(time.denominator);
}

[[nodiscard]] std::uint64_t project_frame_count(std::uint64_t sourceFrames,
                                                std::uint32_t sourceRate,
                                                std::uint32_t projectRate) {
    const auto scaled = TimelineClock::scale_frame(sourceFrames, sourceRate, projectRate);
    if (!scaled) reject("INVALID_SOURCE", "trimmed source duration cannot be represented at the project sample rate");
    return std::max<std::uint64_t>(1, *scaled);
}

[[nodiscard]] std::uint64_t current_start_frame(const Clip& clip, const TimelineClock& clock) {
    if (clip.timebase == ClipTimebase::absolute) return clip.absoluteFrameAnchor;
    try {
        return clock.frame_at(clip.start);
    } catch (const std::exception&) {
        reject("INVALID_CLIP_TIME", "audio clip start cannot be mapped by the current tempo map");
    }
}

[[nodiscard]] std::uint64_t current_end_frame(const Clip& clip, const TimelineClock& clock,
                                             std::uint64_t startFrame) {
    if (clip.timebase == ClipTimebase::absolute) {
        if (clip.absoluteDurationFrames == 0) reject("INVALID_CLIP_TIME", "absolute audio clip has no duration");
        return checked_frame_add(startFrame, clip.absoluteDurationFrames);
    }
    try {
        const auto endQn = clip.start + clip.length;
        const auto end = clock.frame_at(endQn);
        if (end <= startFrame) reject("INVALID_CLIP_TIME", "audio clip has an empty musical duration");
        return end;
    } catch (const EditFault&) {
        throw;
    } catch (const std::exception&) {
        reject("INVALID_CLIP_TIME", "audio clip end cannot be mapped by the current tempo map");
    }
}

[[nodiscard]] std::optional<MusicalTime> exact_time_at(const TimelineClock& clock,
                                                       std::uint64_t frame) {
    return clock.time_at_frame(frame);
}

[[nodiscard]] std::string mode_name(ElasticEditMode mode) {
    switch (mode) {
    case ElasticEditMode::fixedDuration: return "fixed-duration";
    case ElasticEditMode::durationRatio: return "duration-ratio";
    case ElasticEditMode::musicalDuration: return "musical-duration";
    }
    return "unknown";
}
[[nodiscard]] ElasticEditMode parse_mode(std::string_view mode) {
    if (mode == "fixed-duration") return ElasticEditMode::fixedDuration;
    if (mode == "duration-ratio") return ElasticEditMode::durationRatio;
    if (mode == "musical-duration") return ElasticEditMode::musicalDuration;
    reject("INVALID_PROVENANCE", "elastic provenance has an unknown target mode");
}

void check_limits(const elastic::Options& options) {
    if (options.maxSourceFrames == 0 || options.maxSourceFrames > kMaxSourceFrames ||
        options.maxTargetFrames == 0 || options.maxTargetFrames > kMaxTargetFrames ||
        options.maxIntermediateFrames == 0 || options.maxIntermediateFrames > kMaxIntermediateFrames ||
        options.maxKnots > kMaxKnots || options.timeout.count() <= 0 ||
        options.timeout > std::chrono::milliseconds{120'000} ||
        options.crossfadeMilliseconds > 1'000 ||
        options.contextFrames > kMaxSourceFrames) {
        reject("RESOURCE_LIMIT", "elastic options exceed fixed offline safety limits");
    }
}

[[nodiscard]] Json knot_json(const std::vector<elastic::FrameKnot>& knots);
[[nodiscard]] ElasticEditPlan build_plan(const Project& project,
                                         const ElasticEditRequest& request,
                                         const Clip& current,
                                         const SourceDescription& source,
                                         const Asset& sourceAsset) {
    if (request.branch.empty() || request.expectedHead.empty() ||
        request.expectedHead != project.revisionId) {
        reject("STALE_REVISION", "elastic preparation requires the exact authorized snapshot head");
    }
    if (request.clipId.empty() || current.id != request.clipId) {
        reject("INVALID_REQUEST", "elastic request clip identity is missing or inconsistent");
    }
    (void)require_audio_track(project, current.trackId);
    check_limits(request.limits);

    const std::uint32_t projectRate = project.sampleRate;
    if (projectRate == 0) reject("INVALID_PROJECT", "project sample rate must be positive");
    TimelineClock clock(project, projectRate);
    const std::uint64_t targetStart = current_start_frame(current, clock);
    const std::uint64_t currentEnd = current_end_frame(current, clock, targetStart);
    const std::uint64_t sourceCount = project_frame_count(
        source.endFrame - source.startFrame, sourceAsset.sampleRate, projectRate);
    if (sourceCount > request.limits.maxSourceFrames) {
        reject("RESOURCE_LIMIT", "trimmed source exceeds the configured elastic frame limit");
    }

    ElasticEditPlan plan;
    plan.mode = request.mode;
    plan.sampleRate = projectRate;
    plan.sourceAssetId = source.assetId;
    plan.sourceContentHash = source.contentHash;
    plan.sourceStartFrame = source.startFrame;
    plan.sourceEndFrame = source.endFrame;
    plan.sourceProjectFrames = sourceCount;
    plan.targetStartFrame = targetStart;
    std::optional<MusicalTime> musicalStartQn;
    std::optional<MusicalTime> musicalTargetQn;
    std::optional<MusicalTime> musicalEndQn;

    if (request.mode == ElasticEditMode::fixedDuration) {
        if (request.fixedDurationFrames == 0) reject("INVALID_DURATION", "fixed target duration must be positive");
        plan.targetEndFrame = checked_frame_add(targetStart, request.fixedDurationFrames);
    } else if (request.mode == ElasticEditMode::durationRatio) {
        if (!std::isfinite(request.durationRatio) ||
            request.durationRatio < 0.5 || request.durationRatio > 2.0) {
            reject("INVALID_RATIO", "duration ratio must be within the pitch-preserving range [0.5,2]");
        }
        const long double rounded = std::floor(static_cast<long double>(sourceCount) * request.durationRatio + 0.5L);
        if (!std::isfinite(rounded) || rounded < 1.0L ||
            rounded > static_cast<long double>(std::numeric_limits<std::uint64_t>::max())) {
            reject("INVALID_DURATION", "duration ratio produced an unrepresentable target length");
        }
        plan.targetEndFrame = checked_frame_add(targetStart, static_cast<std::uint64_t>(rounded));
    } else if (request.mode == ElasticEditMode::musicalDuration) {
        if (request.musicalDuration.numerator <= 0) {
            reject("INVALID_DURATION", "musical target duration must be a positive quarter-note span");
        }
        MusicalTime startQn;
        if (request.startQn) {
            startQn = *request.startQn;
        } else if (current.timebase == ClipTimebase::musical) {
            startQn = current.start;
        } else {
            const auto derived = exact_time_at(clock, targetStart);
            if (!derived) reject("UNKNOWN_MUSICAL_ANCHOR", "absolute clip start has no reversible musical frame anchor");
            startQn = *derived;
        }
        try {
            if (clock.frame_at(startQn) != targetStart) {
                reject("STALE_MUSICAL_ANCHOR", "musical start QN does not match the frozen clip's absolute frame anchor");
            }
            const MusicalTime endQn = startQn + request.musicalDuration;
            musicalStartQn = startQn;
            musicalTargetQn = request.musicalDuration;
            musicalEndQn = endQn;
            const std::uint64_t targetEnd = clock.frame_at(endQn);
            if (targetEnd <= targetStart) reject("INVALID_DURATION", "musical target maps to an empty project-frame interval");
            plan.targetEndFrame = targetEnd;
            const long double qnStart = qn_value(startQn);
            const long double qnSpan = qn_value(request.musicalDuration);
            if (!std::isfinite(qnStart) || !std::isfinite(qnSpan) || qnSpan <= 0.0L) {
                reject("INVALID_DURATION", "musical target duration is not finite");
            }
            for (const TempoPoint& tempo : clock.tempo_map()) {
                const long double knotQn = qn_value(tempo.at);
                if (!(knotQn > qnStart && knotQn < qnStart + qnSpan)) continue;
                const std::uint64_t targetKnot = clock.frame_at(tempo.at);
                const long double sourcePosition =
                    static_cast<long double>(sourceCount) * (knotQn - qnStart) / qnSpan;
                const auto sourceKnot = static_cast<std::uint64_t>(std::floor(sourcePosition + 0.5L));
                if (targetKnot <= plan.targetStartFrame || targetKnot >= plan.targetEndFrame ||
                    sourceKnot == 0 || sourceKnot >= sourceCount) {
                    reject("KNOT_RESOLUTION", "tempo change cannot be represented as a distinct interior source/target knot");
                }
                if (!plan.knots.empty() &&
                    (targetKnot <= plan.knots.back().targetFrame ||
                     sourceKnot <= plan.knots.back().sourceFrame)) {
                    reject("KNOT_RESOLUTION", "tempo changes are too dense to map to distinct source and target frames");
                }
                plan.knots.push_back({sourceKnot, targetKnot});
                if (plan.knots.size() > request.limits.maxKnots) {
                    reject("RESOURCE_LIMIT", "musical target has more interior tempo knots than the configured limit");
                }
            }
        } catch (const EditFault&) {
            throw;
        } catch (const std::exception&) {
            reject("INVALID_DURATION", "musical target endpoints cannot be represented by the current tempo map");
        }
    } else {
        reject("INVALID_MODE", "unknown elastic edit target mode");
    }

    const std::uint64_t targetDuration = plan.targetEndFrame - plan.targetStartFrame;
    if (targetDuration == 0 || targetDuration > request.limits.maxTargetFrames) {
        reject("RESOURCE_LIMIT", "elastic target duration is empty or exceeds the configured frame limit");
    }
    if (targetDuration > std::numeric_limits<std::uint64_t>::max() - plan.targetStartFrame) {
        reject("FRAME_OVERFLOW", "elastic target frame interval overflows uint64");
    }
    const auto mappedStartQn = clock.time_at_frame(plan.targetStartFrame);
    const auto mappedEndQn = clock.time_at_frame(plan.targetEndFrame);
    if (!mappedStartQn || !mappedEndQn) {
        reject("INVALID_TARGET_TIME", "absolute target endpoints cannot be represented on the current timeline");
    }
    plan.startQn = musicalStartQn.value_or(*mappedStartQn);
    plan.targetQn = musicalTargetQn;
    plan.endQn = musicalEndQn.value_or(*mappedEndQn);
    std::uint64_t previousSource = 0;
    std::uint64_t previousTarget = plan.targetStartFrame;
    const auto validateSegmentRatio = [&](std::uint64_t sourceEnd, std::uint64_t targetEnd) {
        if (sourceEnd <= previousSource || targetEnd <= previousTarget) {
            reject("KNOT_RESOLUTION", "stretch segment endpoints must be strictly increasing");
        }
        const long double ratio = static_cast<long double>(targetEnd - previousTarget) /
                                  static_cast<long double>(sourceEnd - previousSource);
        if (ratio < 0.5L || ratio > 2.0L) {
            reject("UNSUPPORTED_STRETCH_RATIO", "each stretch segment must be within the pitch-preserving processor limit [0.5,2]");
        }
        previousSource = sourceEnd;
        previousTarget = targetEnd;
    };
    for (const auto& knot : plan.knots) {
        validateSegmentRatio(knot.sourceFrame, knot.targetFrame);
    }
    validateSegmentRatio(sourceCount, plan.targetEndFrame);
    plan.identity = plan.knots.empty() && targetDuration == sourceCount;
    plan.noOp = false;
    if (current.timebase == ClipTimebase::absolute &&
        plan.targetStartFrame == current.absoluteFrameAnchor &&
        plan.targetEndFrame == currentEnd) {
        if (!source.assetAlreadyRetained) {
            plan.noOp = plan.identity &&
                sourceAsset.sampleRate == plan.sampleRate &&
                sourceAsset.channels == 2;
        } else if (source.previousProvenance) {
            const Json& previous = *source.previousProvenance;
            plan.noOp =
                previous.value("mode", std::string{}) == mode_name(plan.mode) &&
                previous.value("source_content_hash", std::string{}) == source.contentHash &&
                previous.value("source_start_frame", std::uint64_t{}) == plan.sourceStartFrame &&
                previous.value("source_end_frame", std::uint64_t{}) == plan.sourceEndFrame &&
                previous.value("source_project_frames", std::uint64_t{}) == plan.sourceProjectFrames &&
                previous.value("target_start_frame", std::uint64_t{}) == plan.targetStartFrame &&
                previous.value("target_end_frame", std::uint64_t{}) == plan.targetEndFrame &&
                previous.contains("start_qn") && previous.at("start_qn") == time_json(plan.startQn) &&
                previous.contains("target_qn") && previous.at("target_qn") == optional_time_json(plan.targetQn) &&
                previous.contains("end_qn") && previous.at("end_qn") == time_json(plan.endQn) &&
                previous.contains("knots") && previous.at("knots") == knot_json(plan.knots);
        }
    }
    return plan;
}

[[nodiscard]] std::vector<Stereo> trim_and_resample(const AudioBuffer& decoded,
                                                    std::uint64_t sourceStart,
                                                    std::uint64_t sourceEnd,
                                                    std::uint32_t targetRate,
                                                    std::uint64_t expectedFrames,
                                                    std::stop_token stop) {
    if (decoded.sampleRate == 0 || decoded.sampleRate != decoded.sourceSampleRate ||
        sourceStart >= sourceEnd || sourceEnd > decoded.samples.size() ||
        sourceEnd > decoded.sourceFrames) {
        reject("INVALID_SOURCE", "verified source PCM metadata does not match its original trim");
    }
    if (decoded.sampleRate == targetRate) {
        std::vector<Stereo> result;
        result.reserve(static_cast<std::size_t>(expectedFrames));
        for (std::uint64_t frame = sourceStart; frame < sourceEnd; ++frame) {
            if (((frame - sourceStart) & 0xffffU) == 0 && stop.stop_requested()) {
                reject("CANCELLED", "elastic source preparation was cancelled");
            }
            result.push_back(decoded.samples[static_cast<std::size_t>(frame)]);
        }
        return result;
    }
    std::vector<Stereo> result(static_cast<std::size_t>(expectedFrames));
    const std::uint64_t trimFrames = sourceEnd - sourceStart;
    const std::uint64_t lastAvailable = trimFrames - 1;
    const auto sampleAt = [&](std::uint64_t offset) -> Stereo {
        const std::uint64_t frame = sourceStart + std::min(offset, lastAvailable);
        return decoded.samples[static_cast<std::size_t>(frame)];
    };
    for (std::uint64_t out = 0; out < expectedFrames; ++out) {
        if ((out & 0xffffU) == 0 && stop.stop_requested()) {
            reject("CANCELLED", "elastic source resampling was cancelled");
        }
        const long double sourcePosition = static_cast<long double>(out) * decoded.sampleRate / targetRate;
        const auto floorPosition = static_cast<std::uint64_t>(std::floor(sourcePosition));
        const std::uint64_t first = std::min(floorPosition, lastAvailable);
        const std::uint64_t second = std::min(first + 1, lastAvailable);
        const float fraction = static_cast<float>(sourcePosition - std::floor(sourcePosition));
        const Stereo a = sampleAt(first);
        const Stereo b = sampleAt(second);
        result[static_cast<std::size_t>(out)] = {
            a.l + (b.l - a.l) * fraction,
            a.r + (b.r - a.r) * fraction,
        };
    }
    return result;
}

[[nodiscard]] std::string elastic_error_code(elastic::ErrorCode code) {
    switch (code) {
    case elastic::ErrorCode::cancelled: return "CANCELLED";
    case elastic::ErrorCode::unavailable: return "STRETCH_UNAVAILABLE";
    case elastic::ErrorCode::resource_limit: return "RESOURCE_LIMIT";
    case elastic::ErrorCode::deadline_exceeded: return "STRETCH_TIMEOUT";
    case elastic::ErrorCode::invalid_argument: return "INVALID_EDIT";
    case elastic::ErrorCode::invalid_output: return "STRETCH_INVALID_OUTPUT";
    case elastic::ErrorCode::process_failed: return "STRETCH_FAILED";
    case elastic::ErrorCode::io_error: return "STRETCH_IO_ERROR";
    }
    return "STRETCH_FAILED";
}

[[nodiscard]] Json knot_json(const std::vector<elastic::FrameKnot>& knots) {
    Json values = Json::array();
    for (const auto& knot : knots) {
        values.push_back(Json{{"source_frame", knot.sourceFrame}, {"target_frame", knot.targetFrame}});
    }
    return values;
}

[[nodiscard]] const Asset& require_verified_managed_asset(const Project& project,
                                                         Repository& repository,
                                                         std::string_view assetId,
                                                         std::string_view expectedHash) {
    const Asset& asset = require_asset(project, assetId);
    if (asset.contentHash != expectedHash || !repository.verifyAsset(asset.contentHash)) {
        reject("SOURCE_HASH_MISMATCH", "elastic source asset is missing or failed its SHA-256 verification");
    }
    return asset;
}

struct StagedWav final {
    std::filesystem::path directory;
    std::filesystem::path wav;
    explicit StagedWav(const std::filesystem::path& cacheDirectory) {
        std::string pattern = (cacheDirectory / "divisi-elastic-XXXXXX").string();
        std::vector<char> writable(pattern.begin(), pattern.end());
        writable.push_back('\0');
        char* created = ::mkdtemp(writable.data());
        if (created == nullptr) throw std::runtime_error("could not create private elastic staging directory");
        directory = created;
        wav = directory / "render.wav";
    }
    ~StagedWav() {
        std::error_code ignored;
        if (!directory.empty()) std::filesystem::remove_all(directory, ignored);
    }
    StagedWav(const StagedWav&) = delete;
    StagedWav& operator=(const StagedWav&) = delete;
};

} // namespace
std::expected<ElasticEditProvenance, ElasticEditError>
read_elastic_edit_provenance(const Clip& clip) {
    try {
        const auto provenance = maybe_provenance(clip);
        if (!provenance) {
            return std::unexpected(ElasticEditError{
                "NOT_AN_ELASTIC_BAKE", "clip has no reversible elastic-edit provenance"});
        }
        if (!provenance->contains("output_clip") ||
            !same_elastic_clip_identity(clip, provenance->at("output_clip"))) {
            reject("ALTERED_ELASTIC_EDIT", "elastic result clip no longer matches its persisted recipe");
        }
        ElasticEditProvenance recipe;
        recipe.schemaVersion = provenance->at("schema_version").get<std::uint32_t>();
        recipe.mode = parse_mode(provenance->at("mode").get<std::string>());
        recipe.sourceAssetId = provenance->at("source_asset_id").get<std::string>();
        recipe.originalSourceAssetId = provenance->value(
            "original_source_asset_id",
            clip_from_json(provenance->at("original_clip")).assetId);
        recipe.sourceContentHash = provenance->at("source_content_hash").get<std::string>();
        recipe.sourceSampleRate = provenance->at("source_sample_rate").get<std::uint32_t>();
        recipe.sourceChannels = provenance->at("source_channels").get<std::uint16_t>();
        recipe.sourceAssetFrames = provenance->at("source_asset_frames").get<std::uint64_t>();
        recipe.sourceStartFrame = provenance->at("source_start_frame").get<std::uint64_t>();
        recipe.sourceEndFrame = provenance->at("source_end_frame").get<std::uint64_t>();
        recipe.sourceProjectFrames = provenance->at("source_project_frames").get<std::uint64_t>();
        recipe.targetStartFrame = provenance->at("target_start_frame").get<std::uint64_t>();
        recipe.targetEndFrame = provenance->at("target_end_frame").get<std::uint64_t>();
        recipe.startQn = parse_time(provenance->at("start_qn"));
        recipe.endQn = parse_time(provenance->at("end_qn"));
        if (provenance->contains("target_qn") && !provenance->at("target_qn").is_null()) {
            recipe.targetQn = parse_time(provenance->at("target_qn"));
        }
        if (!provenance->at("knots").is_array()) {
            reject("INVALID_PROVENANCE", "elastic tempo knots must be an array");
        }
        for (const auto& knot : provenance->at("knots")) {
            recipe.knots.push_back({
                knot.at("source_frame").get<std::uint64_t>(),
                knot.at("target_frame").get<std::uint64_t>(),
            });
        }
        if (!valid_hash(recipe.sourceContentHash) ||
            recipe.sourceStartFrame >= recipe.sourceEndFrame ||
            recipe.sourceEndFrame > recipe.sourceAssetFrames ||
            recipe.sourceProjectFrames == 0 ||
            recipe.targetStartFrame >= recipe.targetEndFrame ||
            recipe.startQn.denominator <= 0 || recipe.endQn.denominator <= 0 ||
            (recipe.targetQn && recipe.targetQn->numerator <= 0)) {
            reject("INVALID_PROVENANCE", "elastic recipe contains invalid source, target, or QN metadata");
        }
        return recipe;
    } catch (const EditFault& fault) {
        return std::unexpected(as_error(fault));
    } catch (const std::exception& error) {
        return std::unexpected(ElasticEditError{"INVALID_PROVENANCE", error.what()});
    }
}

std::expected<bool, ElasticEditError> elastic_edit_recipe_is_stale(
    const Project& currentProject, const Clip& clip) {
    const auto recipeResult = read_elastic_edit_provenance(clip);
    if (!recipeResult) return std::unexpected(recipeResult.error());
    const ElasticEditProvenance& recipe = *recipeResult;
    try {
        const TimelineClock clock(currentProject);
        if (clock.frame_at(recipe.startQn) != recipe.targetStartFrame ||
            clock.frame_at(recipe.endQn) != recipe.targetEndFrame) {
            return true;
        }
        if (!recipe.targetQn) return !recipe.knots.empty();
        if (recipe.startQn + *recipe.targetQn != recipe.endQn) {
            return std::unexpected(ElasticEditError{
                "INVALID_PROVENANCE", "stored target QN does not match the saved musical endpoints"});
        }
        const long double qnStart = qn_value(recipe.startQn);
        const long double qnSpan = qn_value(*recipe.targetQn);
        std::vector<elastic::FrameKnot> mappedKnots;
        for (const TempoPoint& tempo : clock.tempo_map()) {
            const long double knotQn = qn_value(tempo.at);
            if (!(knotQn > qnStart && knotQn < qnStart + qnSpan)) continue;
            const long double sourcePosition =
                static_cast<long double>(recipe.sourceProjectFrames) *
                (knotQn - qnStart) / qnSpan;
            const auto sourceKnot = static_cast<std::uint64_t>(std::floor(sourcePosition + 0.5L));
            const std::uint64_t targetKnot = clock.frame_at(tempo.at);
            if (sourceKnot == 0 || sourceKnot >= recipe.sourceProjectFrames ||
                targetKnot <= recipe.targetStartFrame || targetKnot >= recipe.targetEndFrame ||
                (!mappedKnots.empty() &&
                 (sourceKnot <= mappedKnots.back().sourceFrame ||
                  targetKnot <= mappedKnots.back().targetFrame))) {
                return true;
            }
            mappedKnots.push_back({sourceKnot, targetKnot});
        }
        return mappedKnots != recipe.knots;
    } catch (const std::exception&) {
        return true;
    }
}

struct PreparedElasticEdit::Impl {
    ElasticEditPlan plan;
    std::string projectId;
    std::string branch;
    std::filesystem::path managedProjectRoot;
    std::string expectedHead;
    std::string clipId;
    std::string trackId;
    std::string frozenClipJson;
    Clip originalClip;
    std::string originalClipJson;
    std::string sourceAssetId;
    std::string sourceContentHash;
    std::string originalSourceAssetId;
    bool sourceAlreadyRetained{false};
    std::uint32_t sourceSampleRate{};
    std::uint16_t sourceChannels{};
    std::uint64_t sourceAssetFrames{};
    std::vector<Stereo> samples;
    elastic::Recipe recipe;
    std::string label;
};

PreparedElasticEdit::PreparedElasticEdit(std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}
PreparedElasticEdit::PreparedElasticEdit(PreparedElasticEdit&&) noexcept = default;
PreparedElasticEdit& PreparedElasticEdit::operator=(PreparedElasticEdit&&) noexcept = default;
PreparedElasticEdit::~PreparedElasticEdit() = default;
bool PreparedElasticEdit::valid() const noexcept { return static_cast<bool>(impl_); }
bool PreparedElasticEdit::no_op() const noexcept { return impl_ && impl_->plan.noOp; }
const ElasticEditPlan& PreparedElasticEdit::plan() const {
    if (!impl_) throw std::logic_error("prepared elastic edit is empty");
    return impl_->plan;
}

std::expected<ElasticEditPlan, ElasticEditError> plan_elastic_edit(
    const Project& authorizedSnapshot, const ElasticEditRequest& request) {
    try {
        const Clip& current = require_clip(authorizedSnapshot, request.clipId);
        require_unmasked_clip(current);
        SourceDescription source = resolve_source(authorizedSnapshot, current);
        const Asset& sourceAsset = require_asset(authorizedSnapshot, source.assetId);
        return build_plan(authorizedSnapshot, request, current, source, sourceAsset);
    } catch (const EditFault& fault) {
        return std::unexpected(as_error(fault));
    } catch (const std::exception& error) {
        return std::unexpected(ElasticEditError{"INVALID_EDIT", error.what()});
    }
}

ElasticEditResult prepare_elastic_edit(const Project& authorizedSnapshot,
                                       const std::filesystem::path& managedProjectRoot,
                                       const ElasticEditRequest& request,
                                       std::stop_token stop) {
    try {
        if (stop.stop_requested()) reject("CANCELLED", "elastic edit was cancelled before preparation");
        if (managedProjectRoot.empty() || !managedProjectRoot.is_absolute()) {
            reject("INVALID_ROOT", "elastic preparation requires the absolute managed project root");
        }
        const Clip& current = require_clip(authorizedSnapshot, request.clipId);
        require_unmasked_clip(current);
        SourceDescription source = resolve_source(authorizedSnapshot, current);
        const Asset& sourceAsset = require_asset(authorizedSnapshot, source.assetId);
        ElasticEditPlan plan = build_plan(authorizedSnapshot, request, current, source, sourceAsset);

        const std::array<Asset, 1> selectedAssets{sourceAsset};
        AssetLoadOptions loadOptions;
        loadOptions.maxFramesPerAsset = kMaxDecodedAssetFrames;
        loadOptions.maxTotalFrames = kMaxDecodedAssetFrames;
        loadOptions.allowExternalAssets = false;
        auto loaded = load_project_assets(selectedAssets, managedProjectRoot, loadOptions);
        if (!loaded) reject("MISSING_SOURCE", "verified managed source could not be decoded");
        const auto decoded = loaded->find(sourceAsset.id);
        if (decoded == loaded->end()) reject("MISSING_SOURCE", "verified source asset was not returned by the media loader");
        if (stop.stop_requested()) reject("CANCELLED", "elastic edit was cancelled after source verification");
        if (decoded->second.sourceSampleRate != sourceAsset.sampleRate ||
            decoded->second.sourceChannels != sourceAsset.channels ||
            decoded->second.sourceFrames != sourceAsset.frames) {
            reject("SOURCE_METADATA_MISMATCH", "verified source bytes do not match the snapshot asset metadata");
        }
        std::vector<Stereo> sourcePcm = trim_and_resample(
            decoded->second, source.startFrame, source.endFrame, plan.sampleRate,
            plan.sourceProjectFrames, stop);
        if (sourcePcm.empty() || sourcePcm.size() != plan.sourceProjectFrames) {
            reject("INVALID_SOURCE", "trimmed project-rate source has an invalid frame count");
        }

        auto prepared = std::make_unique<PreparedElasticEdit::Impl>();
        prepared->plan = std::move(plan);
        prepared->projectId = authorizedSnapshot.id;
        prepared->branch = request.branch;
        prepared->managedProjectRoot = managedProjectRoot.lexically_normal();
        prepared->expectedHead = request.expectedHead;
        prepared->clipId = current.id;
        prepared->trackId = current.trackId;
        prepared->frozenClipJson = clip_json(current, true).dump();
        prepared->originalClip = std::move(source.originalClip);
        prepared->originalClipJson = clip_json(prepared->originalClip, true).dump();
        prepared->sourceAssetId = source.assetId;
        prepared->originalSourceAssetId = source.originalAssetId;
        prepared->sourceAlreadyRetained = source.assetAlreadyRetained;
        prepared->sourceContentHash = source.contentHash;
        prepared->sourceSampleRate = sourceAsset.sampleRate;
        prepared->sourceChannels = sourceAsset.channels;
        prepared->sourceAssetFrames = sourceAsset.frames;
        prepared->label = request.label.empty() ? "Bake elastic edit to current tempo (absolute)" : request.label;
        if (prepared->plan.noOp) {
            prepared->recipe.sampleRate = prepared->plan.sampleRate;
            prepared->recipe.sourceStartFrame = prepared->plan.sourceStartFrame;
            prepared->recipe.sourceEndFrame = prepared->plan.sourceEndFrame;
            prepared->recipe.targetStartFrame = prepared->plan.targetStartFrame;
            prepared->recipe.targetEndFrame = prepared->plan.targetEndFrame;
            prepared->recipe.identity = true;
            return PreparedElasticEdit(std::move(prepared));
        }

        elastic::StretchRequest stretchRequest{
            0,
            static_cast<std::uint64_t>(sourcePcm.size()),
            prepared->plan.targetStartFrame,
            prepared->plan.targetEndFrame,
            prepared->plan.knots,
        };
        auto stretched = elastic::stretch_stereo(sourcePcm, prepared->plan.sampleRate,
                                                  stretchRequest, request.limits, stop);
        if (!stretched) {
            return std::unexpected(ElasticEditError{
                elastic_error_code(stretched.error().code), stretched.error().message});
        }
        if (stop.stop_requested()) reject("CANCELLED", "elastic edit was cancelled after offline rendering");
        const std::uint64_t expectedOutput = prepared->plan.targetEndFrame - prepared->plan.targetStartFrame;
        if (stretched->targetStartFrame != prepared->plan.targetStartFrame ||
            stretched->targetEndFrame != prepared->plan.targetEndFrame ||
            stretched->samples.size() != expectedOutput) {
            reject("STRETCH_INVALID_OUTPUT", "offline stretch did not produce the exact requested endpoint interval");
        }
        prepared->recipe = std::move(stretched->recipe);
        prepared->samples = std::move(stretched->samples);
        return PreparedElasticEdit(std::move(prepared));
    } catch (const EditFault& fault) {
        return std::unexpected(as_error(fault));
    } catch (const std::exception& error) {
        return std::unexpected(ElasticEditError{"PREPARE_FAILED", error.what()});
    }
}

SessionResult Session::commitElasticEdit(const ClientContext& client,
                                        const PreparedElasticEdit& prepared) {
    impl_->requireOwnerThread();
    const auto finish = [this](SessionResult result) {
        impl_->notifyPending();
        return result;
    };
    try {
        if (!client.trustedUser) return finish(failed("PERMISSION_DENIED", "elastic baking is a trusted Studio operation"));
        if (!prepared.impl_) return finish(failed("INVALID_PREPARED_EDIT", "prepared elastic edit is empty"));
        const auto& edit = *prepared.impl_;
        const std::string branch = impl_->resolveBranch(edit.branch, client);
        if (!impl_->canWrite(client, branch)) return finish(failed("PERMISSION_DENIED", "client cannot bake audio into this branch"));
        if (edit.managedProjectRoot != impl_->repository->root().lexically_normal()) {
            return finish(failed("PROJECT_LOCATION_CHANGED",
                "prepared elastic edit belongs to a different managed project location"));
        }
        Project before = impl_->loadAuthorized(client, branch);
        const auto head = impl_->repository->head(branch);
        if (before.id != edit.projectId || head.headRevision != edit.expectedHead ||
            before.revisionId != edit.expectedHead) {
            auto stale = failed("STALE_REVISION", "prepared elastic edit no longer matches the current project head");
            stale.branch = branch;
            stale.revisionId = head.headRevision;
            return finish(std::move(stale));
        }
        const auto currentIt = std::find_if(before.clips.begin(), before.clips.end(), [&](const Clip& clip) {
            return clip.id == edit.clipId;
        });
        if (currentIt == before.clips.end() || currentIt->trackId != edit.trackId ||
            !currentIt->playbackMask.empty() ||
            clip_json(*currentIt, true).dump() != edit.frozenClipJson) {
            return finish(failed("STALE_CLIP", "target audio clip changed after the immutable render snapshot"));
        }
        try {
            (void)require_verified_managed_asset(before, *impl_->repository,
                                                 edit.sourceAssetId, edit.sourceContentHash);
        } catch (const EditFault& fault) {
            return finish(failed(fault.code, fault.what()));
        }
        if (prepared.no_op()) {
            SessionResult result;
            result.ok = true;
            result.branch = branch;
            result.revisionId = before.revisionId;
            result.clipId = edit.clipId;
            result.trackId = edit.trackId;
            result.assetId = currentIt->assetId;
            const auto outputAsset = std::find_if(before.assets.begin(), before.assets.end(), [&](const Asset& asset) {
                return asset.id == currentIt->assetId;
            });
            if (outputAsset != before.assets.end()) result.contentHash = outputAsset->contentHash;
            result.message = "audio clip already has the requested absolute duration; no revision was created";
            return finish(std::move(result));
        }

        if (edit.samples.empty() || edit.samples.size() !=
            edit.plan.targetEndFrame - edit.plan.targetStartFrame) {
            return finish(failed("INVALID_PREPARED_EDIT", "prepared PCM does not match the exact target duration"));
        }
        StagedWav staged(checkedCacheDirectory(impl_->repository->root()));
        const auto wavWritten = write_wav(staged.wav, edit.samples, edit.plan.sampleRate,
                                          WavEncoding::float32);
        if (!wavWritten) return finish(failed("ASSET_STAGE_FAILED", "rendered audio could not be staged as a WAV asset"));
        const AssetInfo info = impl_->repository->importAsset(staged.wav);
        if (!impl_->repository->verifyAsset(info.sha256)) {
            return finish(failed("ASSET_IMPORT_FAILED", "repository did not verify the rendered elastic asset"));
        }
        const auto metadata = decodeMetadata(info.path);
        const std::uint64_t targetFrames = edit.plan.targetEndFrame - edit.plan.targetStartFrame;
        if (metadata.sampleRate != edit.plan.sampleRate || metadata.channels != 2 ||
            metadata.frames != targetFrames) {
            return finish(failed("ASSET_METADATA_MISMATCH", "verified rendered asset metadata does not match its absolute clip interval"));
        }

        Project candidate = before;
        std::set<std::string, std::less<>> usedIds;
        collectIds(candidate, usedIds);
        const auto newAssetId = [this, &usedIds](std::string_view prefix) {
            for (std::size_t attempt = 0; attempt < 1'000'000; ++attempt) {
                std::string candidateId = impl_->newId(prefix);
                if (usedIds.insert(candidateId).second) return candidateId;
            }
            throw std::runtime_error("could not allocate a unique elastic asset ID");
        };
        std::string retainedSourceAssetId = edit.sourceAssetId;
        if (!edit.sourceAlreadyRetained) {
            const auto originalSource = std::find_if(before.assets.begin(), before.assets.end(),
                [&](const Asset& asset) { return asset.id == edit.sourceAssetId; });
            if (originalSource == before.assets.end() ||
                originalSource->contentHash != edit.sourceContentHash) {
                return finish(failed("STALE_SOURCE_HASH", "original source asset changed before it could be retained"));
            }
            Asset retainedSource = *originalSource;
            retainedSourceAssetId = newAssetId("asset_elastic_source");
            retainedSource.id = retainedSourceAssetId;
            candidate.assets.push_back(std::move(retainedSource));
        }
        const Asset incoming = makeAsset({}, info.sha256, "audio/wav", metadata);
        std::string assetError;
        const std::string assetId = addOrReuseAsset(candidate, incoming,
            [&] { return newAssetId("asset"); }, &assetError);
        if (assetId.empty()) return finish(failed("ASSET_RELINK_REQUIRED", std::move(assetError)));

        const auto targetStart = exact_time_at(TimelineClock(before, edit.plan.sampleRate), edit.plan.targetStartFrame);
        const auto targetEnd = exact_time_at(TimelineClock(before, edit.plan.sampleRate), edit.plan.targetEndFrame);
        if (!targetStart || !targetEnd || !(*targetStart < *targetEnd)) {
            return finish(failed("INVALID_TARGET_TIME", "absolute baked clip endpoints cannot be represented on the current timeline"));
        }
        auto clipIt = std::find_if(candidate.clips.begin(), candidate.clips.end(), [&](const Clip& clip) {
            return clip.id == edit.clipId;
        });
        if (clipIt == candidate.clips.end()) return finish(failed("STALE_CLIP", "target audio clip disappeared before candidate construction"));
        clipIt->assetId = assetId;
        clipIt->sourceStartFrame = 0;
        clipIt->sourceEndFrame = targetFrames;
        clipIt->timebase = ClipTimebase::absolute;
        clipIt->start = *targetStart;
        clipIt->length = *targetEnd - *targetStart;
        clipIt->absoluteFrameAnchor = edit.plan.targetStartFrame;
        clipIt->absoluteDurationFrames = targetFrames;
        Json provenance{
            {"schema_version", kProvenanceVersion},
            {"processor", edit.recipe.processor},
            {"processor_version", edit.recipe.processorVersion},
            {"algorithm", edit.recipe.algorithm},
            {"mode", mode_name(edit.plan.mode)},
            {"bake_mode", "current-relative-tempo-absolute"},
            {"sample_rate", edit.plan.sampleRate},
            {"source_asset_id", retainedSourceAssetId},
            {"original_source_asset_id", edit.originalSourceAssetId},
            {"source_asset_retained", true},
            {"source_content_hash", edit.sourceContentHash},
            {"source_sample_rate", edit.sourceSampleRate},
            {"source_channels", edit.sourceChannels},
            {"source_asset_frames", edit.sourceAssetFrames},
            {"source_start_frame", edit.plan.sourceStartFrame},
            {"source_end_frame", edit.plan.sourceEndFrame},
            {"source_project_frames", edit.plan.sourceProjectFrames},
            {"start_qn", time_json(edit.plan.startQn)},
            {"target_qn", optional_time_json(edit.plan.targetQn)},
            {"end_qn", time_json(edit.plan.endQn)},
            {"output_asset_id", assetId},
            {"output_content_hash", info.sha256},
            {"target_start_frame", edit.plan.targetStartFrame},
            {"target_end_frame", edit.plan.targetEndFrame},
            {"crossfade_frames", edit.recipe.crossfadeFrames},
            {"identity", edit.recipe.identity},
            {"knots", knot_json(edit.plan.knots)},
            {"original_clip", Json::parse(edit.originalClipJson)},
            {"output_clip", clip_json(*clipIt, false)},
        };
        clipIt->extensions.rawValues[std::string(kProvenanceKey)] = provenance.dump();

        std::string assetLoadError;
        [[maybe_unused]] const auto pcmOwner = impl_->loadAssets(candidate, &assetLoadError);
        if (!pcmOwner) return finish(failed("UNRESOLVED_DEPENDENCY", "elastic candidate assets could not be decoded"));
        std::string label = edit.label;
        if (!label.ends_with(" (current-relative tempo; absolute bake)")) {
            label += " (current-relative tempo; absolute bake)";
        }
        auto result = impl_->commitCandidate(client, branch, edit.expectedHead,
            std::move(candidate), before, std::move(label));
        if (result.ok) {
            result.assetId = assetId;
            result.clipId = edit.clipId;
            result.trackId = edit.trackId;
            result.contentHash = info.sha256;
        }
        return finish(std::move(result));
    } catch (const std::exception& error) {
        return finish(failed("ELASTIC_COMMIT_FAILED", error.what()));
    }
}

SessionResult Session::restoreElasticSource(const ClientContext& client,
                                            const RestoreElasticEditRequest& request) {
    impl_->requireOwnerThread();
    const auto finish = [this](SessionResult result) {
        impl_->notifyPending();
        return result;
    };
    try {
        if (!client.trustedUser) return finish(failed("PERMISSION_DENIED", "elastic source restore is a trusted Studio operation"));
        const std::string branch = impl_->resolveBranch(request.branch, client);
        if (!impl_->canWrite(client, branch)) return finish(failed("PERMISSION_DENIED", "client cannot restore audio in this branch"));
        if (request.expectedHead.empty()) return finish(failed("INVALID_REQUEST", "elastic restore requires an expected branch head"));
        Project before = impl_->loadAuthorized(client, branch);
        const auto head = impl_->repository->head(branch);
        if (head.headRevision != request.expectedHead || before.revisionId != request.expectedHead) {
            auto stale = failed("STALE_REVISION", "elastic restore expected head is not current");
            stale.branch = branch;
            stale.revisionId = head.headRevision;
            return finish(std::move(stale));
        }
        auto current = std::find_if(before.clips.begin(), before.clips.end(), [&](const Clip& clip) {
            return clip.id == request.clipId;
        });
        if (current == before.clips.end()) return finish(failed("NOT_FOUND", "elastic restore clip does not exist"));
        const auto provenance = maybe_provenance(*current);
        if (!provenance) return finish(failed("NOT_AN_ELASTIC_BAKE", "clip has no reversible elastic-edit provenance"));
        if (provenance->value("bake_mode", std::string{}) != "current-relative-tempo-absolute" ||
            !provenance->contains("output_clip")) {
            return finish(failed("INVALID_PROVENANCE", "clip does not contain supported current-relative absolute-bake provenance"));
        }
        if (!same_elastic_clip_identity(*current, provenance->at("output_clip"))) {
            return finish(failed("ALTERED_ELASTIC_EDIT", "baked clip was altered; refusing an unsafe source restore"));
        }
        const std::string outputAssetId = provenance->at("output_asset_id").get<std::string>();
        const std::string outputHash = provenance->at("output_content_hash").get<std::string>();
        if (current->assetId != outputAssetId) {
            return finish(failed("ALTERED_ELASTIC_EDIT", "baked output asset identity changed"));
        }
        try {
            (void)require_verified_managed_asset(before, *impl_->repository, outputAssetId, outputHash);
        } catch (const EditFault& fault) {
            return finish(failed(fault.code, fault.what()));
        }

        const std::string sourceAssetId = provenance->at("source_asset_id").get<std::string>();
        const std::string sourceHash = provenance->at("source_content_hash").get<std::string>();
        const std::uint64_t sourceStart = provenance->at("source_start_frame").get<std::uint64_t>();
        const std::uint64_t sourceEnd = provenance->at("source_end_frame").get<std::uint64_t>();
        try {
            const Asset& originalAsset = require_verified_managed_asset(
                before, *impl_->repository, sourceAssetId, sourceHash);
            if (sourceStart >= sourceEnd || sourceEnd > originalAsset.frames) {
                return finish(failed("INVALID_PROVENANCE", "preserved source trim is outside its verified original asset"));
            }
        } catch (const EditFault& fault) {
            return finish(failed(fault.code, fault.what()));
        }
        Clip original;
        try {
            original = clip_from_json(provenance->at("original_clip"));
        } catch (const std::exception& error) {
            return finish(failed("INVALID_PROVENANCE", std::string("saved original clip is malformed: ") + error.what()));
        }
        const std::string originalSourceAssetId = provenance->value(
            "original_source_asset_id", original.assetId);
        if (original.id != current->id || original.assetId != originalSourceAssetId ||
            originalSourceAssetId.empty() ||
            original.sourceStartFrame != sourceStart ||
            (original.sourceEndFrame != 0 && original.sourceEndFrame != sourceEnd) ||
            original.extensions.rawValues.contains(kProvenanceKey)) {
            return finish(failed("INVALID_PROVENANCE", "saved original clip does not match the verified source recipe"));
        }
        if (original.timebase == ClipTimebase::absolute) {
            try {
                const TimelineClock clock(before, before.sampleRate);
                const std::uint64_t startFrame = original.absoluteFrameAnchor;
                const std::uint64_t endFrame = current_end_frame(original, clock, startFrame);
                const auto startQn = exact_time_at(clock, startFrame);
                const auto endQn = exact_time_at(clock, endFrame);
                if (!startQn || !endQn || !(*startQn < *endQn)) {
                    return finish(failed("INVALID_CLIP_TIME",
                        "restored absolute clip endpoints cannot be represented on the current tempo map"));
                }
                original.start = *startQn;
                original.length = *endQn - *startQn;
            } catch (const EditFault& fault) {
                return finish(failed(fault.code, fault.what()));
            } catch (const std::exception&) {
                return finish(failed("INVALID_CLIP_TIME",
                    "restored absolute clip endpoints cannot be mapped by the current tempo map"));
            }
        }

        Project candidate = before;
        auto restored = std::find_if(candidate.clips.begin(), candidate.clips.end(), [&](const Clip& clip) {
            return clip.id == request.clipId;
        });
        if (restored == candidate.clips.end()) return finish(failed("NOT_FOUND", "elastic restore target disappeared"));
        original.assetId = sourceAssetId;
        *restored = std::move(original);
        const std::string restoredTrackId = restored->trackId;
        std::string assetLoadError;
        [[maybe_unused]] const auto pcmOwner = impl_->loadAssets(candidate, &assetLoadError);
        if (!pcmOwner) return finish(failed("UNRESOLVED_DEPENDENCY", "restored source asset could not be decoded"));
        const std::string label = request.label.empty() ? "Restore original audio source" : request.label;
        auto result = impl_->commitCandidate(client, branch, request.expectedHead,
            std::move(candidate), before, label);
        if (result.ok) {
            result.clipId = request.clipId;
            result.trackId = restoredTrackId;
            result.assetId = sourceAssetId;
            result.contentHash = sourceHash;
        }
        return finish(std::move(result));
    } catch (const std::exception& error) {
        return finish(failed("ELASTIC_RESTORE_FAILED", error.what()));
    }
}

} // namespace divisi
