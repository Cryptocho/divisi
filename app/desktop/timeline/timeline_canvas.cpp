#include "timeline_canvas.hpp"
#include "project_clock.hpp"


#include <QColor>
#include <QJsonArray>
#include <QFont>
#include <QFontMetricsF>
#include <QHash>
#include <QImage>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QQuickWindow>
#include <QScreen>
#include <QSGGeometry>
#include <QSGGeometryNode>
#include <QSGImageNode>
#include <QSGVertexColorMaterial>
#include <QUuid>
#include <QWheelEvent>

#include <QSet>
#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>
#include <numeric>
#include <cstdint>
#include <vector>
#include <optional>

namespace divisi::desktop {
namespace {
constexpr quint32 dirtyGrid = 1U << 0U;
constexpr quint32 dirtyContent = 1U << 1U;
constexpr quint32 dirtyOverlay = 1U << 2U;
constexpr quint32 dirtyPlayhead = 1U << 3U;
constexpr quint32 dirtyRulerLabels = 1U << 4U;
constexpr quint32 dirtyKeyboardLabels = 1U << 5U;
constexpr quint32 dirtyLabels = dirtyRulerLabels | dirtyKeyboardLabels;
constexpr quint32 dirtyAll = dirtyGrid | dirtyContent | dirtyOverlay | dirtyPlayhead | dirtyLabels;
constexpr double minPixelsPerQuarter = 4.0;
constexpr double maxPixelsPerQuarter = 1024.0;
constexpr double velocityHandleSpacing = 12.0;
constexpr double velocityHandleWidth = 9.0;
constexpr double velocityHitRadius = 6.5;
constexpr QColor canvasText{0xff, 0xf5, 0xe8};
constexpr QColor accent{0xff, 0xbd, 0x63};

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

struct Quad {
    QRectF rect;
    QColor color;
};
struct SceneRoot final : QSGNode {
    QSGGeometryNode* grid{};
    QSGGeometryNode* content{};
    QSGGeometryNode* overlay{};
    QSGGeometryNode* playhead{};
    QSGImageNode* rulerLabels{};
    QSGImageNode* keyboardLabels{};

