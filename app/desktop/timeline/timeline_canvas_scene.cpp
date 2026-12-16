#include "timeline_canvas_p.hpp"

#include <QFont>
#include <QFontMetricsF>
#include <QImage>
#include <QPainter>
#include <QQuickWindow>
#include <QSGGeometry>
#include <QSGGeometryNode>
#include <QSGImageNode>
#include <QSGTexture>
#include <QSGVertexColorMaterial>
#include <algorithm>
#include <cmath>
#include <iterator>
#include <limits>

namespace divisi::desktop::timeline_canvas_detail {
namespace {

static QColor pitchColor(double velocity, bool selected) {
    if (selected) return QColor(0xff, 0xbd, 0x63);
    const int lift = static_cast<int>(std::round(std::clamp(velocity, 0.0, 1.0) * 50.0));
    return QColor(0xa1 + lift, 0x78 + lift / 2, 0xd8 + lift / 3);
}

static QColor paletteColor(int index) {
    static const QColor colors[] = {QColor("#e7825f"), QColor("#e2b75e"), QColor("#70bd93"),
        QColor("#59b8c6"), QColor("#7f9fe0"), QColor("#bc89d8"), QColor("#d982a6"),
        QColor("#8cbf72")};
    return colors[index % static_cast<int>(std::size(colors))];
}

static long double quarterNotes(const divisi::MusicalTime& time) {
    return static_cast<long double>(time.numerator) / static_cast<long double>(time.denominator);
}

} // namespace

namespace {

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

} // namespace

static void appendRect(QVector<Quad>& quads, const QRectF& rect, const QColor& color, const QRectF& bounds) {
    if (rect.width() <= 0.0 || rect.height() <= 0.0 || color.alpha() == 0) return;
    const QRectF clipped = rect.intersected(bounds);
    if (clipped.width() <= 0.0 || clipped.height() <= 0.0) return;
    quads.push_back({clipped, color});
}

static void appendLineX(QVector<Quad>& quads, double x, double y, double height, const QColor& color,
                 const QRectF& bounds, double thickness = 1.0, double devicePixelRatio = 1.0) {
    const double ratio = std::max(0.25, devicePixelRatio);
    const double crisp = (std::floor(x * ratio) + 0.5) / ratio;
    const double logicalThickness = static_cast<double>(std::max(1L, std::lround(thickness * ratio))) / ratio;
    appendRect(quads, QRectF(crisp, y, logicalThickness, height), color, bounds);
}

static void appendLineY(QVector<Quad>& quads, double x, double y, double width, const QColor& color,
                 const QRectF& bounds, double thickness = 1.0, double devicePixelRatio = 1.0) {
    const double ratio = std::max(0.25, devicePixelRatio);
    const double crisp = (std::floor(y * ratio) + 0.5) / ratio;
    const double logicalThickness = static_cast<double>(std::max(1L, std::lround(thickness * ratio))) / ratio;
    appendRect(quads, QRectF(x, crisp, width, logicalThickness), color, bounds);
}

static void appendDashedHorizontal(QVector<Quad>& quads, double x, double y, double width,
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

static void appendDashedVertical(QVector<Quad>& quads, double x, double y, double height,
                          const QColor& color, const QRectF& bounds, double thickness = 1.4) {
    constexpr double dash = 5.0;
    constexpr double gap = 3.0;
    for (double offset = 0.0; offset < height; offset += dash + gap)
        appendLineX(quads, x, y + offset, std::min(dash, height - offset), color, bounds, thickness);
}

static void appendDashedRect(QVector<Quad>& quads, const QRectF& input, const QColor& color,
                      const QRectF& bounds, double thickness = 1.4) {
    const QRectF rect = input.normalized();
    if (rect.width() < 1.0 || rect.height() < 1.0) return;
    appendDashedHorizontal(quads, rect.left(), rect.top(), rect.width(), color, bounds, thickness);
    appendDashedHorizontal(quads, rect.left(), rect.bottom() - thickness, rect.width(), color, bounds, thickness);
    appendDashedVertical(quads, rect.left(), rect.top(), rect.height(), color, bounds, thickness);
    appendDashedVertical(quads, rect.right() - thickness, rect.top(), rect.height(), color, bounds, thickness);
}

static void appendDashedCross(QVector<Quad>& quads, const QRectF& rect, const QColor& color,
                       const QRectF& bounds) {
    const double span = std::min(rect.width(), rect.height());
    for (double offset = 0.0; offset < span; offset += 2.5) {
        const double dot = std::min(2.0, span - offset);
        appendRect(quads, QRectF(rect.left() + offset, rect.top() + offset, dot, dot), color, bounds);
        appendRect(quads, QRectF(rect.right() - offset - dot, rect.top() + offset, dot, dot), color, bounds);
    }
}

static QSGGeometry* geometryFor(const QVector<Quad>& quads) {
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

static void updateGeometry(QSGGeometryNode* node, const QVector<Quad>& quads) {
    node->setGeometry(geometryFor(quads));
    node->markDirty(QSGNode::DirtyGeometry);
}

static void appendMusicalGrid(QVector<Quad>& quads, double visibleStart, double scale, double xOrigin,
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

static QImage transparentLabelStrip(double width, double height, double ratio) {
    const int imageWidth = std::max(1, static_cast<int>(std::ceil(std::max(0.0, width) * ratio)));
    const int imageHeight = std::max(1, static_cast<int>(std::ceil(std::max(0.0, height) * ratio)));
    QImage image(imageWidth, imageHeight, QImage::Format_ARGB32_Premultiplied);
    image.setDevicePixelRatio(ratio);
    image.fill(Qt::transparent);
    return image;
}

static QImage renderRulerLabels(TimelineCanvas* item, bool piano, double xOrigin, double rulerHeight,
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

static QImage renderKeyboardLabels(TimelineCanvas* item, double keyboardWidth, double rulerHeight,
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

static void setLabelImage(SceneRoot* root, QSGImageNode*& labelNode, QQuickWindow* window,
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

static bool isWhiteKey(int pitchClass) {
    return pitchClass == 0 || pitchClass == 2 || pitchClass == 4 || pitchClass == 5 ||
           pitchClass == 7 || pitchClass == 9 || pitchClass == 11;
}

static QColor trackColor(const TimelineCanvas::Private& d, int trackIndex, const TrackVisual* track) {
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

static bool isSelected(const TimelineCanvas::Private& d, const QString& id) {
    return d.selected.contains(id);
}

static void appendLoopAndSelection(QVector<Quad>& quads, TimelineCanvas* item, TimelineCanvas::Private& d,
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

static void arrangeGrid(QVector<Quad>& quads, TimelineCanvas* item, TimelineCanvas::Private& d,
                 const QRectF& bounds) {
    d.cache.ensureProjectCache();
    appendRect(quads, QRectF(0, 0, item->width(), d.headerHeight), QColor("#20242a"), bounds);
    appendLineY(quads, 0, d.headerHeight, item->width(), QColor("#3b4048"), bounds, 1.0, d.devicePixelRatio);
    appendMusicalGrid(quads, d.visibleStart, d.pixelsPerQuarter, 0.0, item->width(),
                      0.0, item->height(), d.cache.clock ? &*d.cache.clock : nullptr, bounds, d.devicePixelRatio);
    for (int index = 0; index <= d.cache.tracks.size(); ++index) {
        const double y = d.headerHeight + index * d.rowHeight - d.scrollY;
        appendLineY(quads, 0, y, item->width(), QColor(0x66, 0x6d, 0x78, 75), bounds, 1.0, d.devicePixelRatio);
    }
}

static void appendStagedClipOutlines(QVector<Quad>& quads, QQuickItem* item,
                              TimelineCanvas::Private& d, const QRectF& bounds) {
    if (!d.cache.stagedPreview.value(QStringLiteral("valid")).toBool() || d.cache.tracks.isEmpty()) return;
    const double visibleEnd = d.visibleStart + item->width() / std::max(1.0, d.pixelsPerQuarter);
    const QColor proposedColor("#d7c3f2");
    const QColor removedColor("#e8b69f");
    const auto draw = [&](const ClipVisual& clip, bool removed) {
        if (clip.length <= 0.0 || clip.start + clip.length < d.visibleStart || clip.start > visibleEnd) return;
        int row = d.cache.trackIndex.value(clip.trackId, -1);
        if (row < 0) row = d.cache.preview.trackIndex.value(clip.trackId, 0);
        row = std::clamp(row, 0, static_cast<int>(d.cache.tracks.size()) - 1);
        const double x = (clip.start - d.visibleStart) * d.pixelsPerQuarter;
        const double y = d.headerHeight + row * d.rowHeight - d.scrollY + 3.0;
        const double width = std::max(2.0, clip.length * d.pixelsPerQuarter);
        const double height = std::max(2.0, d.rowHeight - 6.0);
        const QRectF rect(x, y, width, height);
        appendDashedRect(quads, rect, removed ? removedColor : proposedColor, bounds, 1.5);
        if (removed) appendDashedCross(quads, rect, removedColor, bounds);
    };
    for (const auto& clip : std::as_const(d.cache.preview.clips))
        if (d.cache.previewChangedClipIds.contains(clip.id)) draw(clip, false);
    for (const auto& clip : std::as_const(d.cache.previewDeletedClips)) draw(clip, true);
}

static void appendArrangementPatternNoteMarks(QVector<Quad>& quads, QQuickItem* item,
                                       TimelineCanvas::Private& d, const ClipVisual& clip,
                                       const PatternVisual& pattern,
                                       const QVector<NoteVisual>& notes, bool removed,
                                       const QRectF& bounds) {
    if (notes.isEmpty() || clip.length <= 0.0 || d.cache.tracks.isEmpty()) return;
    const double visibleEnd = d.visibleStart + item->width() / std::max(1.0, d.pixelsPerQuarter);
    const double clipEnd = clip.start + clip.length;
    if (clipEnd <= d.visibleStart || clip.start >= visibleEnd) return;
    int row = d.cache.trackIndex.value(clip.trackId, -1);
    if (row < 0) row = d.cache.preview.trackIndex.value(clip.trackId, 0);
    row = std::clamp(row, 0, static_cast<int>(d.cache.tracks.size()) - 1);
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

static void appendStagedArrangementNoteOutlines(QVector<Quad>& quads, QQuickItem* item,
                                         TimelineCanvas::Private& d, const QRectF& bounds) {
    if (!d.cache.stagedPreview.value(QStringLiteral("valid")).toBool()) return;
    const auto drawAll = [&](const ClipVisual& clip, const PatternVisual& pattern, bool removed) {
        appendArrangementPatternNoteMarks(quads, item, d, clip, pattern, pattern.notes, removed, bounds);
    };
    for (const auto& candidateClip : std::as_const(d.cache.preview.clips)) {
        if (!d.cache.previewChangedClipIds.contains(candidateClip.id)) continue;
        const auto candidatePatternIt = d.cache.preview.patterns.constFind(candidateClip.patternId);
        if (candidatePatternIt == d.cache.preview.patterns.cend()) continue;
        const int baseClipIndex = d.cache.clipIndex.value(candidateClip.id, -1);
        const ClipVisual* baseClip = baseClipIndex >= 0 ? &d.cache.clips[baseClipIndex] : nullptr;
        const PatternVisual* basePattern = nullptr;
        if (baseClip) {
            const auto found = d.cache.patterns.constFind(baseClip->patternId);
            if (found != d.cache.patterns.cend()) basePattern = &found.value();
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
        const auto delta = d.cache.previewNoteDeltas.constFind(candidateClip.patternId);
        if (delta == d.cache.previewNoteDeltas.cend()) continue;
        if (!contextChanged)
            appendArrangementPatternNoteMarks(quads, item, d, candidateClip,
                candidatePatternIt.value(), delta->addedOrChanged, false, bounds);
        appendArrangementPatternNoteMarks(quads, item, d, *baseClip, *basePattern,
            delta->removed, true, bounds);
    }
    for (const auto& deletedClip : std::as_const(d.cache.previewDeletedClips)) {
        const auto pattern = d.cache.patterns.constFind(deletedClip.patternId);
        if (pattern != d.cache.patterns.cend()) drawAll(deletedClip, pattern.value(), true);
    }
}

static void arrangeContent(QVector<Quad>& quads, TimelineCanvas* item, TimelineCanvas::Private& d,
                    const QRectF& bounds) {
    d.cache.ensureProjectCache();
    const double visibleEnd = d.visibleStart + item->width() / std::max(1.0, d.pixelsPerQuarter);
    for (const auto& clip : d.cache.clips) {
        const int sourceRow = d.cache.trackIndex.value(clip.trackId, -1);
        const bool moving = d.drag == TimelineCanvas::Private::Drag::clipMove && d.selected.contains(clip.id);
        const int rowDelta = d.currentTrack - d.startTrack;
        const int row = moving ? sourceRow + rowDelta : sourceRow;
        const double previewStart = moving ? d.previewDeltaStart : 0.0;
        if (row < 0 || row >= d.cache.tracks.size() ||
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
        const QColor color = trackColor(d, row, &d.cache.tracks[row]);
        const QColor body = color.darker(265);
        appendRect(quads, clipRect, body, bounds);
        if (clip.id == d.targetId && d.drag == TimelineCanvas::Private::Drag::clipCreate)
            appendRect(quads, clipRect, QColor(0xff, 0xbd, 0x63, 70), bounds);
        if (!clip.assetId.isEmpty() && clip.sourceFrames > 0) {
            const QJsonValue waveform = d.cache.waveforms.value(clip.assetId);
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
                const QColor waveformColor = d.cache.tracks[row].kind == QStringLiteral("reference")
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
        const auto pattern = d.cache.patterns.constFind(clip.patternId);
        if (pattern != d.cache.patterns.cend() && !pattern->notes.isEmpty()) {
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
            const QColor gripColor = d.cache.tracks[row].kind == QStringLiteral("reference")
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
        d.currentTrack >= 0 && d.currentTrack < d.cache.tracks.size()) {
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

static QRectF pianoGridContentBounds(QQuickItem* item, const TimelineCanvas::Private& d) {
    const QRectF content = pianoContentBounds(item, d);
    return QRectF(0.0, content.top(), item->width(), content.height());
}

bool containsHalfOpen(const QRectF& bounds, const QPointF& point) {
    return point.x() >= bounds.left() && point.x() < bounds.right() &&
           point.y() >= bounds.top() && point.y() < bounds.bottom();
}

static void pianoGrid(QVector<Quad>& quads, TimelineCanvas* item, TimelineCanvas::Private& d,
               const QRectF& bounds) {
    d.cache.ensureProjectCache();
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
                      d.rulerHeight, bottom, d.cache.clock ? &*d.cache.clock : nullptr, bounds, d.devicePixelRatio);
    appendLineX(quads, d.keyboardWidth, d.rulerHeight, std::max(0.0, bottom - d.rulerHeight),
                QColor("#444a54"), rowBounds, 1.0, d.devicePixelRatio);
    appendRect(quads, QRectF(0, bottom, item->width(), d.velocityLaneHeight), QColor("#1b1e24"), bounds);
    appendLineY(quads, 0, bottom, item->width(), QColor("#424750"), bounds, 1.0, d.devicePixelRatio);
}

static void appendGhostNotes(QVector<Quad>& quads, QQuickItem* item, TimelineCanvas::Private& d,
                      const ClipVisual& active, double visibleStart, double visibleEnd,
                      int minPitch, const QRectF& bounds) {
    if (d.ghostTrackId.isEmpty() || d.ghostTrackId == active.trackId) return;
    const int trackIndex = d.cache.trackIndex.value(d.ghostTrackId, -1);
    if (trackIndex < 0 || d.cache.tracks[trackIndex].kind != QStringLiteral("instrument")) return;
    const QColor ghostColor(0x70, 0xa4, 0xbc, 92);
    const double noteHeight = std::max(2.0, d.noteHeight - 2.0);
    for (const auto& clip : d.cache.clips) {
        if (clip.trackId != d.ghostTrackId || !clip.assetId.isEmpty()) continue;
        const auto patternIt = d.cache.patterns.constFind(clip.patternId);
        if (patternIt == d.cache.patterns.cend() || patternIt->notes.isEmpty()) continue;
        const auto& pattern = patternIt.value();
        const double clipEnd = clipEndQuarter(clip, d.cache.clock ? &*d.cache.clock : nullptr);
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

namespace {
struct VelocitySlot {
    int index{};
    int count{};
};
} // namespace

static VelocitySlot velocitySlot(const PatternVisual& pattern, int noteIndex, int minPitch, int maxPitch) {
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

static double velocityBarCenter(QQuickItem* item, const TimelineCanvas::Private& d,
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

static double stagedVelocityMarkerCenter(QQuickItem* item, const TimelineCanvas::Private& d,
                                  const PatternVisual& basePattern, const ClipVisual& baseClip,
                                  const ClipVisual& contextClip, const NoteVisual& note,
                                  int minPitch) {
    const double baseOffset = baseClip.start - baseClip.sourceOffset;
    const double contextOffset = contextClip.start - contextClip.sourceOffset;
    const auto delta = d.cache.previewNoteDeltas.constFind(basePattern.id);
    if (delta != d.cache.previewNoteDeltas.cend()) {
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

static void appendStagedNoteMark(QVector<Quad>& quads, TimelineCanvas* item,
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

static void appendStagedNoteOutlines(QVector<Quad>& quads, TimelineCanvas* item,
                              TimelineCanvas::Private& d, const ClipVisual& baseClip,
                              const PatternVisual& basePattern, double bottom,
                              const QRectF& noteBounds, const QRectF& velocityBounds) {
    if (!d.cache.stagedPreview.value(QStringLiteral("valid")).toBool()) return;
    const int candidateClipIndex = d.cache.preview.clipIndex.value(baseClip.id, -1);
    const ClipVisual* candidateClip = candidateClipIndex >= 0
        ? &d.cache.preview.clips[candidateClipIndex] : nullptr;
    const PatternVisual* candidatePattern = nullptr;
    if (candidateClip) {
        const auto found = d.cache.preview.patterns.constFind(candidateClip->patternId);
        if (found != d.cache.preview.patterns.cend()) candidatePattern = &found.value();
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

    const auto delta = d.cache.previewNoteDeltas.constFind(baseClip.patternId);
    if (delta == d.cache.previewNoteDeltas.cend()) return;
    if (!clipContextChanged) {
        for (const auto& note : delta->addedOrChanged)
            drawMark(note, *candidateClip, false);
    }
    for (const auto& note : delta->removed) drawMark(note, baseClip, true);
}

static void pianoContent(QVector<Quad>& quads, TimelineCanvas* item, TimelineCanvas::Private& d,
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

static void appendTimeOverlays(QVector<Quad>& quads, TimelineCanvas* item, TimelineCanvas::Private& d,
                        double xOrigin, double yTop, double yBottom, const QRectF& bounds) {
    appendLoopAndSelection(quads, item, d, xOrigin, yTop, yBottom, bounds);
}

static void appendArrangeSelection(QVector<Quad>& quads, TimelineCanvas* item, TimelineCanvas::Private& d,
                            const QRectF& bounds) {
    appendTimeOverlays(quads, item, d, 0.0, d.headerHeight, item->height(), bounds);
}

static void appendPianoSelection(QVector<Quad>& quads, TimelineCanvas* item, TimelineCanvas::Private& d,
                          const QRectF& bounds) {
    appendTimeOverlays(quads, item, d, d.keyboardWidth, d.rulerHeight,
                       item->height() - d.velocityLaneHeight, bounds);
}

QSGNode* updateScene(TimelineCanvas* item, TimelineCanvas::Private& d, QSGNode* oldNode) {
    auto* root = dynamic_cast<SceneRoot*>(oldNode);
    if (!root) {
        delete oldNode;
        root = new SceneRoot;
        d.dirty = static_cast<int>(dirtyAll);
    }
    const double ratio = item->window() ? item->window()->effectiveDevicePixelRatio() : 1.0;
    if (!qFuzzyCompare(d.devicePixelRatio, ratio)) {
        d.devicePixelRatio = ratio;
        d.dirty = static_cast<int>(dirtyAll);
    }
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
        d.cache.ensureProjectCache();
        const double xOrigin = piano ? d.keyboardWidth : 0.0;
        const double rulerHeight = piano ? d.rulerHeight : d.headerHeight;
        const QRectF rulerRect(xOrigin, 0.0, std::max(0.0, item->width() - xOrigin), rulerHeight);
        const QImage rulerImage = renderRulerLabels(item, piano, xOrigin, rulerHeight,
            d.cache.clock ? &*d.cache.clock : nullptr, d.visibleStart, d.pixelsPerQuarter, d.textScale);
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
    return root;
}

int pianoPitchAt(const TimelineCanvas::Private& d, double y) {
    return std::clamp(d.topPitch - static_cast<int>(std::floor((y - d.rulerHeight) / d.noteHeight)), 0, 127);
}


} // namespace divisi::desktop::timeline_canvas_detail
