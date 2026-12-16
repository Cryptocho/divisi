#pragma once

#include "project_clock.hpp"
#include "timeline_canvas.hpp"

#include <QColor>
#include <QHash>
#include <QMetaObject>
#include <QPointF>
#include <QRectF>
#include <QSGNode>
#include <QSet>
#include <QVariantList>
#include <QVector>

#include <cstdint>
#include <optional>

namespace divisi::desktop::timeline_canvas_detail {

inline constexpr quint32 dirtyGrid = 1U << 0U;
inline constexpr quint32 dirtyContent = 1U << 1U;
inline constexpr quint32 dirtyOverlay = 1U << 2U;
inline constexpr quint32 dirtyPlayhead = 1U << 3U;
inline constexpr quint32 dirtyRulerLabels = 1U << 4U;
inline constexpr quint32 dirtyKeyboardLabels = 1U << 5U;
inline constexpr quint32 dirtyAll = dirtyGrid | dirtyContent | dirtyOverlay | dirtyPlayhead |
    dirtyRulerLabels | dirtyKeyboardLabels;
inline constexpr double velocityHandleSpacing = 12.0;
inline constexpr double velocityHandleWidth = 9.0;
inline constexpr double velocityHitRadius = 6.5;
inline constexpr QColor accent{0xff, 0xbd, 0x63};

struct NoteVisual {
    QString id;
    double start{};
    double length{1.0};
    int pitch{60};
    double velocity{1.0};
};
struct PatternNoteDelta {
    QHash<QString, int> baseNoteIndices;
    QHash<QString, int> proposedNoteIndices;
    QVector<NoteVisual> addedOrChanged;
    QVector<NoteVisual> removed;
};
struct PatternVisual {
    QString id;
    QString name;
    double loopDuration{};
    QVector<NoteVisual> notes;
    QVector<int> sorted;
    QVector<int> velocitySorted;
    QVector<double> prefixEnd;
    double velocityMaxOffset{};
};
struct TrackVisual {
    QString id;
    QString name;
    QString kind;
    QString color;
    int order{};
};
struct AssetVisual {
    QString id;
    QString contentHash;
    double sampleRate{};
    std::uint64_t frames{};
};
struct ClipVisual {
    QString id;
    QString trackId;
    QString patternId;
    QString assetId;
    QString timebase{QStringLiteral("musical")};
    double start{};
    double length{4.0};
    double sourceOffset{};
    double sourceRate{};
    std::uint64_t sourceFrames{};
    std::uint64_t sourceStartFrame{};
    std::uint64_t sourceEndFrame{};
    std::uint64_t absoluteFrameAnchor{};
    std::uint64_t absoluteDurationFrames{};
    int transpose{};
    double gain{1.0};
    bool loop{};
};

struct ProjectVisualData {
    QVector<TrackVisual> tracks;
    QVector<ClipVisual> clips;
    QHash<QString, AssetVisual> assets;
    QHash<QString, int> clipIndex;
    QHash<QString, int> trackIndex;
    QHash<QString, PatternVisual> patterns;
    bool cacheValid{};
};

struct TimelineCanvasCache : ProjectVisualData {
    QJsonObject project;
    QJsonObject waveforms;
    std::optional<divisi::TimelineClock> clock;
    bool clockResolved{};
    QJsonObject stagedPreview;
    ProjectVisualData preview;
    QHash<QString, PatternNoteDelta> previewNoteDeltas;
    QSet<QString> previewChangedPatternIds;
    QSet<QString> previewChangedClipIds;
    QVector<ClipVisual> previewDeletedClips;

    bool setProject(const QJsonObject& value);
    bool setWaveformPeaks(const QJsonObject& value);
    bool setStagedPreview(const QJsonObject& value);
    void invalidateProjectCache();
    void ensureProjectCache();
    void rebuildStagedPreviewCache();
};

} // namespace divisi::desktop::timeline_canvas_detail