    SceneRoot() {
        grid = geometryLayer();
        content = geometryLayer();
        overlay = geometryLayer();
        playhead = geometryLayer();
        appendChildNode(grid);
        appendChildNode(content);
        appendChildNode(overlay);
        appendChildNode(playhead);
    }
    ~SceneRoot() override {
        if (rulerLabels && rulerLabels->texture())
            delete rulerLabels->texture();
        if (keyboardLabels && keyboardLabels->texture())
            delete keyboardLabels->texture();
    }
    static QSGGeometryNode* geometryLayer() {
        auto* node = new QSGGeometryNode;
        auto* geometry = new QSGGeometry(QSGGeometry::defaultAttributes_ColoredPoint2D(), 0);
        geometry->setDrawingMode(QSGGeometry::DrawTriangles);
        node->setGeometry(geometry);
        node->setFlag(QSGNode::OwnsGeometry, true);
        auto* material = new QSGVertexColorMaterial;
        material->setFlag(QSGMaterial::Blending, true);
        node->setMaterial(material);
        node->setFlag(QSGNode::OwnsMaterial, true);
        node->setFlag(QSGNode::OwnedByParent, true);
        return node;
    }
};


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

std::uint64_t roundedFrame(long double frames) {
    if (!(frames > 0.0L)) return 0;
    const long double maxFrame = static_cast<long double>(std::numeric_limits<std::uint64_t>::max());
    if (frames >= maxFrame) return std::numeric_limits<std::uint64_t>::max();
    return static_cast<std::uint64_t>(std::floor(frames + 0.5L));
}

std::uint64_t projectFrameAtQuarter(const divisi::TimelineClock* clock, double quarterNotes) noexcept {
    if (!clock || !std::isfinite(quarterNotes) || quarterNotes <= 0.0) return 0;
    return clock->frame_at_qn_rt(static_cast<long double>(quarterNotes)).value_or(0);
}

double quarterAtProjectFrame(const divisi::TimelineClock* clock, std::uint64_t frame) noexcept {
    if (!clock) return std::numeric_limits<double>::quiet_NaN();
    const long double qn = clock->at_frame(frame).qn;
    return std::isfinite(qn) && qn <= std::numeric_limits<double>::max()
        ? static_cast<double>(qn) : std::numeric_limits<double>::quiet_NaN();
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
std::uint64_t unsignedField(const QJsonObject& object, const QString& key, std::uint64_t fallback = 0) {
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

void appendRect(QVector<Quad>& quads, const QRectF& rect, const QColor& color, const QRectF& bounds) {
    if (rect.width() <= 0.0 || rect.height() <= 0.0 || color.alpha() == 0) return;
    const QRectF clipped = rect.intersected(bounds);
    if (clipped.width() <= 0.0 || clipped.height() <= 0.0) return;
    quads.push_back({clipped, color});
}

void appendLineX(QVector<Quad>& quads, double x, double y, double height, const QColor& color,
                 const QRectF& bounds, double thickness = 1.0, double devicePixelRatio = 1.0) {
    const double ratio = std::max(0.25, devicePixelRatio);
    const double crisp = (std::floor(x * ratio) + 0.5) / ratio;
    const double logicalThickness = static_cast<double>(std::max(1L, std::lround(thickness * ratio))) / ratio;
    appendRect(quads, QRectF(crisp, y, logicalThickness, height), color, bounds);
}

void appendLineY(QVector<Quad>& quads, double x, double y, double width, const QColor& color,
                 const QRectF& bounds, double thickness = 1.0, double devicePixelRatio = 1.0) {
    const double ratio = std::max(0.25, devicePixelRatio);
    const double crisp = (std::floor(y * ratio) + 0.5) / ratio;
    const double logicalThickness = static_cast<double>(std::max(1L, std::lround(thickness * ratio))) / ratio;
    appendRect(quads, QRectF(x, crisp, width, logicalThickness), color, bounds);
}

void appendDashedHorizontal(QVector<Quad>& quads, double x, double y, double width,
                            const QColor& color, const QRectF& bounds, double thickness = 1.4) {
    constexpr double dash = 5.0;
    constexpr double gap = 3.0;
    constexpr double period = dash + gap;
    const double end = std::min(x + width, bounds.right() + dash);
    double position = std::max(x, bounds.left() - dash);
    if (end <= position) return;
    double phase = std::fmod(std::max(0.0, position - x), period);
    if (phase < dash) {
        const double length = std::min(dash - phase, end - position);
        appendLineY(quads, position, y, length, color, bounds, thickness);
        position += length + gap;
    } else {
        position += period - phase;
    }
    for (; position < end; position += period)
        appendLineY(quads, position, y, std::min(dash, end - position), color, bounds, thickness);
}

void appendDashedVertical(QVector<Quad>& quads, double x, double y, double height,
                          const QColor& color, const QRectF& bounds, double thickness = 1.4) {
    constexpr double dash = 5.0;
    constexpr double gap = 3.0;
    for (double offset = 0.0; offset < height; offset += dash + gap)
        appendLineX(quads, x, y + offset, std::min(dash, height - offset), color, bounds, thickness);
}

void appendDashedRect(QVector<Quad>& quads, const QRectF& input, const QColor& color,
                      const QRectF& bounds, double thickness = 1.4) {
    const QRectF rect = input.normalized();
    if (rect.width() < 1.0 || rect.height() < 1.0) return;
    appendDashedHorizontal(quads, rect.left(), rect.top(), rect.width(), color, bounds, thickness);
    appendDashedHorizontal(quads, rect.left(), rect.bottom() - thickness, rect.width(), color, bounds, thickness);
    appendDashedVertical(quads, rect.left(), rect.top(), rect.height(), color, bounds, thickness);
    appendDashedVertical(quads, rect.right() - thickness, rect.top(), rect.height(), color, bounds, thickness);
}

void appendDashedCross(QVector<Quad>& quads, const QRectF& rect, const QColor& color,
                       const QRectF& bounds) {
    const double span = std::min(rect.width(), rect.height());
    for (double offset = 0.0; offset < span; offset += 2.5) {
        const double dot = std::min(2.0, span - offset);
        appendRect(quads, QRectF(rect.left() + offset, rect.top() + offset, dot, dot), color, bounds);
        appendRect(quads, QRectF(rect.right() - offset - dot, rect.top() + offset, dot, dot), color, bounds);
    }
}

QSGGeometry* geometryFor(const QVector<Quad>& quads) {
    auto* geometry = new QSGGeometry(QSGGeometry::defaultAttributes_ColoredPoint2D(), quads.size() * 6);
    geometry->setDrawingMode(QSGGeometry::DrawTriangles);
    auto* vertices = geometry->vertexDataAsColoredPoint2D();
    int cursor = 0;
    for (const auto& quad : quads) {
        const auto& r = quad.rect;
        const auto& c = quad.color;
        const auto put = [&](float x, float y, int at) {
            const int alpha = c.alpha();
            vertices[at].set(x, y,
                static_cast<uchar>((c.red() * alpha + 127) / 255),
                static_cast<uchar>((c.green() * alpha + 127) / 255),
                static_cast<uchar>((c.blue() * alpha + 127) / 255),
                static_cast<uchar>(alpha));
        };
        put(static_cast<float>(r.left()), static_cast<float>(r.top()), cursor++);
        put(static_cast<float>(r.right()), static_cast<float>(r.top()), cursor++);
        put(static_cast<float>(r.right()), static_cast<float>(r.bottom()), cursor++);
        put(static_cast<float>(r.left()), static_cast<float>(r.top()), cursor++);
        put(static_cast<float>(r.right()), static_cast<float>(r.bottom()), cursor++);
        put(static_cast<float>(r.left()), static_cast<float>(r.bottom()), cursor++);
    }
    return geometry;
}

void updateGeometry(QSGGeometryNode* node, const QVector<Quad>& quads) {
    node->setGeometry(geometryFor(quads));
    node->markDirty(QSGNode::DirtyGeometry);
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

QColor pitchColor(double velocity, bool selected) {
    if (selected) return QColor(0xff, 0xbd, 0x63);
    const int lift = static_cast<int>(std::round(std::clamp(velocity, 0.0, 1.0) * 50.0));
    return QColor(0xa1 + lift, 0x78 + lift / 2, 0xd8 + lift / 3);
}

QColor paletteColor(int index) {
    static const QColor colors[] = {QColor("#e7825f"), QColor("#e2b75e"), QColor("#70bd93"),
        QColor("#59b8c6"), QColor("#7f9fe0"), QColor("#bc89d8"), QColor("#d982a6"),
        QColor("#8cbf72")};
    return colors[index % static_cast<int>(std::size(colors))];
}

long double quarterNotes(const divisi::MusicalTime& time) {
    return static_cast<long double>(time.numerator) / static_cast<long double>(time.denominator);
}

void appendMusicalGrid(QVector<Quad>& quads, double visibleStart, double scale, double xOrigin,
                       double width, double top, double bottom, const divisi::TimelineClock* clock,
                       const QRectF& bounds, double devicePixelRatio) {
    if (!clock || scale <= 0.0) return;
    const double visibleEnd = visibleStart + std::max(0.0, width - xOrigin) / scale;
    const bool hasChanges = clock->tempo_map().size() > 1 || clock->meter_map().size() > 1;
    const auto line = [&](long double at, const QColor& color, double thickness = 1.0) {
        const double x = xOrigin + (static_cast<double>(at) - visibleStart) * scale;
        appendLineX(quads, x, top, bottom - top, color, bounds, thickness, devicePixelRatio);
    };

    // Negative QN is a visual pre-roll only; extrapolate the initial meter without
    // feeding negative positions to the canonical nonnegative clock API.
    if (visibleStart < 0.0 && !clock->meter_map().empty()) {
        const auto& first = clock->meter_map().front();
        const long double beatLength = 4.0L / first.denominator;
        const long double barLength = beatLength * first.numerator;
        long double offset = std::floor(static_cast<long double>(visibleStart) / barLength);
        for (std::size_t count = 0; count < 100'000; ++count) {
            const long double barAt = offset * barLength;
            if (!std::isfinite(barAt) || barAt >= 0.0L || barAt > visibleEnd) break;
            if (barAt >= visibleStart)
                line(barAt, QColor(0x67, 0x70, 0x7c, 145));
            if (scale * static_cast<double>(beatLength) >= 6.0) {
                for (std::uint16_t beat = 1; beat < first.numerator; ++beat) {
                    const long double beatAt = barAt + beat * beatLength;
                    if (beatAt >= visibleStart && beatAt <= visibleEnd)
                        line(beatAt, QColor(0x58, 0x60, 0x6b, 90));
                }
            }
            if (scale * static_cast<double>(beatLength) >= 26.0) {
                for (std::uint16_t beat = 0; beat < first.numerator; ++beat) {
                    for (int subdivision = 1; subdivision < 4; ++subdivision) {
                        const long double subdivisionAt =
                            barAt + beat * beatLength + subdivision * beatLength / 4.0L;
                        if (subdivisionAt >= visibleStart && subdivisionAt <= visibleEnd)
                            line(subdivisionAt, QColor(0x50, 0x56, 0x61, 50));
                    }
                }
            }
            const long double nextOffset = offset + 1.0L;
            if (!(nextOffset > offset)) break;
            offset = nextOffset;
        }
    }

    long double at = std::max(0.0, visibleStart);
    try {
        auto position = clock->bar_at_qn(at);
        for (std::size_t count = 0; count < 100'000; ++count) {
            const long double barAt = position.barStart;
            const long double barEnd = position.barEnd;
            if (!(barEnd > barAt) || barAt > visibleEnd) break;
            if (barAt >= visibleStart)
                line(barAt, QColor(0x67, 0x70, 0x7c, 145));

            const long double beatLength = 4.0L / position.denominator;
            if (scale * static_cast<double>(beatLength) >= 6.0) {
                for (std::uint16_t beat = 1; beat < position.numerator; ++beat) {
                    const long double beatAt = barAt + beat * beatLength;
                    if (beatAt >= barEnd) break;
                    line(beatAt, QColor(0x58, 0x60, 0x6b, 90));
                }
            }
            if (scale * static_cast<double>(beatLength) >= 26.0) {
                for (std::uint16_t beat = 0; beat < position.numerator; ++beat) {
                    for (int subdivision = 1; subdivision < 4; ++subdivision) {
                        const long double subdivisionAt =
                            barAt + beat * beatLength + subdivision * beatLength / 4.0L;
                        if (subdivisionAt >= barEnd) break;
                        line(subdivisionAt, QColor(0x50, 0x56, 0x61, 50));
                    }
                }
            }
            if (barEnd >= visibleEnd) break;
            at = barEnd;
            position = clock->bar_at_qn(at);
        }
    } catch (const std::exception&) {
        // Invalid or unrepresentable viewport coordinates must not break scene rendering.
    }

    if (hasChanges) {
        const auto addMapLine = [&](const divisi::MusicalTime& time, const QColor& color) {
            const long double qn = quarterNotes(time);
            if (qn >= visibleStart && qn <= visibleEnd)
                line(qn, color, 1.35);
        };
        for (const auto& point : clock->tempo_map())
            addMapLine(point.at, QColor(0xe2, 0xa2, 0x62, 190));
        for (const auto& point : clock->meter_map())
            addMapLine(point.at, QColor(0x78, 0xb9, 0xc8, 200));
    }
}

QImage transparentLabelStrip(double width, double height, double ratio) {
    const int imageWidth = std::max(1, static_cast<int>(std::ceil(std::max(0.0, width) * ratio)));
    const int imageHeight = std::max(1, static_cast<int>(std::ceil(std::max(0.0, height) * ratio)));
    QImage image(imageWidth, imageHeight, QImage::Format_ARGB32_Premultiplied);
    image.setDevicePixelRatio(ratio);
    image.fill(Qt::transparent);
    return image;
}

QImage renderRulerLabels(TimelineCanvas* item, bool piano, double xOrigin, double rulerHeight,
                         const divisi::TimelineClock* clock, double visibleStart,
                         double scale, double textScale) {
    const double ratio = item->window() ? item->window()->effectiveDevicePixelRatio() : 1.0;
    const double stripWidth = std::max(0.0, item->width() - xOrigin);
    QImage image = transparentLabelStrip(stripWidth, rulerHeight, ratio);
    if (!clock) return image;
    QPainter painter(&image);
    painter.setRenderHint(QPainter::TextAntialiasing, true);
    QFont font = painter.font();
    font.setPixelSize(std::max(8, static_cast<int>(std::lround((piano ? 12.0 : 13.0) * textScale))));
    painter.setFont(font);
    const QFontMetricsF metrics(painter.font());
    const double baseline = (rulerHeight - metrics.height()) * 0.5 + metrics.ascent();
    const QRectF visibleBounds(0.0, 0.0, stripWidth, rulerHeight);
    const double safeScale = std::max(1e-6, scale);
    const double end = visibleStart + stripWidth / safeScale;
    const bool hasChanges = clock->tempo_map().size() > 1 || clock->meter_map().size() > 1;
    const bool showBeats = hasChanges;

    struct Marker { long double at{}; QString text; };
    QVector<Marker> markers;
    const auto addMarker = [&](long double at, const QString& text) {
        for (auto& marker : markers) {
            if (std::abs(marker.at - at) <= 1e-12L) {
                if (!marker.text.isEmpty()) marker.text += QStringLiteral(" · ");
                marker.text += text;
                return;
            }
        }
        markers.push_back({at, text});
    };
    if (hasChanges) {
        if (!clock->tempo_map().empty())
            addMarker(quarterNotes(clock->tempo_map().front().at),
                      QStringLiteral("%1 BPM").arg(clock->tempo_map().front().bpm, 0, 'g', 4));
        if (!clock->meter_map().empty())
            addMarker(quarterNotes(clock->meter_map().front().at),
                      QStringLiteral("%1/%2").arg(clock->meter_map().front().numerator)
                          .arg(clock->meter_map().front().denominator));
        for (std::size_t index = 1; index < clock->tempo_map().size(); ++index) {
            const auto& point = clock->tempo_map()[index];
            addMarker(quarterNotes(point.at), QStringLiteral("%1 BPM").arg(point.bpm, 0, 'g', 4));
        }
        for (std::size_t index = 1; index < clock->meter_map().size(); ++index) {
            const auto& point = clock->meter_map()[index];
            addMarker(quarterNotes(point.at), QStringLiteral("%1/%2").arg(point.numerator).arg(point.denominator));
        }
    }
    std::stable_sort(markers.begin(), markers.end(),
        [](const Marker& left, const Marker& right) { return left.at < right.at; });
    QFont markerFont = font;
    markerFont.setPixelSize(std::max(8, static_cast<int>(std::lround(9.0 * textScale))));
    painter.setFont(markerFont);
    const QFontMetricsF markerMetrics(markerFont);
    const double markerBaseline = std::min(rulerHeight - 1.0, markerMetrics.ascent() + 1.0);
    double lastMarkerRight = -std::numeric_limits<double>::infinity();
    for (const auto& marker : markers) {
        if (marker.at < visibleStart || marker.at > end) continue;
        const double x = (static_cast<double>(marker.at) - visibleStart) * safeScale + 3.0;
        const QRectF textBounds = markerMetrics.tightBoundingRect(marker.text).translated(x, markerBaseline);
        const QRectF pill = textBounds.adjusted(-3.0, -1.0, 3.0, 1.0);
        if (!visibleBounds.contains(pill) || pill.left() < lastMarkerRight + 2.0) continue;
        painter.fillRect(pill, QColor(0x25, 0x2c, 0x32, 230));
        painter.setPen(QColor("#9bd8d0"));
        painter.drawText(QPointF(x, markerBaseline), marker.text);
        lastMarkerRight = pill.right();
    }

    painter.setFont(font);
    painter.setPen(QColor("#eeeae3"));
    double lastLabelRight = -std::numeric_limits<double>::infinity();
    const auto drawLabel = [&](long double at, const QString& label) {
        const double x = (static_cast<double>(at) - visibleStart) * safeScale + 4.0;
        const QRectF glyphBounds = metrics.tightBoundingRect(label).translated(x, baseline)
            .adjusted(-0.5, -0.5, 0.5, 0.5);
        if (visibleBounds.contains(glyphBounds) &&
            glyphBounds.left() >= lastLabelRight + std::max(1.0, textScale)) {
            painter.drawText(QPointF(x, baseline), label);
            lastLabelRight = glyphBounds.right();
        }
    };

    // Pre-roll bars are numbered backwards from the one and only QN-zero label.
    if (visibleStart < 0.0 && !clock->meter_map().empty()) {
        const auto& first = clock->meter_map().front();
        const long double beatLength = 4.0L / first.denominator;
        const long double barLength = beatLength * first.numerator;
        long double offset = std::floor(static_cast<long double>(visibleStart) / barLength);
        const long double lowestLabel = static_cast<long double>(std::numeric_limits<qlonglong>::min());
        const long double highestLabel = static_cast<long double>(std::numeric_limits<qlonglong>::max());
        for (std::size_t count = 0; count < 100'000; ++count) {
            const long double barAt = offset * barLength;
            if (!std::isfinite(barAt) || barAt >= 0.0L || barAt > end) break;
            const long double label = 1.0L + offset;
            if (barAt >= visibleStart && label >= lowestLabel && label <= highestLabel)
                drawLabel(barAt, QString::number(static_cast<qlonglong>(label)));
            const long double nextOffset = offset + 1.0L;
            if (!(nextOffset > offset)) break;
            offset = nextOffset;
        }
    }

    long double at = std::max(0.0, visibleStart);
    try {
        auto position = clock->bar_at_qn(at);
        for (std::size_t count = 0; count < 100'000; ++count) {
            const long double barAt = position.barStart;
            const long double barEnd = position.barEnd;
            if (!(barEnd > barAt) || barAt > end) break;
            const long double beatLength = 4.0L / position.denominator;
            if (showBeats && safeScale * static_cast<double>(beatLength) >= 18.0) {
                for (std::uint16_t beat = 0; beat < position.numerator; ++beat) {
                    const long double beatAt = barAt + beat * beatLength;
                    if (beatAt >= barEnd) break;
                    const auto beatPosition = clock->bar_at_qn(beatAt);
                    drawLabel(beatAt, QStringLiteral("%1.%2").arg(beatPosition.bar).arg(beatPosition.beat));
                }
            } else {
                drawLabel(barAt, QString::number(static_cast<qulonglong>(position.bar)));
            }
            if (barEnd >= end) break;
            at = barEnd;
            position = clock->bar_at_qn(at);
        }
    } catch (const std::exception&) {
        // An invalid or unrepresentable viewport position leaves the ruler unlabelled.
    }
    painter.end();
    return image;
}

QImage renderKeyboardLabels(TimelineCanvas* item, double keyboardWidth, double rulerHeight,
                            double velocityHeight, double topPitch, double noteHeight,
                            double textScale) {
    const double ratio = item->window() ? item->window()->effectiveDevicePixelRatio() : 1.0;
    const double contentHeight = std::max(0.0, item->height() - rulerHeight - velocityHeight);
    QImage image = transparentLabelStrip(keyboardWidth, contentHeight, ratio);
    if (noteHeight <= 0.0) return image;
    QPainter painter(&image);
    painter.setRenderHint(QPainter::TextAntialiasing, true);
    QFont font = painter.font();
    font.setPixelSize(std::max(8, static_cast<int>(std::lround(12.0 * textScale))));
    painter.setFont(font);
    const QFontMetricsF metrics(painter.font());
    const int top = std::clamp(static_cast<int>(std::lround(topPitch)), 0, 127);
    const int bottom = std::max(0, static_cast<int>(top -
        std::floor(contentHeight / noteHeight)));
    static const char* names[] = {"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};
    painter.setPen(QColor("#d3d1cc"));
    const QRectF visibleBounds(0.0, 0.0, keyboardWidth, contentHeight);
    for (int pitch = top; pitch >= bottom; --pitch) {
        if (pitch % 12 != 0) continue;
        const double y = (top - pitch) * noteHeight;
        const double baseline = y + noteHeight * 0.5 + (metrics.ascent() - metrics.descent()) * 0.5;
        const QString label = QString::fromLatin1(names[pitch % 12]) + QString::number(pitch / 12 - 1);
        const double textX = keyboardWidth - 3.0 - metrics.horizontalAdvance(label);
        const QRectF glyphBounds = metrics.tightBoundingRect(label).translated(textX, baseline)
            .adjusted(-0.5, -0.5, 0.5, 0.5);
        if (visibleBounds.contains(glyphBounds))
            painter.drawText(QPointF(textX, baseline), label);
    }
    painter.end();
    return image;
}

void setLabelImage(SceneRoot* root, QSGImageNode*& labelNode, QQuickWindow* window,
                   const QImage& image, const QRectF& rect) {
    if (!window) return;
    QSGTexture* next = window->createTextureFromImage(image);
    if (!next) return;
    if (!labelNode) {
        labelNode = window->createImageNode();
        if (!labelNode) { delete next; return; }
        labelNode->setOwnsTexture(false);
        labelNode->setFlag(QSGNode::OwnedByParent, true);
    }
    QSGTexture* old = labelNode->texture();
    labelNode->setTexture(next);
    if (old) delete old;
    labelNode->setRect(rect);
    labelNode->markDirty(QSGNode::DirtyMaterial);
    if (!labelNode->parent()) root->appendChildNode(labelNode);
}

bool isWhiteKey(int pitchClass) {
    return pitchClass == 0 || pitchClass == 2 || pitchClass == 4 || pitchClass == 5 ||
           pitchClass == 7 || pitchClass == 9 || pitchClass == 11;
}

} // namespace

struct TimelineCanvas::Private {
    enum class Drag { none, pan, scrub, loop, select, clipMove, clipResize, clipTrimLeft,
                      clipTrimRight, clipCreate, noteMove, noteResize, noteVelocity, noteCreate };
    QJsonObject project;
    QJsonObject waveforms;
    std::optional<divisi::TimelineClock> clock;
    bool clockResolved{};
    QVector<TrackVisual> tracks;
    QVector<ClipVisual> clips;
    QHash<QString, AssetVisual> assets;
    QHash<QString, int> clipIndex;
    QJsonObject stagedPreview;
    QJsonObject previewProject;
    QVector<TrackVisual> previewTracks;
    QVector<ClipVisual> previewClips;
    QHash<QString, int> previewClipIndex;
    QHash<QString, int> previewTrackIndex;
    QHash<QString, PatternVisual> previewPatterns;
    QHash<QString, PatternNoteDelta> previewNoteDeltas;
    QSet<QString> previewChangedPatternIds;
    QSet<QString> previewChangedClipIds;
    QVector<ClipVisual> previewDeletedClips;
    QHash<QString, int> trackIndex;
    QHash<QString, PatternVisual> patterns;
    bool cacheValid{};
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
    int dirty{static_cast<int>(dirtyAll)};
};

namespace {
void markDirty(TimelineCanvas::Private& d, quint32 flags) {
    d.dirty |= static_cast<int>(flags);
}

void ensureProjectCache(TimelineCanvas::Private& d) {
    if (d.cacheValid) return;
    d.tracks.clear();
    d.clips.clear();
    d.assets.clear();
    d.clipIndex.clear();
    d.trackIndex.clear();
    d.patterns.clear();
    const auto tracks = d.project.value(QStringLiteral("tracks")).toArray();
    d.tracks.reserve(tracks.size());
    for (const auto& value : tracks) {
        const auto object = value.toObject();
        d.tracks.push_back({object.value(QStringLiteral("id")).toString(),
            object.value(QStringLiteral("name")).toString(), object.value(QStringLiteral("kind")).toString(),
            object.value(QStringLiteral("color")).toString(), object.value(QStringLiteral("order")).toInt()});
    }
    std::stable_sort(d.tracks.begin(), d.tracks.end(), [](const auto& left, const auto& right) {
        return left.order < right.order || (left.order == right.order && left.id < right.id);
    });
    for (int i = 0; i < d.tracks.size(); ++i) d.trackIndex.insert(d.tracks[i].id, i);
    for (const auto& value : d.project.value(QStringLiteral("assets")).toArray()) {
        const auto object = value.toObject();
        AssetVisual asset;
        asset.id = object.value(QStringLiteral("id")).toString();
        asset.contentHash = object.value(QStringLiteral("content_hash")).toString();
        asset.sampleRate = object.value(QStringLiteral("sample_rate")).toDouble();
        asset.frames = unsignedField(object, QStringLiteral("frames"));
        const auto peaks = d.waveforms.value(asset.id).toObject();
        const double peakRate = peaks.value(QStringLiteral("source_sample_rate")).toDouble();
        const std::uint64_t peakFrames = unsignedField(peaks, QStringLiteral("source_frame_count"));
        if (peakRate > 0.0 && std::isfinite(peakRate)) asset.sampleRate = peakRate;
        if (peakFrames > 0) asset.frames = peakFrames;
        if (!asset.id.isEmpty()) d.assets.insert(asset.id, std::move(asset));
    }
    const auto patterns = d.project.value(QStringLiteral("patterns")).toArray();
    d.patterns.reserve(patterns.size());
    for (const auto& value : patterns) {
        const auto object = value.toObject();
        PatternVisual pattern;
        pattern.id = object.value(QStringLiteral("id")).toString();
        pattern.name = object.value(QStringLiteral("name")).toString();
        pattern.loopDuration = timeField(object, QStringLiteral("loop_duration"));
        pattern.notes = readNotes(object.value(QStringLiteral("notes")).toArray());
        sortPattern(pattern);
        d.patterns.insert(pattern.id, std::move(pattern));
    }
    const auto clips = d.project.value(QStringLiteral("clips")).toArray();
    d.clips.reserve(clips.size());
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
        const auto asset = d.assets.constFind(clip.assetId);
        if (asset != d.assets.cend()) {
            clip.sourceRate = asset->sampleRate;
            clip.sourceFrames = asset->frames;
        } else {
            const auto waveform = d.waveforms.value(clip.assetId).toObject();
            clip.sourceRate = waveform.value(QStringLiteral("source_sample_rate")).toDouble();
            clip.sourceFrames = unsignedField(waveform, QStringLiteral("source_frame_count"));
        }
        if (clip.timebase == QStringLiteral("absolute")) {
            if (!d.clock) continue;
            const std::uint64_t endFrame = absoluteEndFrame(clip);
            if (endFrame <= clip.absoluteFrameAnchor) continue;
            clip.start = quarterAtProjectFrame(&*d.clock, clip.absoluteFrameAnchor);
            clip.length = quarterAtProjectFrame(&*d.clock, endFrame) - clip.start;
            if (!std::isfinite(clip.start) || !std::isfinite(clip.length) || clip.length <= 0.0) continue;
        }
        d.clips.push_back(std::move(clip));
    }
    std::stable_sort(d.clips.begin(), d.clips.end(), [](const auto& left, const auto& right) {
        return left.start < right.start || (left.start == right.start && left.id < right.id);
    });
    for (int i = 0; i < d.clips.size(); ++i) d.clipIndex.insert(d.clips[i].id, i);
    d.cacheValid = true;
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

void rebuildStagedPreviewCache(TimelineCanvas::Private& d) {
    d.previewProject = {};
    d.previewTracks.clear();
    d.previewClips.clear();
    d.previewClipIndex.clear();
    d.previewTrackIndex.clear();
    d.previewPatterns.clear();
    d.previewNoteDeltas.clear();
    d.previewChangedPatternIds.clear();
    d.previewChangedClipIds.clear();
    d.previewDeletedClips.clear();
    if (!d.stagedPreview.value(QStringLiteral("valid")).toBool() ||
        !d.stagedPreview.value(QStringLiteral("project")).isObject())
        return;

    ensureProjectCache(d);
    TimelineCanvas::Private candidate;
    candidate.project = d.stagedPreview.value(QStringLiteral("project")).toObject();
    candidate.waveforms = d.waveforms;
    candidate.clock = sameClockProjection(candidate.project, d.project)
        ? d.clock : clockFromJson(candidate.project);
    candidate.clockResolved = true;
    ensureProjectCache(candidate);
    d.previewProject = candidate.project;
    d.previewTracks = std::move(candidate.tracks);
    d.previewClips = std::move(candidate.clips);
    d.previewClipIndex = std::move(candidate.clipIndex);
    d.previewTrackIndex = std::move(candidate.trackIndex);
    d.previewPatterns = std::move(candidate.patterns);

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
            d.previewChangedPatternIds.insert(id);
        d.previewNoteDeltas.insert(id, std::move(delta));
    };

    QSet<QString> patternIds;
    for (auto it = d.patterns.cbegin(); it != d.patterns.cend(); ++it) patternIds.insert(it.key());
    for (auto it = d.previewPatterns.cbegin(); it != d.previewPatterns.cend(); ++it) patternIds.insert(it.key());
    for (const QString& id : std::as_const(patternIds)) {
        const auto current = d.patterns.constFind(id);
        const auto proposed = d.previewPatterns.constFind(id);
        makeDelta(id, current == d.patterns.cend() ? nullptr : &current.value(),
                  proposed == d.previewPatterns.cend() ? nullptr : &proposed.value());
    }

    for (const auto& proposed : std::as_const(d.previewClips)) {
        const int currentIndex = d.clipIndex.value(proposed.id, -1);
        const auto current = currentIndex >= 0 ? &d.clips[currentIndex] : nullptr;
        const bool patternChanged = d.previewChangedPatternIds.contains(proposed.patternId) ||
            (current && d.previewChangedPatternIds.contains(current->patternId));
        if (!current || !sameVisualClip(*current, proposed) || patternChanged)
            d.previewChangedClipIds.insert(proposed.id);
    }
    for (const auto& current : std::as_const(d.clips)) {
        if (d.previewClipIndex.contains(current.id)) continue;
        d.previewDeletedClips.push_back(current);
        d.previewChangedClipIds.insert(current.id);
    }
}

QColor trackColor(const TimelineCanvas::Private& d, int trackIndex, const TrackVisual* track) {
    if (track) {
        const QColor color(track->color);
        if (color.isValid()) return color;
    }
    if (trackIndex >= 0 && trackIndex < d.trackColors.size()) {
        const QColor color = d.trackColors[trackIndex].value<QColor>();
        if (color.isValid()) return color;
        const QColor parsed(d.trackColors[trackIndex].toString());
        if (parsed.isValid()) return parsed;
    }
    return paletteColor(std::max(0, trackIndex));
}

bool isSelected(const TimelineCanvas::Private& d, const QString& id) {
    return d.selected.contains(id);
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
    return index >= 0 && index < d.tracks.size() ? index : -1;
}
bool canMoveSelectionToTrack(TimelineCanvas::Private& d, int track) {
    if (track < 0 || track >= d.tracks.size()) return false;
    ensureProjectCache(d);
    const QString targetKind = d.tracks[track].kind;
    for (const auto& clip : d.clips) {
        if (!d.selected.contains(clip.id)) continue;
        const int sourceTrack = d.trackIndex.value(clip.trackId, -1);
        if (sourceTrack < 0 || d.tracks[sourceTrack].kind != targetKind) return false;
    }
    return true;
}

int clipAt(TimelineCanvas::Private& d, double x, double y, double width) {
    ensureProjectCache(d);
    const int row = trackAt(d, y);
    if (row < 0 || d.pixelsPerQuarter <= 0.0) return -1;
    const double time = d.visibleStart + x / d.pixelsPerQuarter;
    const int upper = static_cast<int>(std::upper_bound(d.clips.cbegin(), d.clips.cend(), time,
        [](double value, const ClipVisual& clip) { return value < clip.start; }) - d.clips.cbegin());
    const TrackVisual* track = &d.tracks[row];
    Q_UNUSED(track);
    for (int index = upper - 1; index >= 0; --index) {
        const auto& clip = d.clips[index];
        if (clip.start + clip.length <= time) continue;
        if (d.trackIndex.value(clip.trackId, -1) != row) continue;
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


void appendLoopAndSelection(QVector<Quad>& quads, TimelineCanvas* item, TimelineCanvas::Private& d,
                            double xOrigin, double yTop, double yBottom, const QRectF& bounds) {
    if (d.loopEnabled) {
        const double left = xOrigin + (d.loopStart - d.visibleStart) * d.pixelsPerQuarter;
        const double right = xOrigin + (d.loopEnd - d.visibleStart) * d.pixelsPerQuarter;
        appendRect(quads, QRectF(left, yTop, right - left, yBottom - yTop), QColor(0xff, 0xbd, 0x63, 24), bounds);
        appendLineX(quads, left, yTop, yBottom - yTop, QColor(0xff, 0xbd, 0x63, 150), bounds);
        appendLineX(quads, right, yTop, yBottom - yTop, QColor(0xff, 0xbd, 0x63, 150), bounds);
    }
    if (d.selectionEnd > d.selectionStart) {
        const double left = xOrigin + (d.selectionStart - d.visibleStart) * d.pixelsPerQuarter;
        const double right = xOrigin + (d.selectionEnd - d.visibleStart) * d.pixelsPerQuarter;
        appendRect(quads, QRectF(left, yTop, right - left, yBottom - yTop), QColor(0x96, 0x86, 0xd8, 28), bounds);
    }
    if (d.drag == TimelineCanvas::Private::Drag::select && !d.selectionRect.isNull()) {
        appendRect(quads, d.selectionRect.normalized(), QColor(0xff, 0xbd, 0x63, 35), bounds);
        const QRectF r = d.selectionRect.normalized();
        appendLineY(quads, r.left(), r.top(), r.width(), QColor(0xff, 0xbd, 0x63, 210), bounds);
        appendLineY(quads, r.left(), r.bottom(), r.width(), QColor(0xff, 0xbd, 0x63, 210), bounds);
        appendLineX(quads, r.left(), r.top(), r.height(), QColor(0xff, 0xbd, 0x63, 210), bounds);
        appendLineX(quads, r.right(), r.top(), r.height(), QColor(0xff, 0xbd, 0x63, 210), bounds);
    }
    Q_UNUSED(item);
}

void arrangeGrid(QVector<Quad>& quads, TimelineCanvas* item, TimelineCanvas::Private& d,
                 const QRectF& bounds) {
    ensureProjectCache(d);
    appendRect(quads, QRectF(0, 0, item->width(), d.headerHeight), QColor("#20242a"), bounds);
    appendLineY(quads, 0, d.headerHeight, item->width(), QColor("#3b4048"), bounds, 1.0, d.devicePixelRatio);
    appendMusicalGrid(quads, d.visibleStart, d.pixelsPerQuarter, 0.0, item->width(),
                      0.0, item->height(), d.clock ? &*d.clock : nullptr, bounds, d.devicePixelRatio);
    for (int index = 0; index <= d.tracks.size(); ++index) {
        const double y = d.headerHeight + index * d.rowHeight - d.scrollY;
        appendLineY(quads, 0, y, item->width(), QColor(0x66, 0x6d, 0x78, 75), bounds, 1.0, d.devicePixelRatio);
    }
}

void appendStagedClipOutlines(QVector<Quad>& quads, QQuickItem* item,
                              TimelineCanvas::Private& d, const QRectF& bounds) {
    if (!d.stagedPreview.value(QStringLiteral("valid")).toBool() || d.tracks.isEmpty()) return;
    const double visibleEnd = d.visibleStart + item->width() / std::max(1.0, d.pixelsPerQuarter);
    const QColor proposedColor("#d7c3f2");
    const QColor removedColor("#e8b69f");
    const auto draw = [&](const ClipVisual& clip, bool removed) {
        if (clip.length <= 0.0 || clip.start + clip.length < d.visibleStart || clip.start > visibleEnd) return;
        int row = d.trackIndex.value(clip.trackId, -1);
        if (row < 0) row = d.previewTrackIndex.value(clip.trackId, 0);
        row = std::clamp(row, 0, static_cast<int>(d.tracks.size()) - 1);
        const double x = (clip.start - d.visibleStart) * d.pixelsPerQuarter;
        const double y = d.headerHeight + row * d.rowHeight - d.scrollY + 3.0;
        const double width = std::max(2.0, clip.length * d.pixelsPerQuarter);
        const double height = std::max(2.0, d.rowHeight - 6.0);
        const QRectF rect(x, y, width, height);
        appendDashedRect(quads, rect, removed ? removedColor : proposedColor, bounds, 1.5);
        if (removed) appendDashedCross(quads, rect, removedColor, bounds);
    };
    for (const auto& clip : std::as_const(d.previewClips))
        if (d.previewChangedClipIds.contains(clip.id)) draw(clip, false);
    for (const auto& clip : std::as_const(d.previewDeletedClips)) draw(clip, true);
}

void appendArrangementPatternNoteMarks(QVector<Quad>& quads, QQuickItem* item,
                                       TimelineCanvas::Private& d, const ClipVisual& clip,
                                       const PatternVisual& pattern,
                                       const QVector<NoteVisual>& notes, bool removed,
                                       const QRectF& bounds) {
    if (notes.isEmpty() || clip.length <= 0.0 || d.tracks.isEmpty()) return;
    const double visibleEnd = d.visibleStart + item->width() / std::max(1.0, d.pixelsPerQuarter);
    const double clipEnd = clip.start + clip.length;
    if (clipEnd <= d.visibleStart || clip.start >= visibleEnd) return;
    int row = d.trackIndex.value(clip.trackId, -1);
    if (row < 0) row = d.previewTrackIndex.value(clip.trackId, 0);
    row = std::clamp(row, 0, static_cast<int>(d.tracks.size()) - 1);
    int minPitch = 127, maxPitch = 0;
    for (const auto& note : pattern.notes) {
        minPitch = std::min(minPitch, note.pitch + clip.transpose);
        maxPitch = std::max(maxPitch, note.pitch + clip.transpose);
    }
    if (pattern.notes.isEmpty()) return;
    const double top = d.headerHeight + row * d.rowHeight - d.scrollY + 3.0;
    const double height = std::max(2.0, d.rowHeight - 6.0);
    const double clipX = (clip.start - d.visibleStart) * d.pixelsPerQuarter;
    const double clipWidth = std::max(1.0, clip.length * d.pixelsPerQuarter);
    const double noteAreaTop = top + height * 0.17;
    const double noteAreaHeight = std::max(2.0, height * 0.63);
    const double pitchStep = noteAreaHeight / std::max(1, maxPitch - minPitch + 1);
    const double loopLength = pattern.loopDuration > 0.0 ? pattern.loopDuration : clip.length;
    const int repeats = clip.loop && loopLength > 0.0
        ? std::min(1024, static_cast<int>(std::ceil(clip.length / loopLength))) : 1;
    const QColor color = removed ? QColor("#e8b69f") : QColor("#d7c3f2");
    for (const auto& note : notes) {
        int firstRepeat = 0, lastRepeat = repeats - 1;
        if (clip.loop && loopLength > 0.0) {
            const double eventStart = clip.start + note.start - clip.sourceOffset;
            const double firstVisible = std::ceil(
                (d.visibleStart - eventStart - note.length) / loopLength);
            const double lastVisible = std::floor((visibleEnd - eventStart) / loopLength);
            if (lastVisible < 0.0 || firstVisible >= repeats) continue;
            firstRepeat = static_cast<int>(std::max(0.0, firstVisible));
            lastRepeat = static_cast<int>(std::min(static_cast<double>(repeats - 1), lastVisible));
        }
        for (int repeat = firstRepeat; repeat <= lastRepeat; ++repeat) {
            const double noteStart = note.start - clip.sourceOffset + (clip.loop ? repeat * loopLength : 0.0);
            if (noteStart < 0.0 || noteStart > clip.length) continue;
            const double noteEnd = std::min(clip.length, noteStart + note.length);
            if (noteEnd <= noteStart) continue;
            const double eventStart = clip.start + noteStart;
            const double eventEnd = clip.start + noteEnd;
            if (eventEnd <= d.visibleStart || eventStart >= visibleEnd) continue;
            const double x = clipX + noteStart / clip.length * clipWidth;
            const double noteWidth = std::max(1.2, (noteEnd - noteStart) / clip.length * clipWidth);
            const int pitch = std::clamp(note.pitch + clip.transpose, 0, 127);
            const double y = noteAreaTop + (maxPitch - pitch) * pitchStep;
            const QRectF rect(x, y, noteWidth, std::max(1.2, pitchStep * 0.68));
            appendDashedRect(quads, rect, color, bounds, 1.2);
            if (removed) appendDashedCross(quads, rect, color, bounds);
        }
    }
}

void appendStagedArrangementNoteOutlines(QVector<Quad>& quads, QQuickItem* item,
                                         TimelineCanvas::Private& d, const QRectF& bounds) {
    if (!d.stagedPreview.value(QStringLiteral("valid")).toBool()) return;
    const auto drawAll = [&](const ClipVisual& clip, const PatternVisual& pattern, bool removed) {
        appendArrangementPatternNoteMarks(quads, item, d, clip, pattern, pattern.notes, removed, bounds);
    };
    for (const auto& candidateClip : std::as_const(d.previewClips)) {
        if (!d.previewChangedClipIds.contains(candidateClip.id)) continue;
        const auto candidatePatternIt = d.previewPatterns.constFind(candidateClip.patternId);
        if (candidatePatternIt == d.previewPatterns.cend()) continue;
        const int baseClipIndex = d.clipIndex.value(candidateClip.id, -1);
        const ClipVisual* baseClip = baseClipIndex >= 0 ? &d.clips[baseClipIndex] : nullptr;
        const PatternVisual* basePattern = nullptr;
        if (baseClip) {
            const auto found = d.patterns.constFind(baseClip->patternId);
            if (found != d.patterns.cend()) basePattern = &found.value();
        }
        if (!baseClip || !basePattern) {
            drawAll(candidateClip, candidatePatternIt.value(), false);
            continue;
        }
        if (baseClip->patternId != candidateClip.patternId) {
            drawAll(*baseClip, *basePattern, true);
            drawAll(candidateClip, candidatePatternIt.value(), false);
            continue;
        }
        const bool contextChanged =
            std::abs(baseClip->start - candidateClip.start) > 1e-9 ||
            std::abs(baseClip->length - candidateClip.length) > 1e-9 ||
            std::abs(baseClip->sourceOffset - candidateClip.sourceOffset) > 1e-9 ||
            baseClip->trackId != candidateClip.trackId ||
            baseClip->transpose != candidateClip.transpose ||
            baseClip->loop != candidateClip.loop;
        if (contextChanged) drawAll(candidateClip, candidatePatternIt.value(), false);
        const auto delta = d.previewNoteDeltas.constFind(candidateClip.patternId);
        if (delta == d.previewNoteDeltas.cend()) continue;
        if (!contextChanged)
            appendArrangementPatternNoteMarks(quads, item, d, candidateClip,
                candidatePatternIt.value(), delta->addedOrChanged, false, bounds);
        appendArrangementPatternNoteMarks(quads, item, d, *baseClip, *basePattern,
            delta->removed, true, bounds);
    }
    for (const auto& deletedClip : std::as_const(d.previewDeletedClips)) {
        const auto pattern = d.patterns.constFind(deletedClip.patternId);
        if (pattern != d.patterns.cend()) drawAll(deletedClip, pattern.value(), true);
    }
}
void arrangeContent(QVector<Quad>& quads, TimelineCanvas* item, TimelineCanvas::Private& d,
                    const QRectF& bounds) {
    ensureProjectCache(d);
    const double visibleEnd = d.visibleStart + item->width() / std::max(1.0, d.pixelsPerQuarter);
    for (const auto& clip : d.clips) {
        const int sourceRow = d.trackIndex.value(clip.trackId, -1);
        const bool moving = d.drag == TimelineCanvas::Private::Drag::clipMove && d.selected.contains(clip.id);
        const int rowDelta = d.currentTrack - d.startTrack;
        const int row = moving ? sourceRow + rowDelta : sourceRow;
        const double previewStart = moving ? d.previewDeltaStart : 0.0;
        if (row < 0 || row >= d.tracks.size() ||
            clip.start + previewStart + clip.length < d.visibleStart ||
            clip.start + previewStart > visibleEnd) continue;
        const double top = d.headerHeight + row * d.rowHeight - d.scrollY + 3.0;
        const double height = std::max(2.0, d.rowHeight - 6.0);
        double start = clip.start + previewStart +
            (clip.id == d.targetId && !moving ? d.previewDeltaStart : 0.0);
        double length = clip.length + (clip.id == d.targetId ? d.previewDeltaLength : 0.0);
        if (length <= 0.05) length = 0.05;
        const double x = (start - d.visibleStart) * d.pixelsPerQuarter;
        const double width = std::max(1.0, length * d.pixelsPerQuarter);
        const QRectF clipRect(x, top, width, height);
        const QColor color = trackColor(d, row, &d.tracks[row]);
        const QColor body = color.darker(265);
        appendRect(quads, clipRect, body, bounds);
        if (clip.id == d.targetId && d.drag == TimelineCanvas::Private::Drag::clipCreate)
            appendRect(quads, clipRect, QColor(0xff, 0xbd, 0x63, 70), bounds);
        if (!clip.assetId.isEmpty() && clip.sourceFrames > 0) {
            const QJsonValue waveform = d.waveforms.value(clip.assetId);
            const QJsonObject waveformInfo = waveform.toObject();
            const QJsonArray peaks = waveform.isArray() ? waveform.toArray()
                : waveformInfo.value(QStringLiteral("peaks")).toArray();
            const std::uint64_t firstPeakFrame = unsignedField(waveformInfo, QStringLiteral("first_frame"));
            const std::uint64_t peakFrameCount = unsignedField(waveformInfo,
                QStringLiteral("frame_count"), clip.sourceFrames);
            const std::uint64_t sourceStartFrame =
                clip.id == d.targetId && (d.drag == TimelineCanvas::Private::Drag::clipTrimLeft ||
                                          d.drag == TimelineCanvas::Private::Drag::clipTrimRight)
                    ? d.previewSourceStartFrame : clip.sourceStartFrame;
            const std::uint64_t storedEnd = clip.id == d.targetId &&
                (d.drag == TimelineCanvas::Private::Drag::clipTrimLeft ||
                 d.drag == TimelineCanvas::Private::Drag::clipTrimRight)
                    ? d.previewSourceEndFrame : clip.sourceEndFrame;
            const std::uint64_t sourceEndFrame = storedEnd > sourceStartFrame
                ? storedEnd : clip.sourceFrames;
            const std::uint64_t sourceSpan = sourceEndFrame > sourceStartFrame
                ? sourceEndFrame - sourceStartFrame : 0;
            if (!peaks.isEmpty() && sourceSpan > 0 && peakFrameCount > 0) {
                const double maxAmp = height * 0.24;
                const double leftCenter = top + height * 0.30;
                const double rightCenter = top + height * 0.70;
                const QColor waveformColor = d.tracks[row].kind == QStringLiteral("reference")
                    ? QColor(0xc2, 0xa9, 0xe6, 225) : QColor(0xa5, 0xd3, 0xc0, 225);
                for (qsizetype i = 0; i < peaks.size(); ++i) {
                    const QJsonValue peakValue = peaks[i];
                    const QJsonObject peak = peakValue.toObject();
                    const std::uint64_t defaultBinStart = firstPeakFrame +
                        peakFrameCount * static_cast<std::uint64_t>(i) / static_cast<std::uint64_t>(peaks.size());
                    const std::uint64_t defaultBinEnd = firstPeakFrame +
                        peakFrameCount * static_cast<std::uint64_t>(i + 1) / static_cast<std::uint64_t>(peaks.size());
                    const std::uint64_t binStart = unsignedField(peak, QStringLiteral("start_frame"), defaultBinStart);
                    const std::uint64_t binLength = unsignedField(peak, QStringLiteral("frames"),
                        defaultBinEnd > defaultBinStart ? defaultBinEnd - defaultBinStart : 0);
                    if (binLength == 0 || binStart > std::numeric_limits<std::uint64_t>::max() - binLength) continue;
                    const std::uint64_t binEnd = binStart + binLength;
                    const std::uint64_t visibleSourceStart = std::max(sourceStartFrame, binStart);
                    const std::uint64_t visibleSourceEnd = std::min(sourceEndFrame, binEnd);
                    if (visibleSourceEnd <= visibleSourceStart) continue;
                    const double x0 = x + static_cast<double>(visibleSourceStart - sourceStartFrame) /
                        static_cast<double>(sourceSpan) * width;
                    const double x1 = x + static_cast<double>(visibleSourceEnd - sourceStartFrame) /
                        static_cast<double>(sourceSpan) * width;
                    double minLeft = 0.0, maxLeft = 0.0, minRight = 0.0, maxRight = 0.0;
                    if (peakValue.isDouble()) {
                        const double amplitude = std::abs(peakValue.toDouble());
                        minLeft = minRight = -amplitude;
                        maxLeft = maxRight = amplitude;
                    } else if (peak.contains(QStringLiteral("min_left"))) {
                        minLeft = peak.value(QStringLiteral("min_left")).toDouble();
                        maxLeft = peak.value(QStringLiteral("max_left")).toDouble();
                        minRight = peak.value(QStringLiteral("min_right")).toDouble(minLeft);
                        maxRight = peak.value(QStringLiteral("max_right")).toDouble(maxLeft);
                    } else {
                        minLeft = peak.value(QStringLiteral("min")).toDouble();
                        maxLeft = peak.value(QStringLiteral("max")).toDouble();
                        minRight = minLeft;
                        maxRight = maxLeft;
                    }
                    if (!std::isfinite(minLeft) || !std::isfinite(maxLeft) ||
                        !std::isfinite(minRight) || !std::isfinite(maxRight)) continue;
                    const double leftTop = leftCenter - std::clamp(maxLeft, -1.0, 1.0) * maxAmp;
                    const double leftBottom = leftCenter - std::clamp(minLeft, -1.0, 1.0) * maxAmp;
                    const double rightTop = rightCenter - std::clamp(maxRight, -1.0, 1.0) * maxAmp;
                    const double rightBottom = rightCenter - std::clamp(minRight, -1.0, 1.0) * maxAmp;
                    appendRect(quads, QRectF(x0, leftTop, std::max(1.0, x1 - x0), leftBottom - leftTop),
                               waveformColor, bounds);
                    appendRect(quads, QRectF(x0, rightTop, std::max(1.0, x1 - x0), rightBottom - rightTop),
                               waveformColor, bounds);
                }
            }
        }
        const auto pattern = d.patterns.constFind(clip.patternId);
        if (pattern != d.patterns.cend() && !pattern->notes.isEmpty()) {
            int minPitch = 127, maxPitch = 0;
            for (const auto& note : pattern->notes) {
                minPitch = std::min(minPitch, note.pitch + clip.transpose);
                maxPitch = std::max(maxPitch, note.pitch + clip.transpose);
            }
            const double noteAreaTop = top + height * 0.17;
            const double noteAreaHeight = std::max(2.0, height * 0.63);
            const double pitchRange = std::max(1, maxPitch - minPitch + 1);
            const double pitchStep = noteAreaHeight / pitchRange;
            const double loopLength = pattern->loopDuration > 0.0 ? pattern->loopDuration : clip.length;
            const int repeats = clip.loop && loopLength > 0.0
                ? std::min(1024, static_cast<int>(std::ceil(clip.length / loopLength))) : 1;
            for (int repeat = 0; repeat < repeats; ++repeat) {
                const double repeatOffset = clip.loop ? repeat * loopLength : 0.0;
                for (const auto& note : pattern->notes) {
                    const double noteStart = note.start - clip.sourceOffset + repeatOffset;
                    if (noteStart < 0.0 || noteStart > clip.length) continue;
                    const double noteEnd = std::min(clip.length, noteStart + note.length);
                    if (noteEnd <= noteStart) continue;
                    const double nx = x + noteStart / clip.length * width;
                    const double nw = std::max(1.2, (noteEnd - noteStart) / clip.length * width);
                    const int pitch = std::clamp(note.pitch + clip.transpose, 0, 127);
                    const double ny = noteAreaTop + (maxPitch - pitch) * pitchStep;
                    appendRect(quads, QRectF(nx, ny, nw, std::max(1.2, pitchStep * 0.68)),
                               QColor(color.red(), color.green(), color.blue(), 215), bounds);
                }
            }
        }
        appendLineY(quads, x, top, width, QColor(color.lighter(150)), bounds, 1.0);
        appendLineY(quads, x, top + height - 1.0, width, QColor(0x0e, 0x11, 0x15, 190), bounds, 1.0);
        appendLineX(quads, x, top, height, QColor(color.lighter(145)), bounds, 1.0);
        appendLineX(quads, x + width - 1.0, top, height, QColor(0x0e, 0x11, 0x15, 210), bounds, 1.0);
        if (!clip.assetId.isEmpty() && clip.sourceRate > 0.0 && clip.sourceFrames > 0 &&
            sourceEndFrame(clip) > clip.sourceStartFrame) {
            const double gripWidth = std::min(width * 0.5, std::max(2.0, 2.0 * d.textScale));
            const double gripHeight = std::min(height * 0.65, std::max(6.0, 14.0 * d.densityScale));
            const double gripTop = top + (height - gripHeight) * 0.5;
            const QColor gripColor = d.tracks[row].kind == QStringLiteral("reference")
                ? QColor("#d2b9f4") : QColor("#d0e6dc");
            appendRect(quads, QRectF(x, gripTop, gripWidth, gripHeight), gripColor, bounds);
            appendRect(quads, QRectF(x + width - gripWidth, gripTop, gripWidth, gripHeight), gripColor, bounds);
        }
        if (isSelected(d, clip.id)) {
            appendLineY(quads, x, top, width, accent, bounds, 2.0);
            appendLineY(quads, x, top + height - 2.0, width, accent, bounds, 2.0);
            appendLineX(quads, x, top, height, accent, bounds, 2.0);
            appendLineX(quads, x + width - 2.0, top, height, accent, bounds, 2.0);
        }
    }
    appendStagedClipOutlines(quads, item, d, bounds);
    appendStagedArrangementNoteOutlines(quads, item, d, bounds);
    if (d.drag == TimelineCanvas::Private::Drag::clipCreate &&
        d.currentTrack >= 0 && d.currentTrack < d.tracks.size()) {
        const double top = d.headerHeight + d.currentTrack * d.rowHeight - d.scrollY + 3.0;
        const double height = std::max(2.0, d.rowHeight - 6.0);
        const double start = d.initialStart;
        const double length = std::max(0.05, d.initialLength + d.previewDeltaLength);
        const double x = (start - d.visibleStart) * d.pixelsPerQuarter;
        const double width = std::max(1.0, length * d.pixelsPerQuarter);
        appendRect(quads, QRectF(x, top, width, height), QColor(0xff, 0xbd, 0x63, 55), bounds);
        appendLineY(quads, x, top, width, accent, bounds, 1.5);
        appendLineY(quads, x, top + height - 1.5, width, accent, bounds, 1.5);
        appendLineX(quads, x, top, height, accent, bounds, 1.5);
        appendLineX(quads, x + width - 1.5, top, height, accent, bounds, 1.5);
    }
}
QRectF pianoContentBounds(QQuickItem* item, const TimelineCanvas::Private& d) {
    const double left = std::clamp(d.keyboardWidth, 0.0, item->width());
    const double top = std::clamp(d.rulerHeight, 0.0, item->height());
    const double bottom = std::clamp(item->height() - d.velocityLaneHeight, top, item->height());
    return QRectF(left, top, std::max(0.0, item->width() - left), std::max(0.0, bottom - top));
}

QRectF pianoVelocityBounds(QQuickItem* item, const TimelineCanvas::Private& d) {
    const QRectF content = pianoContentBounds(item, d);
    const double bottom = content.bottom();
    return QRectF(content.left(), bottom, content.width(),
                  std::max(0.0, item->height() - bottom));
}

QRectF pianoGridContentBounds(QQuickItem* item, const TimelineCanvas::Private& d) {
    const QRectF content = pianoContentBounds(item, d);
    return QRectF(0.0, content.top(), item->width(), content.height());
}
bool containsHalfOpen(const QRectF& bounds, const QPointF& point) {
    return point.x() >= bounds.left() && point.x() < bounds.right() &&
           point.y() >= bounds.top() && point.y() < bounds.bottom();
}

void pianoGrid(QVector<Quad>& quads, TimelineCanvas* item, TimelineCanvas::Private& d,
               const QRectF& bounds) {
    ensureProjectCache(d);
    const QRectF noteBounds = pianoContentBounds(item, d).intersected(bounds);
    const QRectF keyboardBounds = QRectF(0.0, noteBounds.top(), d.keyboardWidth,
                                         noteBounds.height()).intersected(bounds);
    const QRectF rowBounds = pianoGridContentBounds(item, d).intersected(bounds);
    const double bottom = noteBounds.bottom();
    appendRect(quads, QRectF(0, 0, item->width(), item->height()), QColor("#181b20"), bounds);
    appendRect(quads, QRectF(0, 0, item->width(), d.rulerHeight), QColor("#20242a"), bounds);
    appendLineY(quads, 0, d.rulerHeight, item->width(), QColor("#3b4048"), bounds, 1.0, d.devicePixelRatio);
    const int minPitch = std::max(0, static_cast<int>(std::ceil(
        d.topPitch - noteBounds.height() / std::max(1.0, d.noteHeight))));
    for (int pitch = minPitch; pitch <= d.topPitch; ++pitch) {
        const double y = d.rulerHeight + (d.topPitch - pitch) * d.noteHeight;
        const bool white = isWhiteKey(pitch % 12);
        appendRect(quads, QRectF(0, y, d.keyboardWidth, d.noteHeight),
                   white ? QColor("#292d34") : QColor("#20242a"), keyboardBounds);
        if (d.rootPitchClass >= 0 && pitch % 12 == d.rootPitchClass) {
            appendRect(quads, QRectF(0.0, y, d.keyboardWidth, d.noteHeight),
                       QColor(0xff, 0xbd, 0x63, 36), keyboardBounds);
            appendRect(quads, QRectF(0.0, y, std::max(2.0, 2.0 * d.textScale), d.noteHeight),
                       QColor(0xff, 0xbd, 0x63, 180), keyboardBounds);
        }
        appendRect(quads, QRectF(d.keyboardWidth, y, item->width() - d.keyboardWidth, d.noteHeight),
                   white ? QColor(0x22, 0x25, 0x2b, 255) : QColor(0x1c, 0x1f, 0x25, 255), noteBounds);
        appendLineY(quads, 0, y + d.noteHeight - 1.0, item->width(), QColor(0x68, 0x6e, 0x79, 62),
                    rowBounds, 1.0, d.devicePixelRatio);
    }
    appendMusicalGrid(quads, d.visibleStart, d.pixelsPerQuarter, d.keyboardWidth, item->width(),
                      d.rulerHeight, bottom, d.clock ? &*d.clock : nullptr, bounds, d.devicePixelRatio);
    appendLineX(quads, d.keyboardWidth, d.rulerHeight, std::max(0.0, bottom - d.rulerHeight),
                QColor("#444a54"), rowBounds, 1.0, d.devicePixelRatio);
    appendRect(quads, QRectF(0, bottom, item->width(), d.velocityLaneHeight), QColor("#1b1e24"), bounds);
    appendLineY(quads, 0, bottom, item->width(), QColor("#424750"), bounds, 1.0, d.devicePixelRatio);
}

const ClipVisual* activeClip(TimelineCanvas::Private& d) {
    ensureProjectCache(d);
    const int index = d.clipIndex.value(d.clipId, -1);
    return index >= 0 && index < d.clips.size() ? &d.clips[index] : nullptr;
}

const PatternVisual* activePattern(TimelineCanvas::Private& d) {
    const ClipVisual* clip = activeClip(d);
    if (!clip) return nullptr;
    const auto pattern = d.patterns.constFind(clip->patternId);
    return pattern == d.patterns.cend() ? nullptr : &pattern.value();
}
void appendGhostNotes(QVector<Quad>& quads, QQuickItem* item, TimelineCanvas::Private& d,
                      const ClipVisual& active, double visibleStart, double visibleEnd,
                      int minPitch, const QRectF& bounds) {
    if (d.ghostTrackId.isEmpty() || d.ghostTrackId == active.trackId) return;
    const int trackIndex = d.trackIndex.value(d.ghostTrackId, -1);
    if (trackIndex < 0 || d.tracks[trackIndex].kind != QStringLiteral("instrument")) return;
    const QColor ghostColor(0x70, 0xa4, 0xbc, 92);
    const double noteHeight = std::max(2.0, d.noteHeight - 2.0);
    for (const auto& clip : d.clips) {
        if (clip.trackId != d.ghostTrackId || !clip.assetId.isEmpty()) continue;
        const auto patternIt = d.patterns.constFind(clip.patternId);
        if (patternIt == d.patterns.cend() || patternIt->notes.isEmpty()) continue;
        const auto& pattern = patternIt.value();
        const double clipEnd = clipEndQuarter(clip, d.clock ? &*d.clock : nullptr);
        if (clipEnd <= clip.start || clip.start >= visibleEnd || clipEnd <= visibleStart) continue;
        const double clipDuration = clipEnd - clip.start;
        const double loopLength = pattern.loopDuration > 0.0 ? pattern.loopDuration : clipDuration;
        const int repeatCount = clip.loop && loopLength > 0.0
            ? static_cast<int>(std::clamp(std::ceil(clipDuration / loopLength), 1.0, 1024.0)) : 1;
        const double patternOffset = clip.start - clip.sourceOffset;
        int firstRepeat = 0;
        int lastRepeat = repeatCount - 1;
        if (clip.loop && loopLength > 0.0) {
            const double maxNoteEnd = pattern.prefixEnd.isEmpty() ? 0.0 : pattern.prefixEnd.last();
            const double firstVisibleRepeat = std::floor(
                (visibleStart - patternOffset - maxNoteEnd) / loopLength);
            const double lastVisibleRepeat = std::floor(
                (visibleEnd - patternOffset) / loopLength);
            if (lastVisibleRepeat < 0.0 || firstVisibleRepeat >= repeatCount) continue;
            firstRepeat = static_cast<int>(std::max(0.0, firstVisibleRepeat));
            lastRepeat = static_cast<int>(std::min(static_cast<double>(repeatCount - 1), lastVisibleRepeat));
        }
        for (int repeat = firstRepeat; repeat <= lastRepeat; ++repeat) {
            const double repeatOffset = clip.loop ? repeat * loopLength : 0.0;
            const double localStart = visibleStart - patternOffset - repeatOffset;
            const double localEnd = visibleEnd - patternOffset - repeatOffset;
            const auto first = std::upper_bound(pattern.prefixEnd.cbegin(), pattern.prefixEnd.cend(), localStart);
            const auto last = std::upper_bound(pattern.sorted.cbegin(), pattern.sorted.cend(), localEnd,
                [&](double time, int index) { return time < pattern.notes[index].start; });
            const int beginIndex = static_cast<int>(std::distance(pattern.prefixEnd.cbegin(), first));
            const int endIndex = static_cast<int>(std::distance(pattern.sorted.cbegin(), last));
            for (int position = beginIndex; position < endIndex; ++position) {
                const auto& note = pattern.notes[pattern.sorted[position]];
                const int pitch = std::clamp(note.pitch + clip.transpose, 0, 127);
                if (pitch < minPitch || pitch > d.topPitch) continue;
                const double eventStart = patternOffset + note.start + repeatOffset;
                const double eventEnd = eventStart + note.length;
                const double drawStart = std::max({eventStart, clip.start, visibleStart});
                const double drawEnd = std::min({eventEnd, clipEnd, visibleEnd});
                if (drawEnd <= drawStart) continue;
                const double x = d.keyboardWidth + (drawStart - d.visibleStart) * d.pixelsPerQuarter;
                const double width = std::max(1.0, (drawEnd - drawStart) * d.pixelsPerQuarter);
                const double y = d.rulerHeight + (d.topPitch - pitch) * d.noteHeight + 1.0;
                appendRect(quads, QRectF(x, y, width, noteHeight), ghostColor, bounds);
            }
        }
    }
    Q_UNUSED(item);
}


int fitPitchToPattern(TimelineCanvas::Private& d, QQuickItem* item) {
    const auto* pattern = activePattern(d);
    if (!pattern || pattern->notes.isEmpty()) return d.topPitch;
    int low = 127;
    int high = 0;
    for (const auto& note : pattern->notes) {
        low = std::min(low, note.pitch);
        high = std::max(high, note.pitch);
    }
    const int rows = std::clamp(static_cast<int>(std::floor(
        std::max(0.0, item->height() - d.rulerHeight - d.velocityLaneHeight) /
        std::max(1.0, d.noteHeight))), 1, 128);
    const int span = high - low + 1;
    const int top = span <= rows ? high + (rows - span) / 2 : (low + high + rows - 1) / 2;
    return std::clamp(top, rows - 1, 127);
}
struct VelocitySlot {
    int index{};
    int count{};
};

VelocitySlot velocitySlot(const PatternVisual& pattern, int noteIndex, int minPitch, int maxPitch) {
    const auto& note = pattern.notes[noteIndex];
    const auto first = std::lower_bound(pattern.velocitySorted.cbegin(), pattern.velocitySorted.cend(),
        note.start, [&](int index, double onset) { return pattern.notes[index].start < onset; });
    const auto last = std::upper_bound(first, pattern.velocitySorted.cend(), note.start,
        [&](double onset, int index) { return onset < pattern.notes[index].start; });
    const auto visibleFirst = std::lower_bound(first, last, minPitch,
        [&](int index, int pitch) { return pattern.notes[index].pitch < pitch; });
    const auto visibleLast = std::upper_bound(visibleFirst, last, maxPitch,
        [&](int pitch, int index) { return pitch < pattern.notes[index].pitch; });
    const auto target = std::lower_bound(visibleFirst, visibleLast, noteIndex,
        [&](int left, int right) {
            const auto& a = pattern.notes[left];
            const auto& b = pattern.notes[right];
            return a.pitch < b.pitch || (a.pitch == b.pitch && a.id < b.id);
        });
    return {static_cast<int>(std::distance(visibleFirst, target)),
            static_cast<int>(std::distance(visibleFirst, visibleLast))};
}

int pianoMinimumPitch(QQuickItem* item, const TimelineCanvas::Private& d) {
    const double top = std::clamp(d.rulerHeight, 0.0, item->height());
    const double bottom = std::clamp(item->height() - d.velocityLaneHeight, top, item->height());
    return std::max(0, static_cast<int>(std::ceil(
        d.topPitch - (bottom - top) / std::max(1.0, d.noteHeight))));
}

double velocityBarCenter(QQuickItem* item, const TimelineCanvas::Private& d,
                         const PatternVisual& pattern, int noteIndex, int minPitch,
                         double patternOffset, double noteStartDelta = 0.0) {
    const VelocitySlot slot = velocitySlot(pattern, noteIndex, minPitch, d.topPitch);
    const double onset = patternOffset + pattern.notes[noteIndex].start + noteStartDelta;
    const double baseCenter = d.keyboardWidth + (onset - d.visibleStart) * d.pixelsPerQuarter;
    if (slot.count <= 1) return baseCenter;
    const double firstCenter = baseCenter - (slot.count - 1) * velocityHandleSpacing * 0.5;
    const double rightmost = firstCenter + (slot.count - 1) * velocityHandleSpacing;
    const double minCenter = std::max(0.0, d.keyboardWidth) + velocityHandleWidth * 0.5;
    const double maxCenter = item->width() - velocityHandleWidth * 0.5;
    double shift = 0.0;
    if (baseCenter >= d.keyboardWidth && baseCenter < item->width()) {
        if (firstCenter < minCenter) shift = minCenter - firstCenter;
        if (rightmost + shift > maxCenter) shift += maxCenter - (rightmost + shift);
    }
    return baseCenter + (slot.index - (slot.count - 1) * 0.5) * velocityHandleSpacing + shift;
}

int velocityNoteAt(const PatternVisual& pattern, QQuickItem* item, const TimelineCanvas::Private& d,
                   double x, double patternOffset, int minPitch) {
    if (d.pixelsPerQuarter <= 0.0 || pattern.velocitySorted.isEmpty()) return -1;
    const double visibleWidth = std::max(0.0, item->width() - d.keyboardWidth);
    const double hitRadius = velocityHitRadius + velocityHandleWidth * 0.5;
    const double searchRadius = std::min(visibleWidth, hitRadius + pattern.velocityMaxOffset);
    const double pointerOnset = d.visibleStart + (x - d.keyboardWidth) / d.pixelsPerQuarter - patternOffset;
    const double timeRadius = searchRadius / d.pixelsPerQuarter;
    const auto first = std::lower_bound(pattern.velocitySorted.cbegin(), pattern.velocitySorted.cend(),
        pointerOnset - timeRadius,
        [&](int index, double onset) { return pattern.notes[index].start < onset; });
    const auto last = std::upper_bound(first, pattern.velocitySorted.cend(), pointerOnset + timeRadius,
        [&](double onset, int index) { return onset < pattern.notes[index].start; });
    int nearest = -1;
    double nearestDistance = hitRadius;
    for (auto it = first; it != last; ++it) {
        const int index = *it;
        const auto& note = pattern.notes[index];
        if (note.pitch < minPitch || note.pitch > d.topPitch) continue;
        const double baseCenter = d.keyboardWidth +
            (patternOffset + note.start - d.visibleStart) * d.pixelsPerQuarter;
        if (baseCenter < d.keyboardWidth || baseCenter >= item->width()) continue;
        const double distance = std::abs(velocityBarCenter(item, d, pattern, index, minPitch,
                                                            patternOffset) - x);
        if (distance <= hitRadius && (nearest < 0 || distance < nearestDistance)) {
            nearest = index;
            nearestDistance = distance;
        }
    }
    if (nearest < 0) return -1;

    const double selectedOnset = pattern.notes[nearest].start;
    int selected = -1;
    double selectedDistance = hitRadius;
    const auto groupFirst = std::lower_bound(first, last, selectedOnset,
        [&](int index, double onset) { return pattern.notes[index].start < onset; });
    const auto groupLast = std::upper_bound(groupFirst, last, selectedOnset,
        [&](double onset, int index) { return onset < pattern.notes[index].start; });
    for (auto it = groupFirst; it != groupLast; ++it) {
        const int index = *it;
        const auto& note = pattern.notes[index];
        if (!d.selected.contains(note.id) || note.pitch < minPitch || note.pitch > d.topPitch) continue;
        const double distance = std::abs(velocityBarCenter(item, d, pattern, index, minPitch,
                                                            patternOffset) - x);
        if (distance <= hitRadius && (selected < 0 || distance < selectedDistance)) {
            selected = index;
            selectedDistance = distance;
        }
    }
    return selected >= 0 ? selected : nearest;
}


double stagedVelocityMarkerCenter(QQuickItem* item, const TimelineCanvas::Private& d,
                                  const PatternVisual& basePattern, const ClipVisual& baseClip,
                                  const ClipVisual& contextClip, const NoteVisual& note,
                                  int minPitch) {
    const double baseOffset = baseClip.start - baseClip.sourceOffset;
    const double contextOffset = contextClip.start - contextClip.sourceOffset;
    const auto delta = d.previewNoteDeltas.constFind(basePattern.id);
    if (delta != d.previewNoteDeltas.cend()) {
        const int baseIndex = delta->baseNoteIndices.value(note.id, -1);
        if (baseIndex >= 0) {
            const auto& baseNote = basePattern.notes[baseIndex];
            const double onsetDelta = contextOffset - baseOffset + note.start - baseNote.start;
            return velocityBarCenter(item, d, basePattern, baseIndex, minPitch,
                                     baseOffset, onsetDelta);
        }
    }

    // Added proposal notes get an unused neighboring column. Existing stems keep
    // their committed slots and therefore continue to map to the same hit target.
    const double center = d.keyboardWidth +
        (contextOffset + note.start - d.visibleStart) * d.pixelsPerQuarter;
    const double baseOnset = contextOffset + note.start - baseOffset;
    const auto first = std::lower_bound(basePattern.sorted.cbegin(), basePattern.sorted.cend(),
        baseOnset - 1e-8, [&](int index, double onset) {
            return basePattern.notes[index].start < onset;
        });
    QVector<double> occupied;
    int lowestPitch = 127;
    int highestPitch = 0;
    for (auto it = first; it != basePattern.sorted.cend(); ++it) {
        const int index = *it;
        const auto& baseNote = basePattern.notes[index];
        if (baseNote.start > baseOnset + 1e-8) break;
        if (std::abs(baseNote.start - baseOnset) > 1e-8 ||
            baseNote.pitch < minPitch || baseNote.pitch > d.topPitch)
            continue;
        occupied.push_back(velocityBarCenter(item, d, basePattern, index, minPitch, baseOffset));
        lowestPitch = std::min(lowestPitch, baseNote.pitch);
        highestPitch = std::max(highestPitch, baseNote.pitch);
    }
    if (occupied.isEmpty()) return center;
    std::sort(occupied.begin(), occupied.end());
    const double preferredDirection = note.pitch < lowestPitch ? -1.0 :
        note.pitch > highestPitch ? 1.0 : 1.0;
    const auto freeCenter = [&](double candidate) {
        if (candidate < d.keyboardWidth + velocityHandleWidth * 0.5 ||
            candidate > item->width() - velocityHandleWidth * 0.5)
            return false;
        return std::all_of(occupied.cbegin(), occupied.cend(), [&](double existing) {
            return std::abs(candidate - existing) > velocityHitRadius;
        });
    };
    for (int step = 1; step <= occupied.size() + 1; ++step) {
        const double preferred = (preferredDirection < 0.0 ? occupied.front() : occupied.back()) +
            preferredDirection * step * velocityHandleSpacing;
        if (freeCenter(preferred)) return preferred;
        const double otherDirection = -preferredDirection;
        const double other = (otherDirection < 0.0 ? occupied.front() : occupied.back()) +
            otherDirection * step * velocityHandleSpacing;
        if (freeCenter(other)) return other;
    }
    return center;
}

void appendStagedNoteMark(QVector<Quad>& quads, TimelineCanvas* item,
                          const TimelineCanvas::Private& d, const NoteVisual& note,
                          const ClipVisual& clip, double bottom,
                          const QRectF& noteBounds, const QRectF& velocityBounds,
                          double velocityCenter, bool removed) {
    if (note.pitch < pianoMinimumPitch(item, d) || note.pitch > d.topPitch) return;
    const double onset = clip.start - clip.sourceOffset + note.start;
    if (onset + note.length < d.visibleStart ||
        onset > d.visibleStart + std::max(0.0, item->width() - d.keyboardWidth) / d.pixelsPerQuarter)
        return;
    const double x = d.keyboardWidth + (onset - d.visibleStart) * d.pixelsPerQuarter;
    const double width = std::max(2.0, note.length * d.pixelsPerQuarter);
    const double height = std::max(2.0, d.noteHeight - 2.0);
    const double y = d.rulerHeight + (d.topPitch - note.pitch) * d.noteHeight + 1.0;
    const QRectF rect(x, y, width, height);
    const QColor color = removed ? QColor("#e8b69f") : QColor("#d7c3f2");
    appendDashedRect(quads, rect, color, noteBounds, 1.5);
    if (removed) appendDashedCross(quads, rect, color, noteBounds);

    const double velocityTop = bottom + d.velocityLaneHeight * (1.0 - note.velocity);
    const double markerWidth = std::max(8.0, std::min(10.0, note.length * d.pixelsPerQuarter));
    if (velocityCenter >= d.keyboardWidth && velocityCenter < item->width()) {
        const QRectF marker(velocityCenter - markerWidth * 0.5, velocityTop, markerWidth,
                            std::max(1.0, bottom + d.velocityLaneHeight - velocityTop));
        appendDashedRect(quads, marker, color, velocityBounds, 1.3);
        if (removed) appendDashedCross(quads, marker, color, velocityBounds);
    }
}

void appendStagedNoteOutlines(QVector<Quad>& quads, TimelineCanvas* item,
                              TimelineCanvas::Private& d, const ClipVisual& baseClip,
                              const PatternVisual& basePattern, double bottom,
                              const QRectF& noteBounds, const QRectF& velocityBounds) {
    if (!d.stagedPreview.value(QStringLiteral("valid")).toBool()) return;
    const int candidateClipIndex = d.previewClipIndex.value(baseClip.id, -1);
    const ClipVisual* candidateClip = candidateClipIndex >= 0
        ? &d.previewClips[candidateClipIndex] : nullptr;
    const PatternVisual* candidatePattern = nullptr;
    if (candidateClip) {
        const auto found = d.previewPatterns.constFind(candidateClip->patternId);
        if (found != d.previewPatterns.cend()) candidatePattern = &found.value();
    }
    const int minPitch = pianoMinimumPitch(item, d);
    const auto drawMark = [&](const NoteVisual& note, const ClipVisual& context, bool removed) {
        const double markerCenter = stagedVelocityMarkerCenter(
            item, d, basePattern, baseClip, context, note, minPitch);
        appendStagedNoteMark(quads, item, d, note, context, bottom,
                             noteBounds, velocityBounds, markerCenter, removed);
    };
    const auto drawAll = [&](const PatternVisual& source, const ClipVisual& context, bool removed) {
        for (const auto& note : source.notes) drawMark(note, context, removed);
    };
    if (!candidateClip) {
        drawAll(basePattern, baseClip, true);
        return;
    }
    if (!candidatePattern || candidateClip->patternId != baseClip.patternId) {
        drawAll(basePattern, baseClip, true);
        if (candidatePattern) drawAll(*candidatePattern, *candidateClip, false);
        return;
    }
    const bool clipContextChanged =
        std::abs(candidateClip->start - baseClip.start) > 1e-9 ||
        std::abs(candidateClip->sourceOffset - baseClip.sourceOffset) > 1e-9 ||
        candidateClip->transpose != baseClip.transpose ||
        candidateClip->trackId != baseClip.trackId;
    if (clipContextChanged) drawAll(*candidatePattern, *candidateClip, false);

    const auto delta = d.previewNoteDeltas.constFind(baseClip.patternId);
    if (delta == d.previewNoteDeltas.cend()) return;
    if (!clipContextChanged) {
        for (const auto& note : delta->addedOrChanged)
            drawMark(note, *candidateClip, false);
    }
    for (const auto& note : delta->removed) drawMark(note, baseClip, true);
}

void pianoContent(QVector<Quad>& quads, TimelineCanvas* item, TimelineCanvas::Private& d,
                  const QRectF& bounds) {
    const auto* clip = activeClip(d);
    const auto* pattern = activePattern(d);
    if (!clip || !pattern) return;
    const QRectF noteBounds = pianoContentBounds(item, d).intersected(bounds);
    const QRectF velocityBounds = pianoVelocityBounds(item, d).intersected(bounds);
    const double bottom = noteBounds.bottom();
    const double visibleEnd = d.visibleStart +
        std::max(0.0, item->width() - d.keyboardWidth) / d.pixelsPerQuarter;
    const double patternOffset = clip->start - clip->sourceOffset;
    const double localStart = d.visibleStart - patternOffset;
    const double localEnd = visibleEnd - patternOffset;
    const int minPitch = pianoMinimumPitch(item, d);
    if (!d.ghostTrackId.isEmpty())
        appendGhostNotes(quads, item, d, *clip, d.visibleStart, visibleEnd, minPitch, noteBounds);
    const auto first = std::upper_bound(pattern->prefixEnd.cbegin(), pattern->prefixEnd.cend(), localStart);
    const auto last = std::upper_bound(pattern->sorted.cbegin(), pattern->sorted.cend(), localEnd,
        [&](double time, int index) { return time < pattern->notes[index].start; });
    const int beginIndex = static_cast<int>(std::distance(pattern->prefixEnd.cbegin(), first));
    const int endIndex = static_cast<int>(std::distance(pattern->sorted.cbegin(), last));
    for (int position = beginIndex; position < endIndex; ++position) {
        const auto& note = pattern->notes[pattern->sorted[position]];
        if (note.pitch < minPitch || note.pitch > d.topPitch) continue;
        const double x = d.keyboardWidth + (patternOffset + note.start - d.visibleStart) * d.pixelsPerQuarter;
        const double width = std::max(2.0, note.length * d.pixelsPerQuarter);
        const double height = std::max(2.0, d.noteHeight - 2.0);
        const bool moving = d.drag == TimelineCanvas::Private::Drag::noteMove && d.selected.contains(note.id);
        const double startDelta = moving ? d.previewDeltaStart : 0.0;
        const double lengthDelta = note.id == d.targetId ? d.previewDeltaLength : 0.0;
        const int pitchDelta = moving ? d.previewPitchDelta : 0;
        const double velocity = note.id == d.targetId && d.previewVelocity >= 0.0 ? d.previewVelocity : note.velocity;
        const double nx = x + startDelta * d.pixelsPerQuarter;
        const double nw = std::max(1.0, width + lengthDelta * d.pixelsPerQuarter);
        const double ny = d.rulerHeight + (d.topPitch - std::clamp(note.pitch + pitchDelta, 0, 127)) * d.noteHeight + 1.0;
        const bool selected = isSelected(d, note.id);
        appendRect(quads, QRectF(nx, ny, nw, height), pitchColor(velocity, selected), noteBounds);
        if (selected) {
            appendLineX(quads, nx, ny, height, accent, noteBounds, 2.0);
            appendLineX(quads, nx + nw - 2.0, ny, height, accent, noteBounds, 2.0);
        }
        const double velocityTop = bottom + d.velocityLaneHeight * (1.0 - velocity);
        const double velocityW = std::max(8.0, std::min(10.0, note.length * d.pixelsPerQuarter));
        const double markerBaseX = d.keyboardWidth +
            (patternOffset + note.start + startDelta - d.visibleStart) * d.pixelsPerQuarter;
        if (markerBaseX >= d.keyboardWidth && markerBaseX < item->width()) {
            const double velocityCenter = velocityBarCenter(item, d, *pattern, pattern->sorted[position],
                                                             minPitch, patternOffset, startDelta);
            appendRect(quads, QRectF(velocityCenter - velocityW * 0.5, velocityTop,
                                     velocityW, bottom + d.velocityLaneHeight - velocityTop),
                       selected ? accent : QColor(0x8f, 0x7c, 0xc1), velocityBounds);
        }
    }
    appendStagedNoteOutlines(quads, item, d, *clip, *pattern, bottom, noteBounds, velocityBounds);
    if (d.drag == TimelineCanvas::Private::Drag::noteCreate) {
        const double noteStart = patternOffset + d.initialStart;
        const double x = d.keyboardWidth + (noteStart - d.visibleStart) * d.pixelsPerQuarter;
        const double width = std::max(2.0, (d.initialLength + d.previewDeltaLength) * d.pixelsPerQuarter);
        const double y = d.rulerHeight + (d.topPitch - d.initialPitch) * d.noteHeight + 1.0;
        const double velocityTop = bottom + d.velocityLaneHeight * 0.2;
        appendRect(quads, QRectF(x, y, width, std::max(2.0, d.noteHeight - 2.0)),
                   QColor(0xff, 0xbd, 0x63, 100), noteBounds);
        appendRect(quads, QRectF(x, velocityTop, std::max(2.0, std::min(width, 6.0)),
                                 bottom + d.velocityLaneHeight - velocityTop),
                   QColor(0xff, 0xbd, 0x63, 140), velocityBounds);
    }
}

void appendTimeOverlays(QVector<Quad>& quads, TimelineCanvas* item, TimelineCanvas::Private& d,
                        double xOrigin, double yTop, double yBottom, const QRectF& bounds) {
    appendLoopAndSelection(quads, item, d, xOrigin, yTop, yBottom, bounds);
}

void appendArrangeSelection(QVector<Quad>& quads, TimelineCanvas* item, TimelineCanvas::Private& d,
                            const QRectF& bounds) {
    appendTimeOverlays(quads, item, d, 0.0, d.headerHeight, item->height(), bounds);
}

void appendPianoSelection(QVector<Quad>& quads, TimelineCanvas* item, TimelineCanvas::Private& d,
                          const QRectF& bounds) {
    appendTimeOverlays(quads, item, d, d.keyboardWidth, d.rulerHeight,
                       item->height() - d.velocityLaneHeight, bounds);
}


void refreshScene(TimelineCanvas* item, TimelineCanvas::Private& d, SceneRoot* root) {
    const QRectF bounds(0.0, 0.0, item->width(), item->height());
    const quint32 dirty = static_cast<quint32>(d.dirty);
    if (dirty & dirtyGrid) {
        QVector<Quad> quads;
        if (qobject_cast<ArrangementCanvas*>(item)) arrangeGrid(quads, item, d, bounds);
        else pianoGrid(quads, item, d, bounds);
        updateGeometry(root->grid, quads);
    }
    if (dirty & dirtyContent) {
        QVector<Quad> quads;
        if (qobject_cast<ArrangementCanvas*>(item)) arrangeContent(quads, item, d, bounds);
        else pianoContent(quads, item, d, bounds);
        updateGeometry(root->content, quads);
    }
    if (dirty & dirtyOverlay) {
        QVector<Quad> quads;
        if (qobject_cast<ArrangementCanvas*>(item)) appendArrangeSelection(quads, item, d, bounds);
        else appendPianoSelection(quads, item, d, bounds);
        updateGeometry(root->overlay, quads);
    }
    if (dirty & dirtyPlayhead) {
        QVector<Quad> quads;
        const double origin = qobject_cast<PianoRollCanvas*>(item) ? d.keyboardWidth : 0.0;
        const double y = qobject_cast<PianoRollCanvas*>(item) ? d.rulerHeight : 0.0;
        const double x = origin + (d.playhead - d.visibleStart) * d.pixelsPerQuarter;
        appendLineX(quads, x, y, item->height() - y, accent, bounds, 1.6, d.devicePixelRatio);
        updateGeometry(root->playhead, quads);
    }
    if (item->window() && (dirty & dirtyRulerLabels)) {
        const bool piano = qobject_cast<PianoRollCanvas*>(item) != nullptr;
        ensureProjectCache(d);
        const double xOrigin = piano ? d.keyboardWidth : 0.0;
        const double rulerHeight = piano ? d.rulerHeight : d.headerHeight;
        const QRectF rulerRect(xOrigin, 0.0, std::max(0.0, item->width() - xOrigin), rulerHeight);
        const QImage rulerImage = renderRulerLabels(item, piano, xOrigin, rulerHeight,
            d.clock ? &*d.clock : nullptr, d.visibleStart, d.pixelsPerQuarter, d.textScale);
        setLabelImage(root, root->rulerLabels, item->window(), rulerImage, rulerRect);
    }
    if (item->window() && (dirty & dirtyKeyboardLabels) &&
        qobject_cast<PianoRollCanvas*>(item)) {
        const QRectF keyboardRect(0.0, d.rulerHeight, d.keyboardWidth,
            std::max(0.0, item->height() - d.rulerHeight - d.velocityLaneHeight));
        const QImage keyboardImage = renderKeyboardLabels(item, d.keyboardWidth, d.rulerHeight,
            d.velocityLaneHeight, d.topPitch, d.noteHeight, d.textScale);
        setLabelImage(root, root->keyboardLabels, item->window(), keyboardImage, keyboardRect);
    }
    d.dirty = 0;
}

int pianoPitchAt(const TimelineCanvas::Private& d, double y) {
    return std::clamp(d.topPitch - static_cast<int>(std::floor((y - d.rulerHeight) / d.noteHeight)), 0, 127);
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
QJsonObject TimelineCanvas::project() const { return d->project; }
void TimelineCanvas::setProject(const QJsonObject& value) {
    if (d->project == value) return;
    const bool clockChanged = !sameClockProjection(value, d->project);
    d->project = value;
    if (clockChanged || !d->clockResolved) {
        d->clock = clockFromJson(value);
        d->clockResolved = true;
    }
    invalidateProjectCache();
    emit projectChanged();
}
QJsonObject TimelineCanvas::stagedMergePreview() const { return d->stagedPreview; }
void TimelineCanvas::setStagedMergePreview(const QJsonObject& value) {
    if (d->stagedPreview == value) return;
    d->stagedPreview = value;
    rebuildStagedPreviewCache(*d);
    markDirty(*d, dirtyContent);
    update();
    emit stagedMergePreviewChanged();
}
QJsonObject TimelineCanvas::waveformPeaks() const { return d->waveforms; }
void TimelineCanvas::setWaveformPeaks(const QJsonObject& value) {
    if (d->waveforms == value) return;
    d->waveforms = value;
    if (d->cacheValid) {
        for (auto it = d->assets.begin(); it != d->assets.end(); ++it) {
            const auto waveform = value.value(it.key()).toObject();
            const double rate = waveform.value(QStringLiteral("source_sample_rate")).toDouble();
            const std::uint64_t frames = unsignedField(waveform, QStringLiteral("source_frame_count"));
            if ((rate > 0.0 && std::isfinite(rate) && !qFuzzyCompare(it->sampleRate, rate)) ||
                (frames > 0 && it->frames != frames)) {
                d->cacheValid = false;
                break;
            }
        }
    }
    if (d->cacheValid) {
        for (const auto& clip : d->clips) {
            const auto waveform = value.value(clip.assetId).toObject();
            const double rate = waveform.value(QStringLiteral("source_sample_rate")).toDouble();
            const std::uint64_t frames = unsignedField(waveform, QStringLiteral("source_frame_count"));
            if ((rate > 0.0 && std::isfinite(rate) && !qFuzzyCompare(clip.sourceRate, rate)) ||
                (frames > 0 && clip.sourceFrames != frames)) {
                d->cacheValid = false;
                break;
            }
        }
    }
    markDirty(*d, d->cacheValid ? dirtyContent : dirtyAll);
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
    auto* root = dynamic_cast<SceneRoot*>(oldNode);
    if (!root) {
        delete oldNode;
        root = new SceneRoot;
        d->dirty = static_cast<int>(dirtyAll);
    }
    const double ratio = window() ? window()->effectiveDevicePixelRatio() : 1.0;
    if (!qFuzzyCompare(d->devicePixelRatio, ratio)) {
        d->devicePixelRatio = ratio;
        markDirty(*d, dirtyAll);
    }
    refreshScene(this, *d, root);
    return root;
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
    d->cacheValid = false;
    if (d->project.value(QStringLiteral("tracks")).toArray().isEmpty()) {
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
    rebuildStagedPreviewCache(*d);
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
    ensureProjectCache(*d);
    const QString clipId = d->selected.last();
    const int index = d->clipIndex.value(clipId, -1);
    const bool audio = index >= 0 && !d->clips[index].assetId.isEmpty();
    const QString scope = audio ? QStringLiteral("audio") :
        d->independentCopy ? QStringLiteral("this_copy") : QStringLiteral("shared");
    emit openClipRequested(clipId, scope);
}
bool ArrangementCanvas::splitSelectedAudioAtPlayhead() {
    ensureProjectCache(*d);
    if (!d->clock || d->selected.isEmpty()) return false;
    const QJsonArray sourceClips = d->project.value(QStringLiteral("clips")).toArray();
    QJsonArray operations;
    for (const QString& clipId : d->selected) {
        const int index = d->clipIndex.value(clipId, -1);
        if (index < 0) continue;
        const auto& clip = d->clips[index];
        if (clip.assetId.isEmpty() || clip.sourceRate <= 0.0 || clip.sourceFrames == 0) continue;
        const double endQuarter = clipEndQuarter(clip, d->clock ? &*d->clock : nullptr);
        if (d->playhead <= clip.start || d->playhead >= endQuarter) continue;
        const std::uint64_t sourceEnd = sourceEndFrame(clip);
        const std::uint64_t sourceSplit = sourceFrameAtQuarter(clip, d->clock ? &*d->clock : nullptr, d->playhead);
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
            const std::uint64_t splitFrame = projectFrameAtQuarter(d->clock ? &*d->clock : nullptr, d->playhead);
            if (splitFrame <= clip.absoluteFrameAnchor || splitFrame >= endFrame) continue;
            const std::uint64_t leftDuration = splitFrame - clip.absoluteFrameAnchor;
            const std::uint64_t rightDuration = endFrame - splitFrame;
            const double frameEndQuarter = quarterAtProjectFrame(d->clock ? &*d->clock : nullptr, endFrame);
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
    ensureProjectCache(*d);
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
        const auto& clip = d->clips[index];
        const QStringList nextSelection = toggledSelection(d->selected, clip.id, modifiers);
        updateSelection(nextSelection);
        if (!nextSelection.contains(clip.id)) return true;
        d->targetId = clip.id;
        d->targetPatternId = clip.patternId;
        d->initialStart = clip.start;
        d->initialLength = std::max(0.0, clipEndQuarter(clip, d->clock ? &*d->clock : nullptr) - clip.start);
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
        const bool trimReady = d->clock && audio && clip.sourceRate > 0.0 && clip.sourceFrames > 0 &&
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
        d->startTrack = d->currentTrack = d->trackIndex.value(clip.trackId, -1);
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
        if (row < 0 || d->tracks[row].kind != QStringLiteral("instrument")) return true;
        const double length = d->snap > 0.0 ? d->snap : 4.0;
        d->drag = Private::Drag::clipCreate;
        d->targetId = QStringLiteral("__preview_clip__");
        d->startTrack = d->currentTrack = row;
        d->initialStart = time;
        d->initialLength = length;
        const QJsonObject target{{QStringLiteral("track_id"), d->tracks[row].id}};
        const QJsonObject initial{{QStringLiteral("startQuarterNotes"), time},
            {QStringLiteral("lengthQuarterNotes"), length}, {QStringLiteral("trackId"), d->tracks[row].id}};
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
            const QString trackId = d->tracks[d->currentTrack].id;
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
        ensureProjectCache(*d);
        const int clipIndex = d->clipIndex.value(d->targetId, -1);
        if (clipIndex < 0) return false;
        const auto& clip = d->clips[clipIndex];
        const double clipEnd = clipEndQuarter(clip, d->clock ? &*d->clock : nullptr);
        const double minimumLength = std::min(d->initialLength, d->snap > 0.0 ? d->snap : 0.0625);
        const double newStart = std::clamp(d->initialStart + time - d->startTime,
                                           d->initialStart, clipEnd - minimumLength);
        d->previewDeltaStart = newStart - d->initialStart;
        d->previewDeltaLength = clipEnd - newStart - d->initialLength;
        const std::uint64_t lastValidSourceStart = d->initialSourceEndFrame > d->initialSourceStartFrame
            ? d->initialSourceEndFrame - 1 : d->initialSourceStartFrame;
        d->previewSourceStartFrame = std::clamp(sourceFrameAtQuarter(clip, d->clock ? &*d->clock : nullptr, newStart),
            d->initialSourceStartFrame, lastValidSourceStart);
        d->previewSourceEndFrame = d->initialSourceEndFrame;
        markDirty(*d, dirtyContent);
        update();
        return true;
    }
    case Private::Drag::clipTrimRight: {
        ensureProjectCache(*d);
        const int clipIndex = d->clipIndex.value(d->targetId, -1);
        if (clipIndex < 0) return false;
        const auto& clip = d->clips[clipIndex];
        const double clipEnd = clipEndQuarter(clip, d->clock ? &*d->clock : nullptr);
        const double minimumLength = std::min(d->initialLength, d->snap > 0.0 ? d->snap : 0.0625);
        const double newEnd = std::clamp(d->initialStart + d->initialLength + time - d->startTime,
                                         d->initialStart + minimumLength, clipEnd);
        d->previewDeltaStart = 0.0;
        d->previewDeltaLength = newEnd - d->initialStart - d->initialLength;
        const std::uint64_t firstValidSourceEnd = std::min(d->initialSourceEndFrame,
            d->initialSourceStartFrame + 1);
        d->previewSourceEndFrame = std::clamp(sourceFrameAtQuarter(clip, d->clock ? &*d->clock : nullptr, newEnd),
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
                {QStringLiteral("trackId"), d->tracks[d->currentTrack].id}});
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
        ensureProjectCache(*d);
        const int clipIndex = d->clipIndex.value(d->targetId, -1);
        if (clipIndex >= 0) {
            const auto& clip = d->clips[clipIndex];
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
                    anchor = projectFrameAtQuarter(d->clock ? &*d->clock : nullptr, start);
                    validAbsoluteRange = originalEnd > anchor;
                    duration = validAbsoluteRange ? originalEnd - anchor : 0;
                } else {
                    const std::uint64_t newEnd = projectFrameAtQuarter(d->clock ? &*d->clock : nullptr, start + length);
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
        ensureProjectCache(*d);
        for (const auto& clip : d->clips) {
            const int row = d->trackIndex.value(clip.trackId, -1);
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
            {QStringLiteral("trackId"), d->tracks[d->currentTrack].id}});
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
    const auto& clip = d->clips[index];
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
    ensureProjectCache(*d);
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
