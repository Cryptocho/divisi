#include "timeline_canvas_p.hpp"

#include <QJsonArray>
#include <QJsonValue>
#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

namespace divisi::desktop::timeline_canvas_detail {
namespace {

double timeValue(const QJsonValue& value) {
    if (value.isDouble()) return value.toDouble();
    const auto object = value.toObject();
    const double denominator = object.value(QStringLiteral("denominator")).toDouble(1.0);
    if (!std::isfinite(denominator) || denominator == 0.0) return 0.0;
    return object.value(QStringLiteral("numerator")).toDouble() / denominator;
}

double timeField(const QJsonObject& object, const QString& field, double fallback = 0.0) {
    if (!object.contains(field)) return fallback;
    const double result = timeValue(object.value(field));
    return std::isfinite(result) ? result : fallback;
}

bool sameClockProjection(const QJsonObject& left, const QJsonObject& right) {
    return left.value(QStringLiteral("sample_rate")) == right.value(QStringLiteral("sample_rate")) &&
           left.value(QStringLiteral("tempo_map")) == right.value(QStringLiteral("tempo_map")) &&
           left.value(QStringLiteral("time_signature_map")) ==
               right.value(QStringLiteral("time_signature_map"));
}

QVector<NoteVisual> readNotes(const QJsonArray& array) {
    QVector<NoteVisual> result;
    result.reserve(array.size());
    for (const auto& value : array) {
        const auto object = value.toObject();
        const double length = timeField(object, QStringLiteral("length"), 1.0);
        const double start = timeField(object, QStringLiteral("start"));
        const double velocity = object.value(QStringLiteral("velocity")).toDouble(1.0);
        if (!std::isfinite(start) || !std::isfinite(length) || length <= 0.0) continue;
        result.push_back({object.value(QStringLiteral("id")).toString(), start, length,
                          object.value(QStringLiteral("pitch")).toInt(60),
                          std::clamp(std::isfinite(velocity) ? velocity : 1.0, 0.0, 1.0)});
    }
    return result;
}

void sortPattern(PatternVisual& pattern) {
    pattern.sorted.resize(pattern.notes.size());
    for (int index = 0; index < pattern.sorted.size(); ++index) pattern.sorted[index] = index;
    std::stable_sort(pattern.sorted.begin(), pattern.sorted.end(), [&](int left, int right) {
        const auto& a = pattern.notes[left];
        const auto& b = pattern.notes[right];
        return a.start < b.start || (a.start == b.start && a.id < b.id);
    });
    pattern.velocitySorted = pattern.sorted;
    pattern.velocityMaxOffset = 0.0;
    for (int first = 0; first < pattern.velocitySorted.size();) {
        int last = first + 1;
        const double onset = pattern.notes[pattern.velocitySorted[first]].start;
        while (last < pattern.velocitySorted.size() &&
               pattern.notes[pattern.velocitySorted[last]].start == onset) ++last;
        if (last - first > 1) {
            std::stable_sort(pattern.velocitySorted.begin() + first,
                             pattern.velocitySorted.begin() + last, [&](int left, int right) {
                const auto& a = pattern.notes[left];
                const auto& b = pattern.notes[right];
                return a.pitch < b.pitch || (a.pitch == b.pitch && a.id < b.id);
            });
        }
        pattern.velocityMaxOffset = std::max(pattern.velocityMaxOffset,
            (last - first - 1) * velocityHandleSpacing);
        first = last;
    }
    pattern.prefixEnd.resize(pattern.sorted.size());
    double maxEnd = -std::numeric_limits<double>::infinity();
    for (int i = 0; i < pattern.sorted.size(); ++i) {
        const auto& note = pattern.notes[pattern.sorted[i]];
        maxEnd = std::max(maxEnd, note.start + note.length);
        pattern.prefixEnd[i] = maxEnd;
    }
}

bool sameVisualNote(const NoteVisual& left, const NoteVisual& right) {
    const auto close = [](double a, double b) { return std::abs(a - b) <= 1e-9; };
    return left.id == right.id && close(left.start, right.start) &&
           close(left.length, right.length) && left.pitch == right.pitch &&
           close(left.velocity, right.velocity);
}

bool sameVisualClip(const ClipVisual& left, const ClipVisual& right) {
    const auto close = [](double a, double b) { return std::abs(a - b) <= 1e-9; };
    return left.id == right.id && left.trackId == right.trackId &&
           left.patternId == right.patternId && left.assetId == right.assetId &&
           left.timebase == right.timebase && close(left.start, right.start) &&
           close(left.length, right.length) && close(left.sourceOffset, right.sourceOffset) &&
           close(left.sourceRate, right.sourceRate) && left.sourceFrames == right.sourceFrames &&
           left.sourceStartFrame == right.sourceStartFrame &&
           left.sourceEndFrame == right.sourceEndFrame &&
           left.absoluteFrameAnchor == right.absoluteFrameAnchor &&
           left.absoluteDurationFrames == right.absoluteDurationFrames &&
           left.transpose == right.transpose && close(left.gain, right.gain) &&
           left.loop == right.loop;
}

void buildProjectVisualData(ProjectVisualData& data, const QJsonObject& project,
                            const QJsonObject& waveforms, const divisi::TimelineClock* clock) {
    data.tracks.clear();
    data.clips.clear();
    data.assets.clear();
    data.clipIndex.clear();
    data.trackIndex.clear();
    data.patterns.clear();
    data.cacheValid = false;
    const auto tracks = project.value(QStringLiteral("tracks")).toArray();
    data.tracks.reserve(tracks.size());
    for (const auto& value : tracks) {
        const auto object = value.toObject();
        data.tracks.push_back({object.value(QStringLiteral("id")).toString(),
            object.value(QStringLiteral("name")).toString(), object.value(QStringLiteral("kind")).toString(),
            object.value(QStringLiteral("color")).toString(), object.value(QStringLiteral("order")).toInt()});
    }
    std::stable_sort(data.tracks.begin(), data.tracks.end(), [](const auto& left, const auto& right) {
        return left.order < right.order || (left.order == right.order && left.id < right.id);
    });
    for (int i = 0; i < data.tracks.size(); ++i) data.trackIndex.insert(data.tracks[i].id, i);

    for (const auto& value : project.value(QStringLiteral("assets")).toArray()) {
        const auto object = value.toObject();
        AssetVisual asset;
        asset.id = object.value(QStringLiteral("id")).toString();
        asset.contentHash = object.value(QStringLiteral("content_hash")).toString();
        asset.sampleRate = object.value(QStringLiteral("sample_rate")).toDouble();
        asset.frames = unsignedField(object, QStringLiteral("frames"));
        const auto peaks = waveforms.value(asset.id).toObject();
        const double peakRate = peaks.value(QStringLiteral("source_sample_rate")).toDouble();
        const std::uint64_t peakFrames = unsignedField(peaks, QStringLiteral("source_frame_count"));
        if (peakRate > 0.0 && std::isfinite(peakRate)) asset.sampleRate = peakRate;
        if (peakFrames > 0) asset.frames = peakFrames;
        if (!asset.id.isEmpty()) data.assets.insert(asset.id, std::move(asset));
    }

    const auto patterns = project.value(QStringLiteral("patterns")).toArray();
    data.patterns.reserve(patterns.size());
    for (const auto& value : patterns) {
        const auto object = value.toObject();
        PatternVisual pattern;
        pattern.id = object.value(QStringLiteral("id")).toString();
        pattern.name = object.value(QStringLiteral("name")).toString();
        pattern.loopDuration = timeField(object, QStringLiteral("loop_duration"));
        pattern.notes = readNotes(object.value(QStringLiteral("notes")).toArray());
        sortPattern(pattern);
        data.patterns.insert(pattern.id, std::move(pattern));
    }

    const auto clips = project.value(QStringLiteral("clips")).toArray();
    data.clips.reserve(clips.size());
    for (const auto& value : clips) {
        const auto object = value.toObject();
        const QString timebase = object.value(QStringLiteral("timebase")).toString(QStringLiteral("musical"));
        const double length = timeField(object, QStringLiteral("length"), 4.0);
        const double start = timeField(object, QStringLiteral("start"));
        if (timebase != QStringLiteral("absolute") &&
            (length <= 0.0 || !std::isfinite(start) || !std::isfinite(length))) continue;
        ClipVisual clip;
        clip.id = object.value(QStringLiteral("id")).toString();
        clip.trackId = object.value(QStringLiteral("track_id")).toString();
        clip.patternId = object.value(QStringLiteral("pattern_id")).toString();
        clip.assetId = object.value(QStringLiteral("asset_id")).toString();
        clip.timebase = timebase;
        clip.start = start;
        clip.length = length;
        clip.sourceOffset = timeField(object, QStringLiteral("source_offset"));
        clip.sourceStartFrame = unsignedField(object, QStringLiteral("source_start_frame"));
        clip.sourceEndFrame = unsignedField(object, QStringLiteral("source_end_frame"));
        clip.absoluteFrameAnchor = unsignedField(object, QStringLiteral("absolute_frame_anchor"));
        clip.absoluteDurationFrames = unsignedField(object, QStringLiteral("absolute_duration_frames"));
        clip.transpose = object.value(QStringLiteral("transpose")).toInt();
        clip.gain = object.value(QStringLiteral("gain")).toDouble(1.0);
        clip.loop = object.value(QStringLiteral("loop")).toBool();
        const auto asset = data.assets.constFind(clip.assetId);
        if (asset != data.assets.cend()) {
            clip.sourceRate = asset->sampleRate;
            clip.sourceFrames = asset->frames;
        } else {
            const auto waveform = waveforms.value(clip.assetId).toObject();
            clip.sourceRate = waveform.value(QStringLiteral("source_sample_rate")).toDouble();
            clip.sourceFrames = unsignedField(waveform, QStringLiteral("source_frame_count"));
        }
        if (clip.timebase == QStringLiteral("absolute")) {
            if (!clock) continue;
            const std::uint64_t endFrame = absoluteEndFrame(clip);
            if (endFrame <= clip.absoluteFrameAnchor) continue;
            clip.start = quarterAtProjectFrame(clock, clip.absoluteFrameAnchor);
            clip.length = quarterAtProjectFrame(clock, endFrame) - clip.start;
            if (!std::isfinite(clip.start) || !std::isfinite(clip.length) || clip.length <= 0.0) continue;
        }
        data.clips.push_back(std::move(clip));
    }
    std::stable_sort(data.clips.begin(), data.clips.end(), [](const auto& left, const auto& right) {
        return left.start < right.start || (left.start == right.start && left.id < right.id);
    });
    for (int i = 0; i < data.clips.size(); ++i) data.clipIndex.insert(data.clips[i].id, i);
    data.cacheValid = true;
}

} // namespace

double quarterAtProjectFrame(const divisi::TimelineClock* clock, std::uint64_t frame) noexcept {
    if (!clock) return std::numeric_limits<double>::quiet_NaN();
    const long double qn = clock->at_frame(frame).qn;
    return std::isfinite(qn) && qn <= std::numeric_limits<double>::max()
        ? static_cast<double>(qn) : std::numeric_limits<double>::quiet_NaN();
}

std::uint64_t unsignedField(const QJsonObject& object, const QString& key, std::uint64_t fallback) {
    const double value = object.value(key).toDouble(std::numeric_limits<double>::quiet_NaN());
    if (!std::isfinite(value) || value < 0.0 ||
        value > static_cast<double>(std::numeric_limits<std::uint64_t>::max())) return fallback;
    return static_cast<std::uint64_t>(std::llround(value));
}

std::uint64_t sourceEndFrame(const ClipVisual& clip) {
    if (clip.sourceEndFrame == 0) return clip.sourceFrames;
    return clip.sourceEndFrame;
}

std::uint64_t absoluteEndFrame(const ClipVisual& clip) {
    if (clip.absoluteDurationFrames == 0 ||
        clip.absoluteDurationFrames > std::numeric_limits<std::uint64_t>::max() - clip.absoluteFrameAnchor)
        return 0;
    return clip.absoluteFrameAnchor + clip.absoluteDurationFrames;
}

double clipEndQuarter(const ClipVisual& clip, const divisi::TimelineClock* clock) {
    if (clip.timebase == QStringLiteral("absolute")) {
        const std::uint64_t endFrame = absoluteEndFrame(clip);
        if (clock && endFrame > clip.absoluteFrameAnchor)
            return quarterAtProjectFrame(clock, endFrame);
        return std::numeric_limits<double>::quiet_NaN();
    }
    return clip.start + clip.length;
}

bool TimelineCanvasCache::setProject(const QJsonObject& value) {
    if (project == value) return false;
    const bool clockChanged = !sameClockProjection(value, project);
    project = value;
    if (clockChanged || !clockResolved) {
        clock = clockFromJson(value);
        clockResolved = true;
    }
    return true;
}

bool TimelineCanvasCache::setWaveformPeaks(const QJsonObject& value) {
    if (waveforms == value) return false;
    waveforms = value;
    if (cacheValid) {
        for (auto it = assets.begin(); it != assets.end(); ++it) {
            const auto waveform = value.value(it.key()).toObject();
            const double rate = waveform.value(QStringLiteral("source_sample_rate")).toDouble();
            const std::uint64_t frames = unsignedField(waveform, QStringLiteral("source_frame_count"));
            if ((rate > 0.0 && std::isfinite(rate) && !qFuzzyCompare(it->sampleRate, rate)) ||
                (frames > 0 && it->frames != frames)) {
                invalidateProjectCache();
                break;
            }
        }
    }
    if (cacheValid) {
        for (const auto& clip : clips) {
            const auto waveform = value.value(clip.assetId).toObject();
            const double rate = waveform.value(QStringLiteral("source_sample_rate")).toDouble();
            const std::uint64_t frames = unsignedField(waveform, QStringLiteral("source_frame_count"));
            if ((rate > 0.0 && std::isfinite(rate) && !qFuzzyCompare(clip.sourceRate, rate)) ||
                (frames > 0 && clip.sourceFrames != frames)) {
                invalidateProjectCache();
                break;
            }
        }
    }
    return true;
}

bool TimelineCanvasCache::setStagedPreview(const QJsonObject& value) {
    if (stagedPreview == value) return false;
    stagedPreview = value;
    rebuildStagedPreviewCache();
    return true;
}

void TimelineCanvasCache::invalidateProjectCache() {
    cacheValid = false;
}

void TimelineCanvasCache::ensureProjectCache() {
    if (cacheValid) return;
    buildProjectVisualData(*this, project, waveforms, clock ? &*clock : nullptr);
}

void TimelineCanvasCache::rebuildStagedPreviewCache() {
    preview = {};
    previewNoteDeltas.clear();
    previewChangedPatternIds.clear();
    previewChangedClipIds.clear();
    previewDeletedClips.clear();
    if (!stagedPreview.value(QStringLiteral("valid")).toBool() ||
        !stagedPreview.value(QStringLiteral("project")).isObject())
        return;

    ensureProjectCache();
    const QJsonObject candidateProject = stagedPreview.value(QStringLiteral("project")).toObject();
    std::optional<divisi::TimelineClock> candidateClock;
    const divisi::TimelineClock* candidateClockPointer = clock ? &*clock : nullptr;
    if (!sameClockProjection(candidateProject, project)) {
        candidateClock = clockFromJson(candidateProject);
        candidateClockPointer = candidateClock ? &*candidateClock : nullptr;
    }
    ProjectVisualData candidate;
    buildProjectVisualData(candidate, candidateProject, waveforms, candidateClockPointer);
    candidate.assets.clear();
    preview = std::move(candidate);
    const auto makeDelta = [&](const QString& id, const PatternVisual* current,
                               const PatternVisual* proposed) {
        PatternNoteDelta delta;
        if (current) {
            delta.baseNoteIndices.reserve(current->notes.size());
            for (int index = 0; index < current->notes.size(); ++index)
                delta.baseNoteIndices.insert(current->notes[index].id, index);
        }
        if (proposed) {
            delta.proposedNoteIndices.reserve(proposed->notes.size());
            for (int index = 0; index < proposed->notes.size(); ++index) {
                const auto& note = proposed->notes[index];
                delta.proposedNoteIndices.insert(note.id, index);
                const auto found = delta.baseNoteIndices.constFind(note.id);
                if (found == delta.baseNoteIndices.cend() ||
                    !sameVisualNote(current->notes[found.value()], note))
                    delta.addedOrChanged.push_back(note);
            }
        }
        if (current) {
            for (int index = 0; index < current->notes.size(); ++index) {
                const auto& note = current->notes[index];
                if (!delta.proposedNoteIndices.contains(note.id)) delta.removed.push_back(note);
            }
        }
        const bool durationChanged = !current || !proposed ||
            std::abs(current->loopDuration - proposed->loopDuration) > 1e-9;
        if (!delta.addedOrChanged.isEmpty() || !delta.removed.isEmpty() || durationChanged)
            previewChangedPatternIds.insert(id);
        previewNoteDeltas.insert(id, std::move(delta));
    };

    QSet<QString> patternIds;
    for (auto it = patterns.cbegin(); it != patterns.cend(); ++it) patternIds.insert(it.key());
    for (auto it = preview.patterns.cbegin(); it != preview.patterns.cend(); ++it) patternIds.insert(it.key());
    for (const QString& id : std::as_const(patternIds)) {
        const auto current = patterns.constFind(id);
        const auto proposed = preview.patterns.constFind(id);
        makeDelta(id, current == patterns.cend() ? nullptr : &current.value(),
                  proposed == preview.patterns.cend() ? nullptr : &proposed.value());
    }

    for (const auto& proposed : std::as_const(preview.clips)) {
        const int currentIndex = clipIndex.value(proposed.id, -1);
        const auto current = currentIndex >= 0 ? &clips[currentIndex] : nullptr;
        const bool patternChanged = previewChangedPatternIds.contains(proposed.patternId) ||
            (current && previewChangedPatternIds.contains(current->patternId));
        if (!current || !sameVisualClip(*current, proposed) || patternChanged)
            previewChangedClipIds.insert(proposed.id);
    }
    for (const auto& current : std::as_const(clips)) {
        if (preview.clipIndex.contains(current.id)) continue;
        previewDeletedClips.push_back(current);
        previewChangedClipIds.insert(current.id);
    }
}

const ClipVisual* activeClip(TimelineCanvas::Private& d) {
    d.cache.ensureProjectCache();
    const int index = d.cache.clipIndex.value(d.clipId, -1);
    return index >= 0 && index < d.cache.clips.size() ? &d.cache.clips[index] : nullptr;
}

const PatternVisual* activePattern(TimelineCanvas::Private& d) {
    const ClipVisual* clip = activeClip(d);
    if (!clip) return nullptr;
    const auto pattern = d.cache.patterns.constFind(clip->patternId);
    return pattern == d.cache.patterns.cend() ? nullptr : &pattern.value();
}

} // namespace divisi::desktop::timeline_canvas_detail
