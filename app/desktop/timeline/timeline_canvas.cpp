#include "timeline_canvas.hpp"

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

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>
#include <vector>

namespace divisi::desktop {
namespace {
constexpr quint32 dirtyGrid = 1U << 0U;
constexpr quint32 dirtyContent = 1U << 1U;
constexpr quint32 dirtyOverlay = 1U << 2U;
constexpr quint32 dirtyPlayhead = 1U << 3U;
constexpr quint32 dirtyLabels = 1U << 4U;
constexpr quint32 dirtyAll = dirtyGrid | dirtyContent | dirtyOverlay | dirtyPlayhead | dirtyLabels;
constexpr double minPixelsPerQuarter = 4.0;
constexpr double maxPixelsPerQuarter = 1024.0;
constexpr QColor canvasText{0xff, 0xf5, 0xe8};
constexpr QColor accent{0xff, 0xbd, 0x63};

struct NoteVisual {
    QString id;
    double start{};
    double length{1.0};
    int pitch{60};
    double velocity{1.0};
};
struct PatternVisual {
    QString id;
    QString name;
    double loopDuration{};
    QVector<NoteVisual> notes;
    QVector<int> sorted;
    QVector<double> prefixEnd;
};
struct TrackVisual {
    QString id;
    QString name;
    QString kind;
    QString color;
    int order{};
};
struct ClipVisual {
    QString id;
    QString trackId;
    QString patternId;
    QString assetId;
    double start{};
    double length{4.0};
    double sourceOffset{};
    int transpose{};
    double gain{1.0};
    bool loop{};
};
struct SignatureVisual {
    double at{};
    int numerator{4};
    int denominator{4};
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
    QSGImageNode* labels{};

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
        if (labels && labels->texture()) {
            delete labels->texture();
        }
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

void buildSignatures(const QJsonObject& project, QVector<SignatureVisual>& signatures) {
    const auto array = project.value(QStringLiteral("time_signature_map")).toArray();
    signatures.reserve(std::max<qsizetype>(1, array.size()));
    for (const auto& value : array) {
        const auto object = value.toObject();
        const int numerator = std::clamp(object.value(QStringLiteral("numerator")).toInt(4), 1, 64);
        const int denominator = std::clamp(object.value(QStringLiteral("denominator")).toInt(4), 1, 64);
        signatures.push_back({timeField(object, QStringLiteral("at")), numerator, denominator});
    }
    if (signatures.isEmpty()) signatures.push_back({0.0, 4, 4});
    std::stable_sort(signatures.begin(), signatures.end(), [](const auto& a, const auto& b) { return a.at < b.at; });
}

void appendMusicalGrid(QVector<Quad>& quads, double visibleStart, double scale, double xOrigin,
                       double width, double top, double bottom, const QVector<SignatureVisual>& signatures,
                       const QRectF& bounds, double devicePixelRatio) {
    if (scale <= 0.0 || signatures.isEmpty()) return;
    const double visibleEnd = visibleStart + std::max(0.0, width - xOrigin) / scale;
    int barNumber = 1;
    for (int segment = 0; segment < signatures.size(); ++segment) {
        const auto& sig = signatures[segment];
        if (segment > 0) {
            const auto& previous = signatures[segment - 1];
            const double previousBar = previous.numerator * 4.0 / previous.denominator;
            const double bars = std::max(1.0, std::ceil((sig.at - previous.at) / previousBar - 1e-9));
            barNumber += static_cast<int>(bars);
        }
        const double barLength = sig.numerator * 4.0 / sig.denominator;
        const double beatLength = 4.0 / sig.denominator;
        const double segEnd = segment + 1 < signatures.size() ? signatures[segment + 1].at : visibleEnd;
        if (segEnd < visibleStart || sig.at > visibleEnd) continue;
        const double localStart = std::max(sig.at, visibleStart);
        const int firstBarOffset = std::max(0, static_cast<int>(std::floor((localStart - sig.at) / barLength)));
        double barAt = sig.at + firstBarOffset * barLength;
        int currentBar = barNumber + firstBarOffset;
        for (; barAt <= std::min(segEnd, visibleEnd) + 1e-9; barAt += barLength, ++currentBar) {
            const double x = xOrigin + (barAt - visibleStart) * scale;
            appendLineX(quads, x, top, bottom - top, QColor(0x67, 0x70, 0x7c, 145), bounds, 1.0, devicePixelRatio);
            if (scale * beatLength >= 6.0) {
                for (int beat = 1; beat < sig.numerator; ++beat) {
                    const double beatAt = barAt + beat * beatLength;
                    if (beatAt >= segEnd) break;
                    const double beatX = xOrigin + (beatAt - visibleStart) * scale;
                    appendLineX(quads, beatX, top, bottom - top, QColor(0x58, 0x60, 0x6b, 90), bounds, 1.0, devicePixelRatio);
                }
            }
            if (scale * beatLength >= 26.0) {
                const double subdivision = beatLength / 4.0;
                for (int beat = 0; beat < sig.numerator; ++beat) {
                    for (int sub = 1; sub < 4; ++sub) {
                        const double subAt = barAt + beat * beatLength + sub * subdivision;
                        const double subX = xOrigin + (subAt - visibleStart) * scale;
                        appendLineX(quads, subX, top, bottom - top, QColor(0x50, 0x56, 0x61, 50), bounds, 1.0, devicePixelRatio);
                    }
                }
            }
            Q_UNUSED(currentBar);
        }
    }
}

QImage renderLabels(TimelineCanvas* item, bool piano, double xOrigin, double top, int rowHeight,
                    int headerHeight, const QVector<SignatureVisual>& signatures,
                    double visibleStart, double scale, double topPitch, double noteHeight,
                    double velocityHeight, double textScale) {
    const double ratio = item->window() ? item->window()->effectiveDevicePixelRatio() : 1.0;
    const int imageWidth = std::max(1, static_cast<int>(std::ceil(item->width() * ratio)));
    const int imageHeight = std::max(1, static_cast<int>(std::ceil(item->height() * ratio)));
    QImage image(imageWidth, imageHeight, QImage::Format_ARGB32_Premultiplied);
    Q_UNUSED(top);
    image.setDevicePixelRatio(ratio);
    image.fill(Qt::transparent);
    QPainter painter(&image);
    painter.setRenderHint(QPainter::TextAntialiasing, true);
    QFont font = painter.font();
    font.setPixelSize(std::max(8, static_cast<int>(std::lround((piano ? 12.0 : 13.0) * textScale))));
    painter.setFont(font);
    QFontMetricsF metrics(painter.font());
    const double rulerBaseline = (headerHeight - metrics.height()) * 0.5 + metrics.ascent();
    painter.setPen(QColor("#eeeae3"));
    const double end = visibleStart + std::max(0.0, item->width() - xOrigin) / scale;
    int barNumber = 1;
    for (int segment = 0; segment < signatures.size(); ++segment) {
        const auto& sig = signatures[segment];
        if (segment > 0) {
            const auto& prev = signatures[segment - 1];
            const double prevBar = prev.numerator * 4.0 / prev.denominator;
            barNumber += static_cast<int>(std::max(1.0, std::ceil((sig.at - prev.at) / prevBar - 1e-9)));
        }
        const double barLength = sig.numerator * 4.0 / sig.denominator;
        const double segEnd = segment + 1 < signatures.size() ? signatures[segment + 1].at : end;
        const int offset = std::max(0, static_cast<int>(std::floor((visibleStart - sig.at) / barLength)));
        for (int i = offset; sig.at + i * barLength <= std::min(end, segEnd) + 1e-9; ++i) {
            const double x = xOrigin + (sig.at + i * barLength - visibleStart) * scale;
            painter.drawText(QPointF(x + 4.0, rulerBaseline), QString::number(barNumber + i));
        }
    }
    if (piano) {
        const int bottomPitch = std::max(0, static_cast<int>(topPitch -
            std::floor((item->height() - headerHeight - velocityHeight) / noteHeight)));
        for (int pitch = static_cast<int>(topPitch); pitch >= bottomPitch; --pitch) {
            if (pitch % 12 != 0) continue;
            const double y = headerHeight + (topPitch - pitch) * noteHeight;
            static const char* names[] = {"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};
            painter.setPen(QColor("#d3d1cc"));
            const double baseline = y + noteHeight * 0.5 + (metrics.ascent() - metrics.descent()) * 0.5;
            painter.drawText(QRectF(3.0, baseline - metrics.ascent(), xOrigin - 6.0, metrics.height()),
                             Qt::AlignVCenter | Qt::AlignRight,
                             QString::fromLatin1(names[pitch % 12]) + QString::number(pitch / 12 - 1));
        }
    }
    Q_UNUSED(rowHeight);
    painter.end();
    return image;
}

void setLabelImage(SceneRoot* root, QQuickWindow* window, const QImage& image, const QRectF& rect) {
    if (!window) return;
    QSGTexture* next = window->createTextureFromImage(image);
    if (!next) return;
    if (!root->labels) {
        root->labels = window->createImageNode();
        if (!root->labels) { delete next; return; }
        root->labels->setOwnsTexture(false);
        root->labels->setFlag(QSGNode::OwnedByParent, true);
    }
    QSGTexture* old = root->labels->texture();
    root->labels->setTexture(next);
    if (old) delete old;
    root->labels->setRect(rect);
    root->labels->markDirty(QSGNode::DirtyMaterial);
    if (!root->labels->parent()) root->appendChildNode(root->labels);
}

bool isWhiteKey(int pitchClass) {
    return pitchClass == 0 || pitchClass == 2 || pitchClass == 4 || pitchClass == 5 ||
           pitchClass == 7 || pitchClass == 9 || pitchClass == 11;
}

} // namespace

struct TimelineCanvas::Private {
    enum class Drag { none, pan, scrub, loop, select, clipMove, clipResize, clipCreate,
                      noteMove, noteResize, noteVelocity, noteCreate };
    QJsonObject project;
    QJsonObject waveforms;
    QVector<TrackVisual> tracks;
    QVector<ClipVisual> clips;
    QHash<QString, int> clipIndex;
    QHash<QString, int> trackIndex;
    QHash<QString, PatternVisual> patterns;
    QVector<SignatureVisual> signatures;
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
    d.clipIndex.clear();
    d.trackIndex.clear();
    d.patterns.clear();
    d.signatures.clear();
    buildSignatures(d.project, d.signatures);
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
        const double length = timeField(object, QStringLiteral("length"), 4.0);
        const double start = timeField(object, QStringLiteral("start"));
        if (length <= 0.0 || !std::isfinite(start) || !std::isfinite(length)) continue;
        d.clips.push_back({object.value(QStringLiteral("id")).toString(),
            object.value(QStringLiteral("track_id")).toString(), object.value(QStringLiteral("pattern_id")).toString(),
            object.value(QStringLiteral("asset_id")).toString(), start, length,
            timeField(object, QStringLiteral("source_offset")), object.value(QStringLiteral("transpose")).toInt(),
            object.value(QStringLiteral("gain")).toDouble(1.0), object.value(QStringLiteral("loop")).toBool()});
    }
    std::stable_sort(d.clips.begin(), d.clips.end(), [](const auto& left, const auto& right) {
        return left.start < right.start || (left.start == right.start && left.id < right.id);
    });
    for (int i = 0; i < d.clips.size(); ++i) d.clipIndex.insert(d.clips[i].id, i);
    d.cacheValid = true;
}

QColor trackColor(const TimelineCanvas::Private& d, int trackIndex, const TrackVisual* track) {
    if (trackIndex >= 0 && trackIndex < d.trackColors.size()) {
        const QColor color = d.trackColors[trackIndex].value<QColor>();
        if (color.isValid()) return color;
        const QColor parsed(d.trackColors[trackIndex].toString());
        if (parsed.isValid()) return parsed;
    }
    if (track) {
        const QColor color(track->color);
        if (color.isValid()) return color;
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
        const QString requiredKind = clip.assetId.isEmpty()
            ? QStringLiteral("instrument") : QStringLiteral("audio");
        if (targetKind != requiredKind) return false;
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
                      0.0, item->height(), d.signatures, bounds, d.devicePixelRatio);
    for (int index = 0; index <= d.tracks.size(); ++index) {
        const double y = d.headerHeight + index * d.rowHeight - d.scrollY;
        appendLineY(quads, 0, y, item->width(), QColor(0x66, 0x6d, 0x78, 75), bounds, 1.0, d.devicePixelRatio);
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
        // A waveform appears only when actual peak data was supplied for this asset.
        if (!clip.assetId.isEmpty()) {
            const QJsonArray peaks = d.waveforms.value(clip.assetId).toArray();
            if (!peaks.isEmpty()) {
                const double center = top + height * 0.5;
                const double maxAmp = height * 0.43;
                for (int i = 0; i < peaks.size(); ++i) {
                    double low = 0.0, high = 0.0;
                    if (peaks[i].isObject()) {
                        const auto peak = peaks[i].toObject();
                        low = peak.value(QStringLiteral("min")).toDouble();
                        high = peak.value(QStringLiteral("max")).toDouble();
                    } else {
                        high = std::abs(peaks[i].toDouble());
                        low = -high;
                    }
                    if (!std::isfinite(low) || !std::isfinite(high)) continue;
                    const double px = x + (static_cast<double>(i) + 0.5) * width / peaks.size();
                    const double ampTop = center - std::clamp(high, -1.0, 1.0) * maxAmp;
                    const double ampBottom = center - std::clamp(low, -1.0, 1.0) * maxAmp;
                    appendRect(quads, QRectF(px, ampTop, std::max(1.0, width / peaks.size()), ampBottom - ampTop),
                               QColor(0xa5, 0xd3, 0xc0, 210), bounds);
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
        if (isSelected(d, clip.id)) {
            appendLineY(quads, x, top, width, accent, bounds, 2.0);
            appendLineY(quads, x, top + height - 2.0, width, accent, bounds, 2.0);
            appendLineX(quads, x, top, height, accent, bounds, 2.0);
            appendLineX(quads, x + width - 2.0, top, height, accent, bounds, 2.0);
        }
    }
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

void pianoGrid(QVector<Quad>& quads, TimelineCanvas* item, TimelineCanvas::Private& d,
               const QRectF& bounds) {
    ensureProjectCache(d);
    const double bottom = item->height() - d.velocityLaneHeight;
    appendRect(quads, QRectF(0, 0, item->width(), item->height()), QColor("#181b20"), bounds);
    appendRect(quads, QRectF(0, 0, item->width(), d.rulerHeight), QColor("#20242a"), bounds);
    appendLineY(quads, 0, d.rulerHeight, item->width(), QColor("#3b4048"), bounds, 1.0, d.devicePixelRatio);
    const int minPitch = std::max(0, static_cast<int>(std::ceil(
        d.topPitch - (bottom - d.rulerHeight) / std::max(1.0, d.noteHeight))));
    for (int pitch = minPitch; pitch <= d.topPitch; ++pitch) {
        const double y = d.rulerHeight + (d.topPitch - pitch) * d.noteHeight;
        const bool white = isWhiteKey(pitch % 12);
        appendRect(quads, QRectF(0, y, d.keyboardWidth, d.noteHeight),
                   white ? QColor("#292d34") : QColor("#20242a"), bounds);
        appendRect(quads, QRectF(d.keyboardWidth, y, item->width() - d.keyboardWidth, d.noteHeight),
                   white ? QColor(0x22, 0x25, 0x2b, 255) : QColor(0x1c, 0x1f, 0x25, 255), bounds);
        appendLineY(quads, 0, y + d.noteHeight - 1.0, item->width(), QColor(0x68, 0x6e, 0x79, 62),
                    bounds, 1.0, d.devicePixelRatio);
    }
    appendMusicalGrid(quads, d.visibleStart, d.pixelsPerQuarter, d.keyboardWidth, item->width(),
                      d.rulerHeight, bottom, d.signatures, bounds, d.devicePixelRatio);
    appendLineX(quads, d.keyboardWidth, d.rulerHeight, item->height() - d.rulerHeight,
                QColor("#444a54"), bounds, 1.0, d.devicePixelRatio);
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

void pianoContent(QVector<Quad>& quads, TimelineCanvas* item, TimelineCanvas::Private& d,
                  const QRectF& bounds) {
    const auto* clip = activeClip(d);
    const auto* pattern = activePattern(d);
    if (!clip || !pattern) return;
    const double bottom = item->height() - d.velocityLaneHeight;
    const QRectF noteBounds = QRectF(d.keyboardWidth, d.rulerHeight,
        std::max(0.0, item->width() - d.keyboardWidth),
        std::max(0.0, bottom - d.rulerHeight)).intersected(bounds);
    const QRectF velocityBounds = QRectF(d.keyboardWidth, bottom,
        std::max(0.0, item->width() - d.keyboardWidth),
        std::max(0.0, item->height() - bottom)).intersected(bounds);
    const double visibleEnd = d.visibleStart +
        std::max(0.0, item->width() - d.keyboardWidth) / d.pixelsPerQuarter;
    const double patternOffset = clip->start - clip->sourceOffset;
    const double localStart = d.visibleStart - patternOffset;
    const double localEnd = visibleEnd - patternOffset;
    const int minPitch = std::max(0, static_cast<int>(std::ceil(
        d.topPitch - (bottom - d.rulerHeight) / std::max(1.0, d.noteHeight))));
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
        const double velocityX = d.keyboardWidth + (patternOffset + note.start + startDelta - d.visibleStart) * d.pixelsPerQuarter;
        const double velocityW = std::max(2.0, std::min(6.0, note.length * d.pixelsPerQuarter));
        appendRect(quads, QRectF(velocityX, velocityTop, velocityW, bottom + d.velocityLaneHeight - velocityTop),
                   selected ? accent : QColor(0x8f, 0x7c, 0xc1), velocityBounds);
    }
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

QImage labelsFor(TimelineCanvas* item, TimelineCanvas::Private& d, bool piano) {
    ensureProjectCache(d);
    return renderLabels(item, piano, piano ? d.keyboardWidth : 0.0,
        0.0, static_cast<int>(d.rowHeight), static_cast<int>(piano ? d.rulerHeight : d.headerHeight),
        d.signatures, d.visibleStart, d.pixelsPerQuarter, d.topPitch, d.noteHeight, d.velocityLaneHeight,
        d.textScale);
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
    if ((dirty & dirtyLabels) && item->window()) {
        const bool piano = qobject_cast<PianoRollCanvas*>(item) != nullptr;
        setLabelImage(root, item->window(), labelsFor(item, d, piano), bounds);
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
    d->project = value;
    invalidateProjectCache();
    emit projectChanged();
}
QJsonObject TimelineCanvas::waveformPeaks() const { return d->waveforms; }
void TimelineCanvas::setWaveformPeaks(const QJsonObject& value) {
    if (d->waveforms == value) return;
    d->waveforms = value;
    markDirty(*d, dirtyContent);
    update();
    emit waveformPeaksChanged();
}
double TimelineCanvas::pixelsPerQuarter() const noexcept { return d->pixelsPerQuarter; }
void TimelineCanvas::setPixelsPerQuarter(double value) {
    if (!std::isfinite(value)) return;
    value = std::clamp(value, minPixelsPerQuarter, maxPixelsPerQuarter);
    if (qFuzzyCompare(d->pixelsPerQuarter, value)) return;
    d->pixelsPerQuarter = value;
    markDirty(*d, dirtyGrid | dirtyContent | dirtyOverlay | dirtyPlayhead | dirtyLabels);
    update();
    emit viewportChanged();
}
double TimelineCanvas::visibleStartQuarterNotes() const noexcept { return d->visibleStart; }
void TimelineCanvas::setVisibleStartQuarterNotes(double value) {
    if (!std::isfinite(value) || qFuzzyCompare(d->visibleStart + 1.0, value + 1.0)) return;
    d->visibleStart = value;
    markDirty(*d, dirtyGrid | dirtyContent | dirtyOverlay | dirtyPlayhead | dirtyLabels);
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
    markDirty(*d, dirtyAll);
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
    markDirty(*d, dirtyAll);
    update();
}

ArrangementCanvas::ArrangementCanvas(QQuickItem* parent) : TimelineCanvas(parent) {}
double ArrangementCanvas::rowHeight() const noexcept { return d->rowHeight; }
void ArrangementCanvas::setRowHeight(double value) {
    if (!std::isfinite(value) || value < 10.0 || qFuzzyCompare(d->rowHeight, value)) return;
    d->rowHeight = value;
    markDirty(*d, dirtyGrid | dirtyContent | dirtyOverlay | dirtyLabels);
    update(); emit layoutChanged();
}
double ArrangementCanvas::headerHeight() const noexcept { return d->headerHeight; }
void ArrangementCanvas::setHeaderHeight(double value) {
    if (!std::isfinite(value) || value < 16.0 || qFuzzyCompare(d->headerHeight, value)) return;
    d->headerHeight = value;
    markDirty(*d, dirtyGrid | dirtyContent | dirtyOverlay | dirtyLabels);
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
    if (!d->selected.isEmpty()) openClipRequested(d->selected.last(), d->independentCopy ? QStringLiteral("this_copy") : QStringLiteral("shared"));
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
        d->initialLength = clip.length;
        d->startTime = time;
        const double x = (clip.start - d->visibleStart) * d->pixelsPerQuarter;
        const double clipWidth = clip.length * d->pixelsPerQuarter;
        const bool resize = point.x() >= x + clipWidth - 7.0;
        d->drag = resize ? Private::Drag::clipResize : Private::Drag::clipMove;
        d->startTrack = d->currentTrack = d->trackIndex.value(clip.trackId, -1);
        const QStringList gestureClips = resize ? QStringList{clip.id} : nextSelection;
        const QJsonObject target{{QStringLiteral("clip_id"), clip.id},
            {QStringLiteral("clip_ids"), jsonIds(gestureClips)}};
        const QJsonObject initial{{QStringLiteral("startQuarterNotes"), clip.start},
            {QStringLiteral("lengthQuarterNotes"), clip.length}, {QStringLiteral("trackId"), clip.trackId}};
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
    emit openClipRequested(d->clips[index].id,
        d->independentCopy ? QStringLiteral("this_copy") : QStringLiteral("shared"));
    return true;
}
bool ArrangementCanvas::keyPressForCanvas(QKeyEvent* event) {
    if (event->key() == Qt::Key_Enter || event->key() == Qt::Key_Return) { openSelectedClip(); return true; }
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
    markDirty(*d, dirtyContent | dirtyGrid | dirtyLabels | dirtyOverlay);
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
    d->topPitch = value; markDirty(*d, dirtyGrid | dirtyContent | dirtyOverlay | dirtyLabels); update(); emit layoutChanged();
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
        markDirty(*d, dirtyGrid | dirtyContent | dirtyOverlay | dirtyLabels);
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
    const double bottom = height() - d->velocityLaneHeight;
    const auto* pattern = activePattern(*d);
    const auto* clip = activeClip(*d);
    const double patternOffset = clip ? clip->start - clip->sourceOffset : 0.0;
    const double rawPatternTime = rawTime - patternOffset;
    const double patternTime = snapped(rawPatternTime);
    if (pattern && point.x() >= d->keyboardWidth) {
        const int pitch = pianoPitchAt(*d, point.y());
        const int noteIndex = point.y() < bottom ? noteAt(*pattern, rawPatternTime, pitch) : -1;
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
        if (point.y() >= bottom && pattern) {
            const int pitchForVelocity = pianoPitchAt(*d, d->rulerHeight + d->noteHeight * 0.5);
            const int velocityIndex = noteAt(*pattern, rawPatternTime, pitchForVelocity);
            int chosen = velocityIndex;
            if (chosen < 0) {
                double bestDistance = std::numeric_limits<double>::max();
                for (int index = 0; index < pattern->notes.size(); ++index) {
                    const auto& candidate = pattern->notes[index];
                    const double center = d->keyboardWidth + (patternOffset + candidate.start - d->visibleStart) * d->pixelsPerQuarter;
                    const double distance = std::abs(center - point.x());
                    if (distance < bestDistance && distance < 8.0) { chosen = index; bestDistance = distance; }
                }
            }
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
    }
    if (!pattern || point.x() < d->keyboardWidth || point.y() >= bottom) return true;
    if (d->toolMode == QStringLiteral("draw") && pattern && point.x() >= d->keyboardWidth && point.y() < bottom) {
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
        const QRectF contentRect(d->keyboardWidth, d->rulerHeight,
            std::max(0.0, width() - d->keyboardWidth),
            std::max(0.0, height() - d->velocityLaneHeight - d->rulerHeight));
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
        const QRectF contentRect(d->keyboardWidth, d->rulerHeight,
            std::max(0.0, width() - d->keyboardWidth),
            std::max(0.0, height() - d->velocityLaneHeight - d->rulerHeight));
        const QRectF rect = d->selectionRect.normalized().intersected(contentRect);
        QStringList selected;
        const auto* pattern = activePattern(*d);
        if (pattern) {
            for (const auto& note : pattern->notes) {
                const auto* clip = activeClip(*d);
                const double offset = clip ? clip->start - clip->sourceOffset : 0.0;
                const QRectF noteRect(d->keyboardWidth + (offset + note.start - d->visibleStart) * d->pixelsPerQuarter,
                    d->rulerHeight + (d->topPitch - note.pitch) * d->noteHeight,
                    note.length * d->pixelsPerQuarter, d->noteHeight);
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