namespace divisi::desktop {

struct TimelineCanvas::Private {
    enum class Drag { none, pan, scrub, loop, select, clipMove, clipResize, clipTrimLeft,
                      clipTrimRight, clipCreate, noteMove, noteResize, noteVelocity, noteCreate };
    timeline_canvas_detail::TimelineCanvasCache cache;
    double pixelsPerQuarter{56.0};
    double visibleStart{};
    double playhead{};
    double loopStart{};
    double loopEnd{4.0};
    bool loopEnabled{};
    double originalLoopStart{};
    double originalLoopEnd{4.0};
    bool originalLoopEnabled{};
    double selectionStart{};
    double selectionEnd{};
    QStringList selected;
    QString toolMode{QStringLiteral("select")};
    double snap{0.25};
    bool independentCopy{true};
    double rowHeight{44.0};
    double headerHeight{26.0};
    double scrollY{};
    QVariantList trackColors;
    QString clipId;
    QString ghostTrackId;
    int rootPitchClass{-1};
    double keyboardWidth{68.0};
    double rulerHeight{26.0};
    double baseRulerHeight{26.0};
    double velocityLaneHeight{64.0};
    double baseVelocityLaneHeight{64.0};
    double noteHeight{12.0};
    double baseNoteHeight{12.0};
    double textScale{1.0};
    double densityScale{1.0};
    double devicePixelRatio{1.0};
    QMetaObject::Connection windowScreenConnection;
    QMetaObject::Connection windowDprConnection;
    QMetaObject::Connection screenPhysicalDpiConnection;
    QMetaObject::Connection screenLogicalDpiConnection;
    int initialPitch{60};
    int topPitch{84};
    bool topPitchManuallySet{};
    Drag drag{Drag::none};
    QPointF pressPoint;
    QPointF lastPoint;
    double startTime{};
    double endTime{};
    double initialStart{};
    double initialLength{};
    std::uint64_t initialSourceStartFrame{};
    std::uint64_t initialSourceEndFrame{};
    std::uint64_t initialAbsoluteFrameAnchor{};
    std::uint64_t initialAbsoluteDurationFrames{};
    std::uint64_t previewSourceStartFrame{};
    std::uint64_t previewSourceEndFrame{};
    double previewDeltaStart{};
    double previewDeltaLength{};
    int previewPitchDelta{};
    double previewVelocity{-1.0};
    double initialVelocity{-1.0};
    int startTrack{-1};
    int currentTrack{-1};
    QString targetId;
    QString targetPatternId;
    QString gestureKind;
    QString gestureId;
    bool gestureChanged{};
    QRectF selectionRect;
    int dirty{static_cast<int>(timeline_canvas_detail::dirtyAll)};
};

namespace timeline_canvas_detail {

double quarterAtProjectFrame(const divisi::TimelineClock* clock, std::uint64_t frame) noexcept;
std::uint64_t unsignedField(const QJsonObject& object, const QString& key, std::uint64_t fallback = 0);
std::uint64_t sourceEndFrame(const ClipVisual& clip);
std::uint64_t absoluteEndFrame(const ClipVisual& clip);
double clipEndQuarter(const ClipVisual& clip, const divisi::TimelineClock* clock);

const ClipVisual* activeClip(TimelineCanvas::Private& d);
const PatternVisual* activePattern(TimelineCanvas::Private& d);
int fitPitchToPattern(TimelineCanvas::Private& d, QQuickItem* item);

QRectF pianoContentBounds(QQuickItem* item, const TimelineCanvas::Private& d);
QRectF pianoVelocityBounds(QQuickItem* item, const TimelineCanvas::Private& d);
bool containsHalfOpen(const QRectF& bounds, const QPointF& point);
int pianoMinimumPitch(QQuickItem* item, const TimelineCanvas::Private& d);
int velocityNoteAt(const PatternVisual& pattern, QQuickItem* item, const TimelineCanvas::Private& d,
                   double x, double patternOffset, int minPitch);
int pianoPitchAt(const TimelineCanvas::Private& d, double y);
QSGNode* updateScene(TimelineCanvas* item, TimelineCanvas::Private& d, QSGNode* oldNode);

} // namespace timeline_canvas_detail
} // namespace divisi::desktop
