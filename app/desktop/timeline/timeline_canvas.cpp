#include "timeline_canvas_p.hpp"

#include <QJsonArray>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QQuickWindow>
#include <QScreen>
#include <QUuid>
#include <QWheelEvent>

#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>
#include <utility>
#include <cstdint>

namespace divisi::desktop {
using namespace timeline_canvas_detail;
namespace {
constexpr double minPixelsPerQuarter = 4.0;
constexpr double maxPixelsPerQuarter = 1024.0;
constexpr quint32 dirtyLabels = dirtyRulerLabels | dirtyKeyboardLabels;

std::uint64_t projectFrameAtQuarter(const divisi::TimelineClock* clock, double quarterNotes) noexcept {
    if (!clock || !std::isfinite(quarterNotes) || quarterNotes <= 0.0) return 0;
    return clock->frame_at_qn_rt(static_cast<long double>(quarterNotes)).value_or(0);
}

QJsonObject rationalTime(double quarterNotes) {
    constexpr std::int64_t precision = 1'000'000;
    if (!std::isfinite(quarterNotes) || quarterNotes <= 0.0)
        return {{QStringLiteral("numerator"), 0}, {QStringLiteral("denominator"), 1}};
    const long double scaled = static_cast<long double>(quarterNotes) * precision;
    const auto numerator = static_cast<std::int64_t>(std::llround(std::min(
        scaled, static_cast<long double>(std::numeric_limits<std::int64_t>::max()))));
    const auto divisor = std::gcd(numerator, precision);
    return {{QStringLiteral("numerator"), static_cast<qint64>(numerator / divisor)},
            {QStringLiteral("denominator"), static_cast<qint64>(precision / divisor)}};
}

QJsonValue jsonFrame(std::uint64_t frame) {
    return QJsonValue(static_cast<double>(frame));
}

int noteAt(const PatternVisual& pattern, double quarterNotes, int pitch) {
    if (pattern.sorted.isEmpty()) return -1;
    const auto end = std::upper_bound(pattern.sorted.cbegin(), pattern.sorted.cend(), quarterNotes,
        [&](double time, int index) { return time < pattern.notes[index].start; });
    int position = static_cast<int>(std::distance(pattern.sorted.cbegin(), end)) - 1;
    for (; position >= 0 && pattern.prefixEnd[position] > quarterNotes; --position) {
        const int index = pattern.sorted[position];
        const auto& note = pattern.notes[index];
        if (note.pitch == pitch && quarterNotes >= note.start && quarterNotes < note.start + note.length)
            return index;
    }
    return -1;
}

std::uint64_t roundedFrame(long double frames) {
    if (!(frames > 0.0L)) return 0;
    const long double maxFrame = static_cast<long double>(std::numeric_limits<std::uint64_t>::max());
    if (frames >= maxFrame) return std::numeric_limits<std::uint64_t>::max();
    return static_cast<std::uint64_t>(std::floor(frames + 0.5L));
}

std::uint64_t sourceFrameDelta(const ClipVisual& clip, const divisi::TimelineClock* clock,
                               double fromQuarter, double toQuarter) {
    if (!clock || !std::isfinite(fromQuarter) || !std::isfinite(toQuarter) ||
        clip.sourceRate <= 0.0 || toQuarter <= fromQuarter)
        return 0;
    const std::uint64_t from = projectFrameAtQuarter(clock, fromQuarter);
    const std::uint64_t to = projectFrameAtQuarter(clock, toQuarter);
    if (to <= from) return 0;
    const long double sourceFrames = static_cast<long double>(to - from) * clip.sourceRate /
                                     static_cast<long double>(clock->sample_rate());
    return roundedFrame(sourceFrames);
}

std::uint64_t sourceFrameAtQuarter(const ClipVisual& clip, const divisi::TimelineClock* clock,
                                   double quarterNotes) {
    if (!clock || clip.sourceRate <= 0.0 || quarterNotes <= clip.start)
        return clip.sourceStartFrame;
    std::uint64_t delta = 0;
    if (clip.timebase == QStringLiteral("absolute")) {
        const std::uint64_t frame = projectFrameAtQuarter(clock, quarterNotes);
        if (frame <= clip.absoluteFrameAnchor) return clip.sourceStartFrame;
        delta = roundedFrame(static_cast<long double>(frame - clip.absoluteFrameAnchor) *
                             clip.sourceRate / static_cast<long double>(clock->sample_rate()));
    } else {
        delta = sourceFrameDelta(clip, clock, clip.start, quarterNotes);
    }
    if (delta > std::numeric_limits<std::uint64_t>::max() - clip.sourceStartFrame)
        return std::numeric_limits<std::uint64_t>::max();
    return clip.sourceStartFrame + delta;
}

void markDirty(TimelineCanvas::Private& d, quint32 flags) {
    d.dirty |= static_cast<int>(flags);
}

QStringList toggledSelection(const QStringList& current, const QString& id, Qt::KeyboardModifiers modifiers) {
    if (!(modifiers & (Qt::ControlModifier | Qt::ShiftModifier))) return id.isEmpty() ? QStringList{} : QStringList{id};
    QStringList result = current;
    if (result.contains(id)) result.removeAll(id);
    else if (!id.isEmpty()) result.push_back(id);
    return result;
}

int trackAt(const TimelineCanvas::Private& d, double y) {
    const double row = std::floor((y - d.headerHeight + d.scrollY) / std::max(1.0, d.rowHeight));
    const int index = static_cast<int>(row);
    return index >= 0 && index < d.cache.tracks.size() ? index : -1;
}

bool canMoveSelectionToTrack(TimelineCanvas::Private& d, int track) {
    if (track < 0 || track >= d.cache.tracks.size()) return false;
    d.cache.ensureProjectCache();
    const QString targetKind = d.cache.tracks[track].kind;
    for (const auto& clip : d.cache.clips) {
        if (!d.selected.contains(clip.id)) continue;
        const int sourceTrack = d.cache.trackIndex.value(clip.trackId, -1);
        if (sourceTrack < 0 || d.cache.tracks[sourceTrack].kind != targetKind) return false;
    }
    return true;
}

int clipAt(TimelineCanvas::Private& d, double x, double y, double width) {
    d.cache.ensureProjectCache();
    const int row = trackAt(d, y);
    if (row < 0 || d.pixelsPerQuarter <= 0.0) return -1;
    const double time = d.visibleStart + x / d.pixelsPerQuarter;
    const int upper = static_cast<int>(std::upper_bound(d.cache.clips.cbegin(), d.cache.clips.cend(), time,
        [](double value, const ClipVisual& clip) { return value < clip.start; }) - d.cache.clips.cbegin());
    const TrackVisual* track = &d.cache.tracks[row];
    Q_UNUSED(track);
    for (int index = upper - 1; index >= 0; --index) {
        const auto& clip = d.cache.clips[index];
        if (clip.start + clip.length <= time) continue;
        if (d.cache.trackIndex.value(clip.trackId, -1) != row) continue;
        const double clipX = (clip.start - d.visibleStart) * d.pixelsPerQuarter;
        const double clipW = clip.length * d.pixelsPerQuarter;
        if (x >= clipX && x <= clipX + clipW && y >= d.headerHeight + row * d.rowHeight - d.scrollY &&
            y < d.headerHeight + (row + 1) * d.rowHeight - d.scrollY) return index;
    }
    Q_UNUSED(width);
    return -1;
}

QJsonArray jsonIds(const QStringList& ids) {
    QJsonArray result;
    for (const auto& id : ids) result.append(id);
    return result;
}

double pointerTime(const TimelineCanvas::Private& d, double x, double origin = 0.0) {
    return d.visibleStart + (x - origin) / d.pixelsPerQuarter;
}


} // namespace

TimelineCanvas::TimelineCanvas(QQuickItem* parent) : QQuickItem(parent), d(std::make_unique<Private>()) {
    setFlag(ItemHasContents, true);
    setClip(true);
    setAcceptedMouseButtons(Qt::LeftButton | Qt::MiddleButton | Qt::RightButton);
    setAcceptHoverEvents(true);
    setFlag(ItemIsFocusScope, true);
}
TimelineCanvas::~TimelineCanvas() = default;
QJsonObject TimelineCanvas::project() const { return d->cache.project; }
void TimelineCanvas::setProject(const QJsonObject& value) {
    if (!d->cache.setProject(value)) return;
    invalidateProjectCache();
    emit projectChanged();
}
QJsonObject TimelineCanvas::stagedMergePreview() const { return d->cache.stagedPreview; }
void TimelineCanvas::setStagedMergePreview(const QJsonObject& value) {
    if (!d->cache.setStagedPreview(value)) return;
    markDirty(*d, dirtyContent);
    update();
    emit stagedMergePreviewChanged();
}
QJsonObject TimelineCanvas::waveformPeaks() const { return d->cache.waveforms; }
void TimelineCanvas::setWaveformPeaks(const QJsonObject& value) {
    if (!d->cache.setWaveformPeaks(value)) return;
    markDirty(*d, d->cache.cacheValid ? dirtyContent : dirtyAll);
    update();
    emit waveformPeaksChanged();
}
double TimelineCanvas::pixelsPerQuarter() const noexcept { return d->pixelsPerQuarter; }
void TimelineCanvas::setPixelsPerQuarter(double value) {
    if (!std::isfinite(value)) return;
    value = std::clamp(value, minPixelsPerQuarter, maxPixelsPerQuarter);
    if (qFuzzyCompare(d->pixelsPerQuarter, value)) return;
    d->pixelsPerQuarter = value;
    markDirty(*d, dirtyGrid | dirtyContent | dirtyOverlay | dirtyPlayhead | dirtyRulerLabels);
    update();
    emit viewportChanged();
}
double TimelineCanvas::visibleStartQuarterNotes() const noexcept { return d->visibleStart; }
void TimelineCanvas::setVisibleStartQuarterNotes(double value) {
    if (!std::isfinite(value) || qFuzzyCompare(d->visibleStart + 1.0, value + 1.0)) return;
    d->visibleStart = value;
    markDirty(*d, dirtyGrid | dirtyContent | dirtyOverlay | dirtyPlayhead | dirtyRulerLabels);
    update();
    emit viewportChanged();
}
double TimelineCanvas::playheadQuarterNotes() const noexcept { return d->playhead; }
void TimelineCanvas::setPlayheadQuarterNotes(double value) {
    if (!std::isfinite(value) || qFuzzyCompare(d->playhead + 1.0, value + 1.0)) return;
    d->playhead = value;
    markDirty(*d, dirtyPlayhead);
    update();
    emit playheadQuarterNotesChanged();
}
double TimelineCanvas::loopStartQuarterNotes() const noexcept { return d->loopStart; }
void TimelineCanvas::setLoopStartQuarterNotes(double value) {
    if (!std::isfinite(value) || qFuzzyCompare(d->loopStart + 1.0, value + 1.0)) return;
    d->loopStart = value;
    markDirty(*d, dirtyOverlay);
    update();
    emit loopChanged();
}
double TimelineCanvas::loopEndQuarterNotes() const noexcept { return d->loopEnd; }
void TimelineCanvas::setLoopEndQuarterNotes(double value) {
    if (!std::isfinite(value) || qFuzzyCompare(d->loopEnd + 1.0, value + 1.0)) return;
    d->loopEnd = value;
    markDirty(*d, dirtyOverlay);
    update();
    emit loopChanged();
}
bool TimelineCanvas::loopEnabled() const noexcept { return d->loopEnabled; }
void TimelineCanvas::setLoopEnabled(bool value) {
    if (d->loopEnabled == value) return;
    d->loopEnabled = value;
    markDirty(*d, dirtyOverlay);
    update();
    emit loopChanged();
}
double TimelineCanvas::selectionStartQuarterNotes() const noexcept { return d->selectionStart; }
void TimelineCanvas::setSelectionStartQuarterNotes(double value) {
    if (!std::isfinite(value) || qFuzzyCompare(d->selectionStart + 1.0, value + 1.0)) return;
    d->selectionStart = value;
    markDirty(*d, dirtyOverlay);
    update();
    emit selectionChanged();
}
double TimelineCanvas::selectionEndQuarterNotes() const noexcept { return d->selectionEnd; }
void TimelineCanvas::setSelectionEndQuarterNotes(double value) {
    if (!std::isfinite(value) || qFuzzyCompare(d->selectionEnd + 1.0, value + 1.0)) return;
    d->selectionEnd = value;
    markDirty(*d, dirtyOverlay);
    update();
    emit selectionChanged();
}
QStringList TimelineCanvas::selectedIds() const { return d->selected; }
void TimelineCanvas::setSelectedIds(const QStringList& value) {
    if (d->selected == value) return;
    d->selected = value;
    markDirty(*d, dirtyContent | dirtyOverlay);
    update();
    emit selectedIdsChanged();
}
QString TimelineCanvas::toolMode() const { return d->toolMode; }
void TimelineCanvas::setToolMode(const QString& value) {
    const QString mode = value == QStringLiteral("draw") ? value : QStringLiteral("select");
    if (d->toolMode == mode) return;
    d->toolMode = mode;
    emit toolModeChanged();
}
double TimelineCanvas::snapQuarterNotes() const noexcept { return d->snap; }
void TimelineCanvas::setSnapQuarterNotes(double value) {
    if (!std::isfinite(value)) return;
    value = std::max(0.0, value);
    if (qFuzzyCompare(d->snap + 1.0, value + 1.0)) return;
    d->snap = value;
    emit snapQuarterNotesChanged();
}
bool TimelineCanvas::independentCopy() const noexcept { return d->independentCopy; }
void TimelineCanvas::setIndependentCopy(bool value) {
    if (d->independentCopy == value) return;
    d->independentCopy = value;
    emit independentCopyChanged();
}
double TimelineCanvas::textScale() const noexcept { return d->textScale; }
void TimelineCanvas::setTextScale(double value) {
    if (!std::isfinite(value)) return;
    value = std::clamp(value, 0.85, 1.4);
    if (qFuzzyCompare(d->textScale, value)) return;
    d->textScale = value;
    auto* piano = qobject_cast<PianoRollCanvas*>(this);
    bool geometryChanged = false;
    if (piano) {
        const double ruler = std::max(d->baseRulerHeight * d->densityScale, 12.0 * value * 1.5);
        geometryChanged = !qFuzzyCompare(d->rulerHeight, ruler);
        d->rulerHeight = ruler;
        if (!d->topPitchManuallySet) {
            const int fittedPitch = fitPitchToPattern(*d, piano);
            if (fittedPitch != d->topPitch) {
                d->topPitch = fittedPitch;
                emit piano->layoutChanged();
            }
        }
    }
    markDirty(*d, geometryChanged ? dirtyAll : dirtyLabels);
    update();
    emit appearanceChanged();
}
double TimelineCanvas::densityScale() const noexcept { return d->densityScale; }
void TimelineCanvas::setDensityScale(double value) {
    if (!std::isfinite(value)) return;
    value = std::clamp(value, 0.84, 1.18);
    if (qFuzzyCompare(d->densityScale, value)) return;
    d->densityScale = value;
    auto* piano = qobject_cast<PianoRollCanvas*>(this);
    if (piano) {
        d->rulerHeight = std::max(d->baseRulerHeight * value, 12.0 * d->textScale * 1.5);
        d->velocityLaneHeight = d->baseVelocityLaneHeight * value;
        d->noteHeight = d->baseNoteHeight * value;
        if (!d->topPitchManuallySet) d->topPitch = fitPitchToPattern(*d, piano);
        emit piano->layoutChanged();
    }
    markDirty(*d, dirtyAll);
    update();
    emit appearanceChanged();
}

void TimelineCanvas::zoom(double factor) {
    const double origin = qobject_cast<PianoRollCanvas*>(this) ? d->keyboardWidth : 0.0;
    zoomAt(factor, origin + std::max(0.0, width() - origin) * 0.5);
}
void TimelineCanvas::zoomAt(double factor, double localX) {
    if (!std::isfinite(factor) || factor <= 0.0) return;
    const double origin = qobject_cast<PianoRollCanvas*>(this) ? d->keyboardWidth : 0.0;
    const double anchor = pointerTime(*d, localX, origin);
    const double next = std::clamp(d->pixelsPerQuarter * factor, minPixelsPerQuarter, maxPixelsPerQuarter);
    if (qFuzzyCompare(next, d->pixelsPerQuarter)) return;
    d->pixelsPerQuarter = next;
    d->visibleStart = anchor - (localX - origin) / next;
    markDirty(*d, dirtyGrid | dirtyContent | dirtyOverlay | dirtyPlayhead | dirtyRulerLabels);
    update();
    emit viewportChanged();
    double vertical = 0.0;
    if (auto* arrangement = qobject_cast<ArrangementCanvas*>(this)) vertical = arrangement->scrollY();
    emit viewportIntent(d->visibleStart, 1.0 / next, vertical);
}
void TimelineCanvas::deleteSelection() {
    if (!d->selected.isEmpty()) emit deleteSelectionRequested();
}
void TimelineCanvas::duplicateSelection() {
    if (!d->selected.isEmpty()) emit duplicateSelectionRequested();
}
void TimelineCanvas::cancelGesture() { if (d->drag != Private::Drag::none) finishGesture(false); }
double TimelineCanvas::snapped(double time) const noexcept {
    if (d->snap <= 0.0 || !std::isfinite(time)) return time;
    return std::round(time / d->snap) * d->snap;
}
void TimelineCanvas::updateSelection(const QStringList& ids) {
    setSelectedIds(ids);
    emit selectionIntent(ids);
}
void TimelineCanvas::startGesture(const QString& kind, const QJsonObject& target, const QJsonObject& initial) {
    d->gestureKind = kind;
    d->gestureId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    d->gestureChanged = false;
    emit gestureBegan(kind, target, initial);
}
void TimelineCanvas::updateGesture(const QJsonObject& values) {
    d->gestureChanged = true;
    emit gestureUpdated(values);
}
void TimelineCanvas::finishGesture(bool commit) {
    bool effectiveCommit = commit &&
        (d->gestureChanged || d->drag == Private::Drag::loop);
    if (effectiveCommit) {
        switch (d->drag) {
        case Private::Drag::clipMove:
            effectiveCommit = !qFuzzyCompare(d->previewDeltaStart + 1.0, 1.0) ||
                              d->currentTrack != d->startTrack;
            break;
        case Private::Drag::clipResize:
        case Private::Drag::noteResize:
            effectiveCommit = !qFuzzyCompare(d->previewDeltaLength + 1.0, 1.0);
            break;
        case Private::Drag::noteMove:
            effectiveCommit = !qFuzzyCompare(d->previewDeltaStart + 1.0, 1.0) || d->previewPitchDelta != 0;
            break;
        case Private::Drag::noteVelocity:
            effectiveCommit = d->initialVelocity >= 0.0 &&
                              !qFuzzyCompare(d->previewVelocity + 1.0, d->initialVelocity + 1.0);
            break;
        default: break;
        }
    }
    if (!effectiveCommit && d->drag == Private::Drag::loop) {
        d->loopStart = d->originalLoopStart;
        d->loopEnd = d->originalLoopEnd;
        d->loopEnabled = d->originalLoopEnabled;
        emit loopChanged();
    }
    if (!d->gestureId.isEmpty()) emit gestureFinished(effectiveCommit);
    d->gestureId.clear();
    d->gestureChanged = false;
    d->gestureKind.clear();
    d->drag = Private::Drag::none;
    d->targetId.clear();
    d->targetPatternId.clear();
    d->previewDeltaStart = 0.0;
    d->previewDeltaLength = 0.0;
    d->previewPitchDelta = 0;
    d->previewVelocity = -1.0;
    d->selectionRect = {};
    markDirty(*d, dirtyContent | dirtyOverlay);
    update();
}
void TimelineCanvas::setViewport(double start, double scale) {
    if (!std::isfinite(start) || !std::isfinite(scale) || scale <= 0.0) return;
    setVisibleStartQuarterNotes(start);
    setPixelsPerQuarter(scale);
    double vertical = 0.0;
    if (auto* arrangement = qobject_cast<ArrangementCanvas*>(this)) vertical = arrangement->scrollY();
    emit viewportIntent(d->visibleStart, 1.0 / d->pixelsPerQuarter, vertical);
}
void TimelineCanvas::mousePressEvent(QMouseEvent* event) {
    forceActiveFocus();
    if (event->button() == Qt::MiddleButton) {
        d->drag = Private::Drag::pan;
        d->pressPoint = event->position();
        d->lastPoint = event->position();
        event->accept();
        return;
    }
    if (mousePressAt(event->position(), event->button(), event->modifiers())) event->accept();
    else event->ignore();
}
void TimelineCanvas::mouseMoveEvent(QMouseEvent* event) {
    if (d->drag == Private::Drag::pan && (event->buttons() & Qt::MiddleButton)) {
        const double dx = event->position().x() - d->lastPoint.x();
        setViewport(d->visibleStart - dx / d->pixelsPerQuarter, d->pixelsPerQuarter);
        d->lastPoint = event->position();
        event->accept();
        return;
    }
    if (mouseMoveAt(event->position(), event->buttons(), event->modifiers())) event->accept();
    else event->ignore();
}
void TimelineCanvas::mouseReleaseEvent(QMouseEvent* event) {
    if (d->drag == Private::Drag::pan && event->button() == Qt::MiddleButton) {
        d->drag = Private::Drag::none;
        event->accept();
        return;
    }
    if (mouseReleaseAt(event->position(), event->button(), event->modifiers())) event->accept();
    else event->ignore();
}
void TimelineCanvas::mouseDoubleClickEvent(QMouseEvent* event) {
    if (mouseDoubleClickAt(event->position(), event->button(), event->modifiers())) event->accept();
    else event->ignore();
}
void TimelineCanvas::wheelEvent(QWheelEvent* event) {
    if (event->modifiers() & Qt::ControlModifier) {
        const double steps = event->angleDelta().y() / 120.0;
        zoomAt(std::pow(1.12, steps), event->position().x());
        event->accept();
        return;
    }
    if (event->modifiers() & Qt::ShiftModifier) {
        const double delta = event->angleDelta().x() != 0 ? event->angleDelta().x() : event->angleDelta().y();
        setViewport(d->visibleStart - delta / (8.0 * d->pixelsPerQuarter), d->pixelsPerQuarter);
        event->accept();
        return;
    }
    event->ignore();
}
void TimelineCanvas::keyPressEvent(QKeyEvent* event) {
    if (event->key() == Qt::Key_Escape) {
        cancelGesture();
        event->accept();
        return;
    }
    if ((event->key() == Qt::Key_Delete || event->key() == Qt::Key_Backspace) && !d->selected.isEmpty()) {
        deleteSelection();
        event->accept();
        return;
    }
    if (event->key() == Qt::Key_D && (event->modifiers() & Qt::ControlModifier) && !d->selected.isEmpty()) {
        duplicateSelection();
        event->accept();
        return;
    }
    if (keyPressForCanvas(event)) event->accept();
    else QQuickItem::keyPressEvent(event);
}
QSGNode* TimelineCanvas::updatePaintNode(QSGNode* oldNode, UpdatePaintNodeData*) {
    return updateScene(this, *d, oldNode);
}
void TimelineCanvas::geometryChange(const QRectF& newGeometry, const QRectF& oldGeometry) {
    QQuickItem::geometryChange(newGeometry, oldGeometry);
    if (newGeometry.size() == oldGeometry.size()) return;
    markDirty(*d, dirtyAll);
    if (auto* piano = qobject_cast<PianoRollCanvas*>(this); piano && !d->topPitchManuallySet) {
        const int fittedPitch = fitPitchToPattern(*d, piano);
        if (fittedPitch != d->topPitch) {
            d->topPitch = fittedPitch;
            emit piano->layoutChanged();
        }
    }
    update();
}
void TimelineCanvas::itemChange(ItemChange change, const ItemChangeData& data) {
    QQuickItem::itemChange(change, data);
    if (change == ItemSceneChange) {
        QObject::disconnect(d->windowScreenConnection);
        QObject::disconnect(d->windowDprConnection);
        QObject::disconnect(d->screenPhysicalDpiConnection);
        QObject::disconnect(d->screenLogicalDpiConnection);
        if (auto* sceneWindow = data.window) {
            const auto refreshDeviceRatio = [this] {
                const double ratio = window() ? window()->effectiveDevicePixelRatio() : 1.0;
                if (!qFuzzyCompare(d->devicePixelRatio, ratio)) d->devicePixelRatio = ratio;
                markDirty(*d, dirtyAll);
                update();
            };
            const auto watchScreen = [this, refreshDeviceRatio](QScreen* screen) {
                QObject::disconnect(d->screenPhysicalDpiConnection);
                QObject::disconnect(d->screenLogicalDpiConnection);
                if (screen) {
                    d->screenPhysicalDpiConnection = connect(screen, &QScreen::physicalDotsPerInchChanged,
                        this, [refreshDeviceRatio](qreal) { refreshDeviceRatio(); });
                    d->screenLogicalDpiConnection = connect(screen, &QScreen::logicalDotsPerInchChanged,
                        this, [refreshDeviceRatio](qreal) { refreshDeviceRatio(); });
                }
                refreshDeviceRatio();
            };
            d->windowScreenConnection = connect(sceneWindow, &QWindow::screenChanged, this, watchScreen);
#if QT_VERSION >= QT_VERSION_CHECK(6, 11, 0)
            d->windowDprConnection = connect(sceneWindow, &QQuickWindow::devicePixelRatioChanged,
                this, refreshDeviceRatio);
#endif
            watchScreen(sceneWindow->screen());
        }
    }
#if QT_VERSION >= QT_VERSION_CHECK(6, 11, 0)
    if (change == ItemDevicePixelRatioHasChanged) {
        const double ratio = std::max(0.25, static_cast<double>(data.realValue));
        if (!qFuzzyCompare(d->devicePixelRatio, ratio)) {
            d->devicePixelRatio = ratio;
            markDirty(*d, dirtyAll);
            update();
        }
    }
#endif
}
bool TimelineCanvas::mousePressAt(const QPointF&, Qt::MouseButton, Qt::KeyboardModifiers) { return false; }
bool TimelineCanvas::mouseMoveAt(const QPointF&, Qt::MouseButtons, Qt::KeyboardModifiers) { return false; }
bool TimelineCanvas::mouseReleaseAt(const QPointF&, Qt::MouseButton, Qt::KeyboardModifiers) { return false; }
bool TimelineCanvas::mouseDoubleClickAt(const QPointF&, Qt::MouseButton, Qt::KeyboardModifiers) { return false; }
bool TimelineCanvas::keyPressForCanvas(QKeyEvent*) { return false; }
void TimelineCanvas::invalidateProjectCache() {
    d->cache.invalidateProjectCache();
    if (d->cache.project.value(QStringLiteral("tracks")).toArray().isEmpty()) {
        if (!d->gestureId.isEmpty()) finishGesture(false);
        d->selected.clear();
        d->selectionStart = d->selectionEnd = 0.0;
        d->selectionRect = {};
        d->targetId.clear();
        d->targetPatternId.clear();
        d->startTrack = d->currentTrack = -1;
        d->drag = Private::Drag::none;
        d->previewDeltaStart = d->previewDeltaLength = 0.0;
        d->previewSourceStartFrame = d->previewSourceEndFrame = 0;
    }
    d->cache.rebuildStagedPreviewCache();
    markDirty(*d, dirtyAll);
    update();
}

ArrangementCanvas::ArrangementCanvas(QQuickItem* parent) : TimelineCanvas(parent) {}
double ArrangementCanvas::rowHeight() const noexcept { return d->rowHeight; }
void ArrangementCanvas::setRowHeight(double value) {
    if (!std::isfinite(value) || value < 10.0 || qFuzzyCompare(d->rowHeight, value)) return;
    d->rowHeight = value;
    markDirty(*d, dirtyGrid | dirtyContent | dirtyOverlay);
    update(); emit layoutChanged();
}
double ArrangementCanvas::headerHeight() const noexcept { return d->headerHeight; }
void ArrangementCanvas::setHeaderHeight(double value) {
    if (!std::isfinite(value) || value < 16.0 || qFuzzyCompare(d->headerHeight, value)) return;
    d->headerHeight = value;
    markDirty(*d, dirtyGrid | dirtyContent | dirtyOverlay | dirtyRulerLabels);
    update(); emit layoutChanged();
}
double ArrangementCanvas::scrollY() const noexcept { return d->scrollY; }
void ArrangementCanvas::setScrollY(double value) {
    if (!std::isfinite(value) || qFuzzyCompare(d->scrollY + 1.0, value + 1.0)) return;
    d->scrollY = std::max(0.0, value);
    markDirty(*d, dirtyGrid | dirtyContent | dirtyOverlay);
    update(); emit layoutChanged();
}
QVariantList ArrangementCanvas::trackColors() const { return d->trackColors; }
void ArrangementCanvas::setTrackColors(const QVariantList& colors) {
    if (d->trackColors == colors) return;
    d->trackColors = colors;
    markDirty(*d, dirtyContent);
    update(); emit layoutChanged();
}
void ArrangementCanvas::openSelectedClip() {
    if (d->selected.isEmpty()) return;
    d->cache.ensureProjectCache();
    const QString clipId = d->selected.last();
    const int index = d->cache.clipIndex.value(clipId, -1);
    const bool audio = index >= 0 && !d->cache.clips[index].assetId.isEmpty();
    const QString scope = audio ? QStringLiteral("audio") :
        d->independentCopy ? QStringLiteral("this_copy") : QStringLiteral("shared");
    emit openClipRequested(clipId, scope);
}
bool ArrangementCanvas::splitSelectedAudioAtPlayhead() {
    d->cache.ensureProjectCache();
    if (!d->cache.clock || d->selected.isEmpty()) return false;
    const QJsonArray sourceClips = d->cache.project.value(QStringLiteral("clips")).toArray();
    QJsonArray operations;
    for (const QString& clipId : d->selected) {
        const int index = d->cache.clipIndex.value(clipId, -1);
        if (index < 0) continue;
        const auto& clip = d->cache.clips[index];
        if (clip.assetId.isEmpty() || clip.sourceRate <= 0.0 || clip.sourceFrames == 0) continue;
        const double endQuarter = clipEndQuarter(clip, d->cache.clock ? &*d->cache.clock : nullptr);
        if (d->playhead <= clip.start || d->playhead >= endQuarter) continue;
        const std::uint64_t sourceEnd = sourceEndFrame(clip);
        const std::uint64_t sourceSplit = sourceFrameAtQuarter(clip, d->cache.clock ? &*d->cache.clock : nullptr, d->playhead);
        if (sourceSplit <= clip.sourceStartFrame || sourceSplit >= sourceEnd) continue;
        const auto sourceObjectIt = std::find_if(sourceClips.begin(), sourceClips.end(),
            [&](const QJsonValue& value) {
                return value.toObject().value(QStringLiteral("id")).toString() == clipId;
            });
        if (sourceObjectIt == sourceClips.end()) continue;
        QJsonObject rightClip = sourceObjectIt->toObject();
        const QString uniqueSuffix = QUuid::createUuid().toString(QUuid::WithoutBraces).remove(QLatin1Char('-'));
        rightClip.insert(QStringLiteral("id"), clipId + QStringLiteral(".split.") + uniqueSuffix);
        rightClip.insert(QStringLiteral("start"), rationalTime(d->playhead));
        rightClip.insert(QStringLiteral("length"), rationalTime(endQuarter - d->playhead));
        rightClip.insert(QStringLiteral("source_start_frame"), jsonFrame(sourceSplit));
        rightClip.insert(QStringLiteral("source_end_frame"), jsonFrame(sourceEnd));
        QJsonObject leftFields{
            {QStringLiteral("length"), rationalTime(d->playhead - clip.start)},
            {QStringLiteral("source_end_frame"), jsonFrame(sourceSplit)}};
        if (clip.timebase == QStringLiteral("absolute")) {
            const std::uint64_t endFrame = absoluteEndFrame(clip);
            const std::uint64_t splitFrame = projectFrameAtQuarter(d->cache.clock ? &*d->cache.clock : nullptr, d->playhead);
            if (splitFrame <= clip.absoluteFrameAnchor || splitFrame >= endFrame) continue;
            const std::uint64_t leftDuration = splitFrame - clip.absoluteFrameAnchor;
            const std::uint64_t rightDuration = endFrame - splitFrame;
            const double frameEndQuarter = quarterAtProjectFrame(d->cache.clock ? &*d->cache.clock : nullptr, endFrame);
            rightClip.insert(QStringLiteral("length"), rationalTime(frameEndQuarter - d->playhead));
            rightClip.insert(QStringLiteral("absolute_frame_anchor"), jsonFrame(splitFrame));
            rightClip.insert(QStringLiteral("absolute_duration_frames"), jsonFrame(rightDuration));
            leftFields.insert(QStringLiteral("absolute_duration_frames"), jsonFrame(leftDuration));
        }
        operations.append(QJsonObject{{QStringLiteral("op"), QStringLiteral("clip.update")},
            {QStringLiteral("clip_id"), clipId}, {QStringLiteral("fields"), leftFields}});
        operations.append(QJsonObject{{QStringLiteral("op"), QStringLiteral("clip.create")},
            {QStringLiteral("clip"), rightClip}});
    }
    if (operations.isEmpty()) return false;
    emit editBatchRequested(operations, QStringLiteral("在播放头拆分音频片段"));
    return true;
}
void ArrangementCanvas::invalidateProjectCache() { TimelineCanvas::invalidateProjectCache(); }

bool ArrangementCanvas::mousePressAt(const QPointF& point, Qt::MouseButton button, Qt::KeyboardModifiers modifiers) {
    if (button != Qt::LeftButton) return false;
    d->cache.ensureProjectCache();
    d->pressPoint = d->lastPoint = point;
    d->previewDeltaStart = d->previewDeltaLength = 0.0;
    d->previewVelocity = -1.0;
    d->targetId.clear();
    const double time = snapped(pointerTime(*d, point.x()));
    if (point.y() <= d->headerHeight) {
        if (modifiers & Qt::ShiftModifier) {
            d->drag = Private::Drag::loop;
            d->originalLoopStart = d->loopStart;
            d->originalLoopEnd = d->loopEnd;
            d->originalLoopEnabled = d->loopEnabled;
            d->startTime = time;
            d->endTime = time;
            return true;
        }
        d->drag = Private::Drag::scrub;
        d->playhead = time;
        markDirty(*d, dirtyPlayhead);
        update();
        emit playheadQuarterNotesChanged();
        emit playheadSeekRequested(time);
        return true;
    }
    const int index = clipAt(*d, point.x(), point.y(), width());
    if (index >= 0) {
        const auto& clip = d->cache.clips[index];
        const QStringList nextSelection = toggledSelection(d->selected, clip.id, modifiers);
        updateSelection(nextSelection);
        if (!nextSelection.contains(clip.id)) return true;
        d->targetId = clip.id;
        d->targetPatternId = clip.patternId;
        d->initialStart = clip.start;
        d->initialLength = std::max(0.0, clipEndQuarter(clip, d->cache.clock ? &*d->cache.clock : nullptr) - clip.start);
        d->initialSourceStartFrame = clip.sourceStartFrame;
        d->initialSourceEndFrame = sourceEndFrame(clip);
        d->previewSourceStartFrame = d->initialSourceStartFrame;
        d->previewSourceEndFrame = d->initialSourceEndFrame;
        d->initialAbsoluteFrameAnchor = clip.absoluteFrameAnchor;
        d->initialAbsoluteDurationFrames = clip.absoluteDurationFrames;
        d->startTime = time;
        const double x = (clip.start - d->visibleStart) * d->pixelsPerQuarter;
        const double clipWidth = d->initialLength * d->pixelsPerQuarter;
        const double trimWidth = std::clamp(7.0 * d->textScale, 6.0, 12.0);
        const double leftDistance = std::abs(point.x() - x);
        const double rightDistance = std::abs(point.x() - (x + clipWidth));
        const bool audio = !clip.assetId.isEmpty();
        const bool trimReady = d->cache.clock && audio && clip.sourceRate > 0.0 && clip.sourceFrames > 0 &&
            d->initialSourceEndFrame > d->initialSourceStartFrame &&
            (clip.timebase != QStringLiteral("absolute") || clip.absoluteDurationFrames > 0);
        const bool trimLeft = trimReady && leftDistance <= trimWidth && leftDistance <= rightDistance;
        const bool trimRight = trimReady && !trimLeft && rightDistance <= trimWidth;
        if (audio && !trimReady && (leftDistance <= trimWidth || rightDistance <= trimWidth)) {
            d->drag = Private::Drag::none;
            return true;
        }
        const bool resize = !audio && rightDistance <= trimWidth;
        d->drag = trimLeft ? Private::Drag::clipTrimLeft :
            trimRight ? Private::Drag::clipTrimRight :
            resize ? Private::Drag::clipResize : Private::Drag::clipMove;
        d->startTrack = d->currentTrack = d->cache.trackIndex.value(clip.trackId, -1);
        const QStringList gestureClips = resize || trimLeft || trimRight
            ? QStringList{clip.id} : nextSelection;
        const QJsonObject target{{QStringLiteral("clip_id"), clip.id},
            {QStringLiteral("clip_ids"), jsonIds(gestureClips)}};
        const QJsonObject initial{{QStringLiteral("startQuarterNotes"), clip.start},
            {QStringLiteral("lengthQuarterNotes"), d->initialLength}, {QStringLiteral("trackId"), clip.trackId}};
        if (!trimLeft && !trimRight)
            startGesture(resize ? QStringLiteral("clip.resize") : QStringLiteral("clip.move"), target, initial);
        return true;
    }
    if (d->toolMode == QStringLiteral("draw")) {
        const int row = trackAt(*d, point.y());
        if (row < 0 || d->cache.tracks[row].kind != QStringLiteral("instrument")) return true;
        const double length = d->snap > 0.0 ? d->snap : 4.0;
        d->drag = Private::Drag::clipCreate;
        d->targetId = QStringLiteral("__preview_clip__");
        d->startTrack = d->currentTrack = row;
        d->initialStart = time;
        d->initialLength = length;
        const QJsonObject target{{QStringLiteral("track_id"), d->cache.tracks[row].id}};
        const QJsonObject initial{{QStringLiteral("startQuarterNotes"), time},
            {QStringLiteral("lengthQuarterNotes"), length}, {QStringLiteral("trackId"), d->cache.tracks[row].id}};
        startGesture(QStringLiteral("clip.create"), target, initial);
        markDirty(*d, dirtyContent);
        update();
        return true;
    }
    d->drag = Private::Drag::select;
    d->selectionRect = QRectF(point, QSizeF(0, 0));
    d->startTime = time;
    d->endTime = time;
    markDirty(*d, dirtyOverlay);
    update();
    return true;
}

bool ArrangementCanvas::mouseMoveAt(const QPointF& point, Qt::MouseButtons buttons, Qt::KeyboardModifiers) {
    if (!(buttons & Qt::LeftButton)) return false;
    const double time = snapped(pointerTime(*d, point.x()));
    switch (d->drag) {
    case Private::Drag::scrub:
        d->playhead = time;
        markDirty(*d, dirtyPlayhead);
        update();
        emit playheadQuarterNotesChanged();
        emit playheadSeekRequested(time);
        return true;
    case Private::Drag::loop:
        d->endTime = time;
        d->loopStart = std::min(d->startTime, d->endTime);
        d->loopEnd = std::max(d->startTime, d->endTime);
        markDirty(*d, dirtyOverlay);
        update();
        return true;
    case Private::Drag::select:
        d->selectionRect = QRectF(d->pressPoint, point).normalized();
        d->endTime = time;
        markDirty(*d, dirtyOverlay);
        update();
        return true;
    case Private::Drag::clipMove: {
        const double delta = time - d->startTime;
        const int row = trackAt(*d, point.y());
        const double previousDelta = d->previewDeltaStart;
        const int previousTrack = d->currentTrack;
        d->previewDeltaStart = delta;
        d->currentTrack = row < 0 || !canMoveSelectionToTrack(*d, row) ? d->startTrack : row;
        if (!qFuzzyCompare(previousDelta + 1.0, delta + 1.0) || previousTrack != d->currentTrack) {
            const double start = d->initialStart + delta;
            const QString trackId = d->cache.tracks[d->currentTrack].id;
            const QJsonObject values{{QStringLiteral("startQuarterNotes"), start},
                {QStringLiteral("deltaStartQuarterNotes"), delta}, {QStringLiteral("targetTrackId"), trackId}};
            updateGesture(values);
        }
        markDirty(*d, dirtyContent | dirtyOverlay);
        update();
        return true;
    }
    case Private::Drag::clipResize: {
        const double length = std::max(d->snap > 0.0 ? d->snap : 0.0625, d->initialLength + time - d->startTime);
        const double previousLength = d->initialLength + d->previewDeltaLength;
        d->previewDeltaLength = length - d->initialLength;
        if (!qFuzzyCompare(previousLength + 1.0, length + 1.0))
            updateGesture(QJsonObject{{QStringLiteral("lengthQuarterNotes"), length}});
        markDirty(*d, dirtyContent);
        update();
        return true;
    }
    case Private::Drag::clipTrimLeft: {
        d->cache.ensureProjectCache();
        const int clipIndex = d->cache.clipIndex.value(d->targetId, -1);
        if (clipIndex < 0) return false;
        const auto& clip = d->cache.clips[clipIndex];
        const double clipEnd = clipEndQuarter(clip, d->cache.clock ? &*d->cache.clock : nullptr);
        const double minimumLength = std::min(d->initialLength, d->snap > 0.0 ? d->snap : 0.0625);
        const double newStart = std::clamp(d->initialStart + time - d->startTime,
                                           d->initialStart, clipEnd - minimumLength);
        d->previewDeltaStart = newStart - d->initialStart;
        d->previewDeltaLength = clipEnd - newStart - d->initialLength;
        const std::uint64_t lastValidSourceStart = d->initialSourceEndFrame > d->initialSourceStartFrame
            ? d->initialSourceEndFrame - 1 : d->initialSourceStartFrame;
        d->previewSourceStartFrame = std::clamp(sourceFrameAtQuarter(clip, d->cache.clock ? &*d->cache.clock : nullptr, newStart),
            d->initialSourceStartFrame, lastValidSourceStart);
        d->previewSourceEndFrame = d->initialSourceEndFrame;
        markDirty(*d, dirtyContent);
        update();
        return true;
    }
    case Private::Drag::clipTrimRight: {
        d->cache.ensureProjectCache();
        const int clipIndex = d->cache.clipIndex.value(d->targetId, -1);
        if (clipIndex < 0) return false;
        const auto& clip = d->cache.clips[clipIndex];
        const double clipEnd = clipEndQuarter(clip, d->cache.clock ? &*d->cache.clock : nullptr);
        const double minimumLength = std::min(d->initialLength, d->snap > 0.0 ? d->snap : 0.0625);
        const double newEnd = std::clamp(d->initialStart + d->initialLength + time - d->startTime,
                                         d->initialStart + minimumLength, clipEnd);
        d->previewDeltaStart = 0.0;
        d->previewDeltaLength = newEnd - d->initialStart - d->initialLength;
        const std::uint64_t firstValidSourceEnd = std::min(d->initialSourceEndFrame,
            d->initialSourceStartFrame + 1);
        d->previewSourceEndFrame = std::clamp(sourceFrameAtQuarter(clip, d->cache.clock ? &*d->cache.clock : nullptr, newEnd),
            firstValidSourceEnd, d->initialSourceEndFrame);
        d->previewSourceStartFrame = d->initialSourceStartFrame;
        markDirty(*d, dirtyContent);
        update();
        return true;
    }
    case Private::Drag::clipCreate: {
        const int targetTrack = trackAt(*d, point.y());
        d->currentTrack = targetTrack >= 0 ? targetTrack : d->startTrack;
        const double length = std::max(d->snap > 0.0 ? d->snap : 0.0625, time - d->startTime);
        const double previousLength = d->initialLength + d->previewDeltaLength;
        d->previewDeltaLength = length - d->initialLength;
        if (!qFuzzyCompare(previousLength + 1.0, length + 1.0))
            updateGesture(QJsonObject{{QStringLiteral("startQuarterNotes"), d->initialStart},
                {QStringLiteral("lengthQuarterNotes"), length},
                {QStringLiteral("trackId"), d->cache.tracks[d->currentTrack].id}});
        markDirty(*d, dirtyContent);
        update();
        return true;
    }
    default: return false;
    }
}

bool ArrangementCanvas::mouseReleaseAt(const QPointF& point, Qt::MouseButton button, Qt::KeyboardModifiers) {
    if (button != Qt::LeftButton) return false;
    if (d->drag == Private::Drag::loop) {
        const double end = snapped(pointerTime(*d, point.x()));
        d->loopStart = std::min(d->startTime, end);
        d->loopEnd = std::max(d->startTime, end);
        d->loopEnabled = d->loopEnd > d->loopStart;
        emit loopRangeRequested(d->loopEnabled, d->loopStart, d->loopEnd);
        emit loopChanged();
        finishGesture(true);
        return true;
    }
    if (d->drag == Private::Drag::scrub) { d->drag = Private::Drag::none; return true; }
    if (d->drag == Private::Drag::clipTrimLeft || d->drag == Private::Drag::clipTrimRight) {
        mouseMoveAt(point, Qt::LeftButton, {});
        d->cache.ensureProjectCache();
        const int clipIndex = d->cache.clipIndex.value(d->targetId, -1);
        if (clipIndex >= 0) {
            const auto& clip = d->cache.clips[clipIndex];
            const double start = d->initialStart + d->previewDeltaStart;
            const double length = d->initialLength + d->previewDeltaLength;
            const std::uint64_t sourceStart = d->previewSourceStartFrame;
            const std::uint64_t sourceEnd = d->previewSourceEndFrame;
            QJsonObject fields{{QStringLiteral("start"), rationalTime(start)},
                {QStringLiteral("length"), rationalTime(length)},
                {QStringLiteral("source_start_frame"), jsonFrame(sourceStart)},
                {QStringLiteral("source_end_frame"), jsonFrame(sourceEnd)}};
            bool validAbsoluteRange = true;
            if (clip.timebase == QStringLiteral("absolute")) {
                const std::uint64_t originalEnd = absoluteEndFrame(clip);
                std::uint64_t anchor = d->initialAbsoluteFrameAnchor;
                std::uint64_t duration = 0;
                if (d->drag == Private::Drag::clipTrimLeft) {
                    anchor = projectFrameAtQuarter(d->cache.clock ? &*d->cache.clock : nullptr, start);
                    validAbsoluteRange = originalEnd > anchor;
                    duration = validAbsoluteRange ? originalEnd - anchor : 0;
                } else {
                    const std::uint64_t newEnd = projectFrameAtQuarter(d->cache.clock ? &*d->cache.clock : nullptr, start + length);
                    validAbsoluteRange = newEnd > anchor;
                    duration = validAbsoluteRange ? newEnd - anchor : 0;
                }
                fields.insert(QStringLiteral("absolute_frame_anchor"), jsonFrame(anchor));
                fields.insert(QStringLiteral("absolute_duration_frames"), jsonFrame(duration));
            }
            const bool changed =
                !qFuzzyCompare(start + 1.0, d->initialStart + 1.0) ||
                !qFuzzyCompare(length + 1.0, d->initialLength + 1.0) ||
                sourceStart != d->initialSourceStartFrame || sourceEnd != d->initialSourceEndFrame;
            if (validAbsoluteRange && changed && length > 0.0 && sourceEnd > sourceStart) {
                emit editRequested(QStringLiteral("clip.update"),
                    QJsonObject{{QStringLiteral("clip_id"), clip.id}, {QStringLiteral("fields"), fields}});
            }
        }
        finishGesture(false);
        return true;
    }
    if (d->drag == Private::Drag::select) {
        const QRectF rect = d->selectionRect.normalized();
        QStringList selected;
        d->cache.ensureProjectCache();
        for (const auto& clip : d->cache.clips) {
            const int row = d->cache.trackIndex.value(clip.trackId, -1);
            if (row < 0) continue;
            const QRectF clipRect((clip.start - d->visibleStart) * d->pixelsPerQuarter,
                d->headerHeight + row * d->rowHeight - d->scrollY,
                clip.length * d->pixelsPerQuarter, d->rowHeight);
            if (rect.intersects(clipRect)) selected.push_back(clip.id);
        }
        updateSelection(selected);
        const double a = snapped(pointerTime(*d, rect.left()));
        const double b = snapped(pointerTime(*d, rect.right()));
        d->selectionStart = std::min(a, b);
        d->selectionEnd = std::max(a, b);
        markDirty(*d, dirtyOverlay);
        emit selectionChanged();
        finishGesture(false);
        return true;
    }
    if (d->drag == Private::Drag::clipCreate) {
        const double end = snapped(pointerTime(*d, point.x()));
        const double length = std::max(d->snap > 0.0 ? d->snap : 0.0625, end - d->startTime);
        updateGesture(QJsonObject{{QStringLiteral("startQuarterNotes"), d->initialStart},
            {QStringLiteral("lengthQuarterNotes"), length},
            {QStringLiteral("trackId"), d->cache.tracks[d->currentTrack].id}});
        finishGesture(true);
        return true;
    }
    if (d->drag == Private::Drag::clipMove || d->drag == Private::Drag::clipResize) {
        finishGesture(true);
        return true;
    }
    return false;
}

bool ArrangementCanvas::mouseDoubleClickAt(const QPointF& point, Qt::MouseButton button, Qt::KeyboardModifiers) {
    if (button != Qt::LeftButton) return false;
    const int index = clipAt(*d, point.x(), point.y(), width());
    if (index < 0) return false;
    const auto& clip = d->cache.clips[index];
    emit openClipRequested(clip.id, clip.assetId.isEmpty()
        ? (d->independentCopy ? QStringLiteral("this_copy") : QStringLiteral("shared"))
        : QStringLiteral("audio"));
    return true;
}
bool ArrangementCanvas::keyPressForCanvas(QKeyEvent* event) {
    if (event->key() == Qt::Key_Enter || event->key() == Qt::Key_Return) { openSelectedClip(); return true; }
    if (event->key() == Qt::Key_S && !(event->modifiers() & Qt::ControlModifier))
        return splitSelectedAudioAtPlayhead();
    return false;
}

PianoRollCanvas::PianoRollCanvas(QQuickItem* parent) : TimelineCanvas(parent) {}
QString PianoRollCanvas::clipId() const { return d->clipId; }
void PianoRollCanvas::setClipId(const QString& value) {
    if (d->clipId == value) return;
    d->clipId = value;
    d->topPitchManuallySet = false;
    const int fittedPitch = fitPitchToPattern(*d, this);
    const bool pitchChanged = fittedPitch != d->topPitch;
    d->topPitch = fittedPitch;
    markDirty(*d, dirtyContent | dirtyGrid | dirtyKeyboardLabels | dirtyOverlay);
    update();
    emit clipIdChanged();
    if (pitchChanged) emit layoutChanged();
}
double PianoRollCanvas::keyboardWidth() const noexcept { return d->keyboardWidth; }
void PianoRollCanvas::setKeyboardWidth(double value) {
    if (!std::isfinite(value) || value < 36.0 || qFuzzyCompare(d->keyboardWidth, value)) return;
    d->keyboardWidth = value; markDirty(*d, dirtyAll); update(); emit layoutChanged();
}
double PianoRollCanvas::rulerHeight() const noexcept { return d->rulerHeight; }
void PianoRollCanvas::setRulerHeight(double value) {
    if (!std::isfinite(value) || value < 16.0 || qFuzzyCompare(d->rulerHeight, value)) return;
    d->baseRulerHeight = value / d->densityScale;
    d->rulerHeight = value;
    if (!d->topPitchManuallySet) d->topPitch = fitPitchToPattern(*d, this);
    markDirty(*d, dirtyAll); update(); emit layoutChanged();
}
double PianoRollCanvas::velocityLaneHeight() const noexcept { return d->velocityLaneHeight; }
void PianoRollCanvas::setVelocityLaneHeight(double value) {
    if (!std::isfinite(value) || value < 20.0 || qFuzzyCompare(d->velocityLaneHeight, value)) return;
    d->baseVelocityLaneHeight = value / d->densityScale;
    d->velocityLaneHeight = value;
    if (!d->topPitchManuallySet) d->topPitch = fitPitchToPattern(*d, this);
    markDirty(*d, dirtyAll); update(); emit layoutChanged();
}
double PianoRollCanvas::noteHeight() const noexcept { return d->noteHeight; }
void PianoRollCanvas::setNoteHeight(double value) {
    if (!std::isfinite(value) || value < 5.0 || qFuzzyCompare(d->noteHeight, value)) return;
    d->baseNoteHeight = value / d->densityScale;
    d->noteHeight = value;
    if (!d->topPitchManuallySet) d->topPitch = fitPitchToPattern(*d, this);
    markDirty(*d, dirtyAll); update(); emit layoutChanged();
}
int PianoRollCanvas::topPitch() const noexcept { return d->topPitch; }
void PianoRollCanvas::setTopPitch(int value) {
    value = std::clamp(value, 0, 127);
    d->topPitchManuallySet = true;
    if (d->topPitch == value) return;
    d->topPitch = value; markDirty(*d, dirtyGrid | dirtyContent | dirtyOverlay | dirtyKeyboardLabels); update(); emit layoutChanged();
}
QString PianoRollCanvas::ghostTrackId() const { return d->ghostTrackId; }
void PianoRollCanvas::setGhostTrackId(const QString& value) {
    const QString trackId = value.trimmed();
    if (d->ghostTrackId == trackId) return;
    d->ghostTrackId = trackId;
    markDirty(*d, dirtyContent);
    update();
    emit ghostTrackIdChanged();
}
int PianoRollCanvas::rootPitchClass() const noexcept { return d->rootPitchClass; }
void PianoRollCanvas::setRootPitchClass(int value) {
    value = std::clamp(value, -1, 11);
    if (d->rootPitchClass == value) return;
    d->rootPitchClass = value;
    markDirty(*d, dirtyGrid);
    update();
    emit rootPitchClassChanged();
}
void PianoRollCanvas::openClip(const QString& scope) {
    if (!d->clipId.isEmpty()) emit openClipRequested(d->clipId, scope == QStringLiteral("this_copy")
        ? QStringLiteral("this_copy") : QStringLiteral("shared"));
}
void PianoRollCanvas::invalidateProjectCache() {
    TimelineCanvas::invalidateProjectCache();
    if (d->topPitchManuallySet) return;
    const int fittedPitch = fitPitchToPattern(*d, this);
    if (fittedPitch != d->topPitch) {
        d->topPitch = fittedPitch;
        markDirty(*d, dirtyGrid | dirtyContent | dirtyOverlay | dirtyKeyboardLabels);
        update();
        emit layoutChanged();
    }
}

bool PianoRollCanvas::mousePressAt(const QPointF& point, Qt::MouseButton button, Qt::KeyboardModifiers modifiers) {
    if (button != Qt::LeftButton) return false;
    d->cache.ensureProjectCache();
    d->pressPoint = d->lastPoint = point;
    d->previewDeltaStart = d->previewDeltaLength = 0.0;
    d->previewPitchDelta = 0;
    d->previewVelocity = -1.0;
    d->targetId.clear();
    const double rawTime = pointerTime(*d, point.x(), d->keyboardWidth);
    const double time = snapped(rawTime);
    if (point.y() <= d->rulerHeight) {
        if (modifiers & Qt::ShiftModifier) {
            d->drag = Private::Drag::loop;
            d->originalLoopStart = d->loopStart;
            d->originalLoopEnd = d->loopEnd;
            d->originalLoopEnabled = d->loopEnabled;
            d->startTime = time; d->endTime = time;
            return true;
        }
        d->drag = Private::Drag::scrub;
        d->playhead = time; markDirty(*d, dirtyPlayhead); update();
        emit playheadQuarterNotesChanged(); emit playheadSeekRequested(time);
        return true;
    }
    const QRectF contentBounds = pianoContentBounds(this, *d);
    const QRectF velocityBounds = pianoVelocityBounds(this, *d);
    const auto* pattern = activePattern(*d);
    const auto* clip = activeClip(*d);
    const double patternOffset = clip ? clip->start - clip->sourceOffset : 0.0;
    const double rawPatternTime = rawTime - patternOffset;
    const double patternTime = snapped(rawPatternTime);
    if (pattern && containsHalfOpen(contentBounds, point)) {
        const int pitch = pianoPitchAt(*d, point.y());
        const int noteIndex = noteAt(*pattern, rawPatternTime, pitch);
        if (noteIndex >= 0) {
            const auto& note = pattern->notes[noteIndex];
            const QStringList selection = toggledSelection(d->selected, note.id, modifiers);
            updateSelection(selection);
            if (!selection.contains(note.id)) return true;
            d->targetId = note.id;
            d->targetPatternId = pattern->id;
            d->initialStart = note.start;
            d->initialLength = note.length;
            d->initialPitch = note.pitch;
            d->startTime = patternTime;
            const double noteX = d->keyboardWidth + (patternOffset + note.start - d->visibleStart) * d->pixelsPerQuarter;
            const bool resize = point.x() >= noteX + note.length * d->pixelsPerQuarter - 6.0;
            d->drag = resize ? Private::Drag::noteResize : Private::Drag::noteMove;
            const QJsonObject target{{QStringLiteral("clip_id"), d->clipId},
                {QStringLiteral("pattern_id"), pattern->id}, {QStringLiteral("note_id"), note.id},
                {QStringLiteral("note_ids"), jsonIds(selection)}};
            const QString scope = d->independentCopy ? QStringLiteral("clip") : QStringLiteral("shared");
            const QJsonObject initial{{QStringLiteral("startQuarterNotes"), note.start},
                {QStringLiteral("lengthQuarterNotes"), note.length},
                {QStringLiteral("pitch"), note.pitch}, {QStringLiteral("velocity"), note.velocity},
                {QStringLiteral("scope"), scope}, {QStringLiteral("independentCopy"), d->independentCopy}};
            startGesture(resize ? QStringLiteral("note.resize") : QStringLiteral("note.move"), target, initial);
            return true;
        }
    }
    if (pattern && containsHalfOpen(velocityBounds, point)) {
        const int minPitch = pianoMinimumPitch(this, *d);
        const int chosen = velocityNoteAt(*pattern, this, *d, point.x(), patternOffset, minPitch);
        if (chosen >= 0) {
            const auto& note = pattern->notes[chosen];
            updateSelection(QStringList{note.id});
            d->targetId = note.id;
            d->initialStart = note.start; d->initialLength = note.length;
            d->initialPitch = note.pitch;
            d->drag = Private::Drag::noteVelocity;
            const QJsonObject target{{QStringLiteral("clip_id"), d->clipId},
                {QStringLiteral("pattern_id"), pattern->id}, {QStringLiteral("note_id"), note.id}};
            const QString scope = d->independentCopy ? QStringLiteral("clip") : QStringLiteral("shared");
            startGesture(QStringLiteral("note.velocity"), target,
                QJsonObject{{QStringLiteral("velocity"), note.velocity}, {QStringLiteral("scope"), scope},
                            {QStringLiteral("independentCopy"), d->independentCopy}});
            d->initialVelocity = note.velocity;
            const double velocity = std::clamp((height() - point.y()) / d->velocityLaneHeight, 0.0, 1.0);
            d->previewVelocity = velocity;
            if (!qFuzzyCompare(d->initialVelocity + 1.0, velocity + 1.0))
                updateGesture(QJsonObject{{QStringLiteral("velocity"), velocity},
                    {QStringLiteral("scope"), scope}, {QStringLiteral("independentCopy"), d->independentCopy}});
            markDirty(*d, dirtyContent); update();
            return true;
        }
    }
    if (!pattern || !containsHalfOpen(contentBounds, point)) return true;
    if (d->toolMode == QStringLiteral("draw") && containsHalfOpen(contentBounds, point)) {
        const double length = d->snap > 0.0 ? d->snap : 1.0;
        const int pitch = pianoPitchAt(*d, point.y());
        d->drag = Private::Drag::noteCreate;
        d->targetId = QStringLiteral("__preview_note__");
        d->targetPatternId = pattern->id;
        d->initialStart = patternTime;
        d->startTime = patternTime;
        d->initialLength = length;
        d->initialPitch = pitch;
        const QJsonObject target{{QStringLiteral("clip_id"), d->clipId},
                                 {QStringLiteral("pattern_id"), pattern->id}};
        const QString scope = d->independentCopy ? QStringLiteral("clip") : QStringLiteral("shared");
        const QJsonObject initial{{QStringLiteral("startQuarterNotes"), patternTime},
            {QStringLiteral("lengthQuarterNotes"), length}, {QStringLiteral("pitch"), pitch},
            {QStringLiteral("velocity"), 0.8}, {QStringLiteral("scope"), scope},
            {QStringLiteral("independentCopy"), d->independentCopy}};
        startGesture(QStringLiteral("note.create"), target, initial);
        return true;
    }
    d->drag = Private::Drag::select;
    d->selectionRect = QRectF(point, QSizeF(0, 0));
    markDirty(*d, dirtyOverlay); update();
    return true;
}

bool PianoRollCanvas::mouseMoveAt(const QPointF& point, Qt::MouseButtons buttons, Qt::KeyboardModifiers) {
    if (!(buttons & Qt::LeftButton)) return false;
    const double rawTime = pointerTime(*d, point.x(), d->keyboardWidth);
    const double time = snapped(rawTime);
    const auto* clip = activeClip(*d);
    const double patternOffset = clip ? clip->start - clip->sourceOffset : 0.0;
    const double patternTime = snapped(rawTime - patternOffset);
    switch (d->drag) {
    case Private::Drag::scrub:
        d->playhead = time; markDirty(*d, dirtyPlayhead); update();
        emit playheadQuarterNotesChanged(); emit playheadSeekRequested(time); return true;
    case Private::Drag::loop:
        d->endTime = time; d->loopStart = std::min(d->startTime, time); d->loopEnd = std::max(d->startTime, time);
        markDirty(*d, dirtyOverlay); update(); return true;
    case Private::Drag::select: {
        const QRectF contentRect = pianoContentBounds(this, *d);
        d->selectionRect = QRectF(d->pressPoint, point).normalized().intersected(contentRect);
        markDirty(*d, dirtyOverlay); update(); return true;
    }
    case Private::Drag::noteMove: {
        const double delta = patternTime - d->startTime;
        const int pitchDelta = static_cast<int>(std::round((d->pressPoint.y() - point.y()) / d->noteHeight));
        const double previousDelta = d->previewDeltaStart;
        const int previousPitch = d->previewPitchDelta;
        d->previewDeltaStart = delta; d->previewPitchDelta = pitchDelta;
        const double start = d->initialStart + delta;
        const int pitch = std::clamp(d->initialPitch + pitchDelta, 0, 127);
        if (!qFuzzyCompare(previousDelta + 1.0, delta + 1.0) || previousPitch != pitchDelta) {
            const QString scope = d->independentCopy ? QStringLiteral("clip") : QStringLiteral("shared");
            updateGesture(QJsonObject{{QStringLiteral("startQuarterNotes"), start},
                {QStringLiteral("deltaStartQuarterNotes"), delta}, {QStringLiteral("pitch"), pitch},
                {QStringLiteral("scope"), scope}, {QStringLiteral("independentCopy"), d->independentCopy}});
        }
        markDirty(*d, dirtyContent); update(); return true;
    }
    case Private::Drag::noteResize: {
        const double length = std::max(d->snap > 0.0 ? d->snap : 0.0625,
                                       d->initialLength + patternTime - d->startTime);
        const double previousLength = d->initialLength + d->previewDeltaLength;
        d->previewDeltaLength = length - d->initialLength;
        if (!qFuzzyCompare(previousLength + 1.0, length + 1.0)) {
            const QString scope = d->independentCopy ? QStringLiteral("clip") : QStringLiteral("shared");
            updateGesture(QJsonObject{{QStringLiteral("lengthQuarterNotes"), length},
                {QStringLiteral("scope"), scope}, {QStringLiteral("independentCopy"), d->independentCopy}});
        }
        markDirty(*d, dirtyContent); update(); return true;
    }
    case Private::Drag::noteVelocity: {
        const double velocity = std::clamp((height() - point.y()) / d->velocityLaneHeight, 0.0, 1.0);
        if (!qFuzzyCompare(d->previewVelocity + 1.0, velocity + 1.0)) {
            d->previewVelocity = velocity;
            const QString scope = d->independentCopy ? QStringLiteral("clip") : QStringLiteral("shared");
            updateGesture(QJsonObject{{QStringLiteral("velocity"), velocity},
                {QStringLiteral("scope"), scope}, {QStringLiteral("independentCopy"), d->independentCopy}});
        }
        markDirty(*d, dirtyContent); update(); return true;
    }
    case Private::Drag::noteCreate: {
        const double length = std::max(d->snap > 0.0 ? d->snap : 0.0625, patternTime - d->startTime);
        const double previousLength = d->initialLength + d->previewDeltaLength;
        d->previewDeltaLength = length - d->initialLength;
        if (!qFuzzyCompare(previousLength + 1.0, length + 1.0)) {
            const QString scope = d->independentCopy ? QStringLiteral("clip") : QStringLiteral("shared");
            updateGesture(QJsonObject{{QStringLiteral("startQuarterNotes"), d->initialStart},
                {QStringLiteral("lengthQuarterNotes"), length}, {QStringLiteral("pitch"), d->initialPitch},
                {QStringLiteral("velocity"), 0.8}, {QStringLiteral("scope"), scope}});
        }
        markDirty(*d, dirtyContent); update(); return true;
    }
    default: return false;
    }
}

bool PianoRollCanvas::mouseReleaseAt(const QPointF& point, Qt::MouseButton button, Qt::KeyboardModifiers) {
    if (button != Qt::LeftButton) return false;
    if (d->drag == Private::Drag::loop) {
        const double time = snapped(pointerTime(*d, point.x(), d->keyboardWidth));
        d->loopStart = std::min(d->startTime, time); d->loopEnd = std::max(d->startTime, time);
        d->loopEnabled = d->loopEnd > d->loopStart;
        emit loopRangeRequested(d->loopEnabled, d->loopStart, d->loopEnd); emit loopChanged();
        finishGesture(true); return true;
    }
    if (d->drag == Private::Drag::scrub) { d->drag = Private::Drag::none; return true; }
    if (d->drag == Private::Drag::select) {
        const QRectF contentRect = pianoContentBounds(this, *d);
        const QRectF rect = d->selectionRect.normalized().intersected(contentRect);
        QStringList selected;
        const auto* pattern = activePattern(*d);
        if (pattern) {
            for (const auto& note : pattern->notes) {
                const auto* clip = activeClip(*d);
                const double offset = clip ? clip->start - clip->sourceOffset : 0.0;
                const QRectF noteRect = QRectF(d->keyboardWidth + (offset + note.start - d->visibleStart) * d->pixelsPerQuarter,
                    d->rulerHeight + (d->topPitch - note.pitch) * d->noteHeight,
                    note.length * d->pixelsPerQuarter, d->noteHeight).intersected(contentRect);
                if (rect.intersects(noteRect)) selected.push_back(note.id);
            }
        }
        updateSelection(selected);
        const double a = snapped(pointerTime(*d, rect.left(), d->keyboardWidth));
        const double b = snapped(pointerTime(*d, rect.right(), d->keyboardWidth));
        d->selectionStart = std::min(a, b); d->selectionEnd = std::max(a, b);
        emit selectionChanged(); markDirty(*d, dirtyOverlay); finishGesture(false); return true;
    }
    if (d->drag == Private::Drag::noteCreate) {
        const double rawTime = pointerTime(*d, point.x(), d->keyboardWidth);
        const auto* clip = activeClip(*d);
        const double patternOffset = clip ? clip->start - clip->sourceOffset : 0.0;
        const double patternTime = snapped(rawTime - patternOffset);
        const double length = std::max(d->snap > 0.0 ? d->snap : 0.0625, patternTime - d->startTime);
        const QString scope = d->independentCopy ? QStringLiteral("clip") : QStringLiteral("shared");
        updateGesture(QJsonObject{{QStringLiteral("startQuarterNotes"), d->initialStart},
            {QStringLiteral("lengthQuarterNotes"), length}, {QStringLiteral("pitch"), d->initialPitch},
            {QStringLiteral("velocity"), 0.8}, {QStringLiteral("scope"), scope}});
        finishGesture(true); return true;
    }
    if (d->drag == Private::Drag::noteMove || d->drag == Private::Drag::noteResize ||
        d->drag == Private::Drag::noteVelocity) { finishGesture(true); return true; }
    return false;
}

bool PianoRollCanvas::mouseDoubleClickAt(const QPointF& point, Qt::MouseButton button, Qt::KeyboardModifiers) {
    if (button != Qt::LeftButton || point.x() < d->keyboardWidth ||
        point.y() < d->rulerHeight || point.y() >= height() - d->velocityLaneHeight) return false;
    const auto* pattern = activePattern(*d);
    if (!pattern) return false;
    const auto* clip = activeClip(*d);
    if (!clip) return false;
    const double rawTime = pointerTime(*d, point.x(), d->keyboardWidth);
    const double start = snapped(rawTime - (clip->start - clip->sourceOffset));
    const double length = d->snap > 0.0 ? d->snap : 1.0;
    const int pitch = pianoPitchAt(*d, point.y());
    const QJsonObject target{{QStringLiteral("clip_id"), d->clipId},
                             {QStringLiteral("pattern_id"), pattern->id}};
    const QString scope = d->independentCopy ? QStringLiteral("clip") : QStringLiteral("shared");
    const QJsonObject initial{{QStringLiteral("startQuarterNotes"), start},
        {QStringLiteral("lengthQuarterNotes"), length}, {QStringLiteral("pitch"), pitch},
        {QStringLiteral("velocity"), 0.8}, {QStringLiteral("scope"), scope},
        {QStringLiteral("independentCopy"), d->independentCopy}};
    startGesture(QStringLiteral("note.create"), target, initial);
    updateGesture(initial);
    finishGesture(true);
    return true;
}
bool PianoRollCanvas::keyPressForCanvas(QKeyEvent* event) {
    if (event->key() == Qt::Key_Up || event->key() == Qt::Key_Down) {
        d->topPitchManuallySet = true;
        d->topPitch = std::clamp(d->topPitch + (event->key() == Qt::Key_Up ? 1 : -1), 0, 127);
        markDirty(*d, dirtyGrid | dirtyContent | dirtyOverlay | dirtyLabels); update(); emit layoutChanged();
        return true;
    }
    return false;
}

} // namespace divisi::desktop
