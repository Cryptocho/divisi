#include "../app/desktop/timeline/timeline_canvas.hpp"

#include <algorithm>
#include <QGuiApplication>
#include <QImage>
#include <QQuickWindow>
#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QPair>
#include <QSGGeometry>
#include <QSGGeometryNode>
#include <QSGNode>

#include <cmath>
#include <cstdint>
#include <iostream>
#include <limits>
#include <stdexcept>

using namespace divisi::desktop;

namespace {
void check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

int colorVertexCount(QSGGeometryNode* node, const QColor& color) {
    if (!node || !node->geometry()) return 0;
    const auto* vertices = node->geometry()->vertexDataAsColoredPoint2D();
    int count = 0;
    for (int i = 0; i < node->geometry()->vertexCount(); ++i)
        if (vertices[i].r == color.red() && vertices[i].g == color.green() &&
            vertices[i].b == color.blue() && vertices[i].a == color.alpha())
            ++count;
    return count;
}
bool hasGridVertexAt(QSGGeometryNode* node, const QColor& color, double expectedX) {
    if (!node || !node->geometry()) return false;
    const auto* vertices = node->geometry()->vertexDataAsColoredPoint2D();
    const int red = (color.red() * color.alpha() + 127) / 255;
    const int green = (color.green() * color.alpha() + 127) / 255;
    const int blue = (color.blue() * color.alpha() + 127) / 255;
    for (int i = 0; i < node->geometry()->vertexCount(); ++i) {
        const auto& vertex = vertices[i];
        if (std::abs(vertex.x - expectedX) < 0.02 &&
            vertex.r == red && vertex.g == green && vertex.b == blue &&
            vertex.a == color.alpha())
            return true;
    }
    return false;
}


QJsonObject timeValue(int numerator, int denominator = 1) {
    return {{QStringLiteral("numerator"), numerator}, {QStringLiteral("denominator"), denominator}};
}

QJsonObject audioProject(const QString& timebase = QStringLiteral("musical"),
                         bool tempoChange = true, const QString& trackKind = QStringLiteral("audio")) {
    const std::uint64_t frames = tempoChange ? 176'400 : 88'200;
    QJsonArray tracks{QJsonObject{{QStringLiteral("id"), QStringLiteral("track-a")},
        {QStringLiteral("name"), QStringLiteral("Audio")}, {QStringLiteral("kind"), trackKind},
        {QStringLiteral("order"), 0}, {QStringLiteral("color"), QStringLiteral("#55aa88")}}};
    QJsonArray assets{QJsonObject{{QStringLiteral("id"), QStringLiteral("asset-a")},
        {QStringLiteral("content_hash"), QStringLiteral("hash-a")}, {QStringLiteral("media_type"), QStringLiteral("audio/wav")},
        {QStringLiteral("sample_rate"), 44'100}, {QStringLiteral("channels"), 2},
        {QStringLiteral("frames"), static_cast<double>(frames)}}};
    QJsonObject clip{{QStringLiteral("id"), QStringLiteral("clip-a")},
        {QStringLiteral("track_id"), QStringLiteral("track-a")}, {QStringLiteral("asset_id"), QStringLiteral("asset-a")},
        {QStringLiteral("timebase"), timebase}, {QStringLiteral("start"), timeValue(4)},
        {QStringLiteral("length"), timeValue(4)}, {QStringLiteral("source_start_frame"), 0},
        {QStringLiteral("source_end_frame"), static_cast<double>(frames)}, {QStringLiteral("gain"), 1.0},
        {QStringLiteral("loop"), false}};
    if (timebase == QStringLiteral("absolute")) {
        clip.insert(QStringLiteral("absolute_frame_anchor"), 96'000);
        clip.insert(QStringLiteral("absolute_duration_frames"), 96'000);
    }
    QJsonArray clips{clip};
    QJsonArray tempo{{QJsonObject{{QStringLiteral("at"), timeValue(0)}, {QStringLiteral("bpm"), 120.0}}}};
    if (tempoChange)
        tempo.append(QJsonObject{{QStringLiteral("at"), timeValue(4)}, {QStringLiteral("bpm"), 60.0}});
    return {{QStringLiteral("sample_rate"), 48'000}, {QStringLiteral("tracks"), tracks},
        {QStringLiteral("assets"), assets}, {QStringLiteral("clips"), clips},
        {QStringLiteral("patterns"), QJsonArray{}}, {QStringLiteral("tempo_map"), tempo},
        {QStringLiteral("time_signature_map"), QJsonArray{QJsonObject{{QStringLiteral("at"), timeValue(0)},
            {QStringLiteral("numerator"), 4}, {QStringLiteral("denominator"), 4}}}}};
}
QJsonObject nonuniformAbsoluteProject() {
    QJsonObject project = audioProject(QStringLiteral("absolute"), true);
    project.insert(QStringLiteral("sample_rate"), 44'100);
    project.insert(QStringLiteral("tempo_map"), QJsonArray{
        QJsonObject{{QStringLiteral("at"), timeValue(0)}, {QStringLiteral("bpm"), 120.0}},
        QJsonObject{{QStringLiteral("at"), timeValue(4)}, {QStringLiteral("bpm"), 90.0}},
        QJsonObject{{QStringLiteral("at"), timeValue(7)}, {QStringLiteral("bpm"), 150.0}}});
    project.insert(QStringLiteral("time_signature_map"), QJsonArray{
        QJsonObject{{QStringLiteral("at"), timeValue(0)},
            {QStringLiteral("numerator"), 4}, {QStringLiteral("denominator"), 4}},
        QJsonObject{{QStringLiteral("at"), timeValue(4)},
            {QStringLiteral("numerator"), 3}, {QStringLiteral("denominator"), 4}},
        QJsonObject{{QStringLiteral("at"), timeValue(7)},
            {QStringLiteral("numerator"), 7}, {QStringLiteral("denominator"), 8}}});
    QJsonObject clip = project.value(QStringLiteral("clips")).toArray().first().toObject();
    // Deliberately stale musical fields prove the absolute frame anchor wins.
    clip.insert(QStringLiteral("start"), timeValue(20));
    clip.insert(QStringLiteral("length"), timeValue(2));
    clip.insert(QStringLiteral("source_start_frame"), 500);
    clip.insert(QStringLiteral("source_end_frame"), 108'545);
    clip.insert(QStringLiteral("absolute_frame_anchor"), 77'175); // QN 3.5 at 44.1 kHz.
    clip.insert(QStringLiteral("absolute_duration_frames"), 108'045); // QN 7.5.
    project.insert(QStringLiteral("clips"), QJsonArray{clip});
    return project;
}

double qnField(const QJsonObject& object, const QString& field) {
    const QJsonObject time = object.value(field).toObject();
    const double denominator = time.value(QStringLiteral("denominator")).toDouble();
    return denominator > 0.0
        ? time.value(QStringLiteral("numerator")).toDouble() / denominator : 0.0;
}

class ArrangementProbe final : public ArrangementCanvas {
public:
    using ArrangementCanvas::ArrangementCanvas;
    QSGNode* renderOnce() { return updatePaintNode(nullptr, nullptr); }
    bool press(const QPointF& point) { return mousePressAt(point, Qt::LeftButton, Qt::NoModifier); }
    bool move(const QPointF& point) { return mouseMoveAt(point, Qt::LeftButton, Qt::NoModifier); }
    bool release(const QPointF& point) { return mouseReleaseAt(point, Qt::LeftButton, Qt::NoModifier); }
    bool doubleClick(const QPointF& point) { return mouseDoubleClickAt(point, Qt::LeftButton, Qt::NoModifier); }
};

class PianoProbe final : public PianoRollCanvas {
public:
    using PianoRollCanvas::PianoRollCanvas;
    QSGNode* renderOnce() { return updatePaintNode(nullptr, nullptr); }
    bool press(const QPointF& point) { return mousePressAt(point, Qt::LeftButton, Qt::NoModifier); }
    bool release(const QPointF& point) { return mouseReleaseAt(point, Qt::LeftButton, Qt::NoModifier); }
};

void setup(ArrangementProbe& canvas, const QJsonObject& project) {
    canvas.setWidth(800);
    canvas.setHeight(100);
    canvas.setHeaderHeight(30);
    canvas.setRowHeight(40);
    canvas.setPixelsPerQuarter(50.0);
    canvas.setVisibleStartQuarterNotes(0.0);
    canvas.setSnapQuarterNotes(0.25);
    canvas.setProject(project);
}

QJsonObject lastFields(const QJsonObject& arguments) {
    return arguments.value(QStringLiteral("fields")).toObject();
}

void testMusicalLeftTrimUsesAssetRateAndTempoMap() {
    ArrangementProbe canvas;
    setup(canvas, audioProject());
    QString operation;
    QJsonObject arguments;
    int requests = 0;
    QObject::connect(&canvas, &TimelineCanvas::editRequested, &canvas,
        [&](const QString& op, const QJsonObject& args) { operation = op; arguments = args; ++requests; });
    check(canvas.press({201.0, 50.0}), "left edge did not hit audio clip");
    check(canvas.move({250.0, 50.0}), "left trim preview did not move");
    check(canvas.release({250.0, 50.0}), "left trim did not finish");
    const auto fields = lastFields(arguments);
    check(requests == 1 && operation == QStringLiteral("clip.update"), "left trim must issue one clip.update");
    check(arguments.value(QStringLiteral("clip_id")).toString() == QStringLiteral("clip-a"), "left trim clip id changed");
    check(std::abs(fields.value(QStringLiteral("start")).toObject().value(QStringLiteral("numerator")).toDouble() /
                   fields.value(QStringLiteral("start")).toObject().value(QStringLiteral("denominator")).toDouble() - 5.0) < 1e-9,
          "left trim start is not QN 5");
    check(std::abs(fields.value(QStringLiteral("length")).toObject().value(QStringLiteral("numerator")).toDouble() /
                   fields.value(QStringLiteral("length")).toObject().value(QStringLiteral("denominator")).toDouble() - 3.0) < 1e-9,
          "left trim did not preserve the right edge");
    check(fields.value(QStringLiteral("source_start_frame")).toDouble() == 44'100.0,
          "left trim did not use source rate and tempo map");
    check(fields.value(QStringLiteral("source_end_frame")).toDouble() == 176'400.0,
          "left trim changed the half-open source end");
}

void testMusicalRightTrimUsesSourceRate() {
    ArrangementProbe canvas;
    setup(canvas, audioProject());
    QJsonObject arguments;
    int requests = 0;
    QObject::connect(&canvas, &TimelineCanvas::editRequested, &canvas,
        [&](const QString&, const QJsonObject& args) { arguments = args; ++requests; });
    check(canvas.press({399.0, 50.0}), "right edge did not hit audio clip");
    check(canvas.move({300.0, 50.0}), "right trim preview did not move");
    check(canvas.release({300.0, 50.0}), "right trim did not finish");
    const auto fields = lastFields(arguments);
    const auto length = fields.value(QStringLiteral("length")).toObject();
    check(requests == 1, "right trim must issue exactly one transaction");
    check(std::abs(length.value(QStringLiteral("numerator")).toDouble() /
                   length.value(QStringLiteral("denominator")).toDouble() - 2.0) < 1e-9,
          "right trim did not preserve the left edge");
    check(fields.value(QStringLiteral("source_start_frame")).toDouble() == 0.0,
          "right trim changed the half-open source start");
    check(fields.value(QStringLiteral("source_end_frame")).toDouble() == 88'200.0,
          "right trim did not convert QN through the 44.1 kHz asset rate");
}

void testAbsoluteLeftTrimUpdatesProjectAndSourceFrames() {
    ArrangementProbe canvas;
    setup(canvas, audioProject(QStringLiteral("absolute"), false));
    QJsonObject arguments;
    QObject::connect(&canvas, &TimelineCanvas::editRequested, &canvas,
        [&](const QString&, const QJsonObject& args) { arguments = args; });
    check(canvas.press({201.0, 50.0}), "absolute clip left edge did not hit");
    check(canvas.move({250.0, 50.0}), "absolute trim preview did not move");
    check(canvas.release({250.0, 50.0}), "absolute trim did not finish");
    const auto fields = lastFields(arguments);
    check(fields.value(QStringLiteral("source_start_frame")).toDouble() == 22'050.0,
          "absolute trim did not convert project frames to source rate");
    check(fields.value(QStringLiteral("absolute_frame_anchor")).toDouble() == 120'000.0,
          "absolute trim did not move its timeline anchor");
    check(fields.value(QStringLiteral("absolute_duration_frames")).toDouble() == 72'000.0,
          "absolute trim did not preserve the absolute right edge");
}
void testNonuniformAbsolutePositionAndTrimAt44100() {
    ArrangementProbe canvas;
    setup(canvas, nonuniformAbsoluteProject());
    QString operation;
    QJsonObject arguments;
    QObject::connect(&canvas, &TimelineCanvas::editRequested, &canvas,
        [&](const QString& op, const QJsonObject& args) { operation = op; arguments = args; });

    // At 44.1 kHz, absolute frame 77,175 maps to QN 3.5. A stale JSON start
    // would put this clip outside the viewport and miss the trim hit target.
    check(canvas.press({176.0, 50.0}), "44.1 kHz absolute clip was not positioned from its frame anchor");
    check(canvas.move({200.0, 50.0}), "44.1 kHz nonuniform absolute trim preview did not move");
    check(canvas.release({200.0, 50.0}), "44.1 kHz nonuniform absolute trim did not finish");
    const auto fields = lastFields(arguments);
    check(operation == QStringLiteral("clip.update"), "nonuniform absolute trim did not issue clip.update");
    check(qnField(fields, QStringLiteral("start")) == 4.0 &&
          qnField(fields, QStringLiteral("length")) == 3.5,
          "absolute trim did not retain the canonical right endpoint at QN 7.5");
    check(fields.value(QStringLiteral("absolute_frame_anchor")).toDouble() == 88'200.0,
          "44.1 kHz trim did not map QN 4 to the absolute frame anchor");
    check(fields.value(QStringLiteral("absolute_duration_frames")).toDouble() == 97'020.0,
          "44.1 kHz trim did not preserve the original absolute end frame");
    check(fields.value(QStringLiteral("source_start_frame")).toDouble() == 11'525.0,
          "44.1 kHz absolute trim did not rescale the frame-anchored source offset");
    check(fields.value(QStringLiteral("source_end_frame")).toDouble() == 108'545.0,
          "44.1 kHz absolute trim changed the half-open source end");
}

void testNonuniformAbsoluteSplitIsTimeAnchoredAt44100() {
    ArrangementProbe canvas;
    setup(canvas, nonuniformAbsoluteProject());
    canvas.setSelectedIds({QStringLiteral("clip-a")});
    canvas.setPlayheadQuarterNotes(4.25);
    QJsonArray operations;
    QObject::connect(&canvas, &TimelineCanvas::editBatchRequested, &canvas,
        [&](const QJsonArray& ops, const QString&) { operations = ops; });
    check(canvas.splitSelectedAudioAtPlayhead(), "44.1 kHz absolute split at QN 4.25 was rejected");
    check(operations.size() == 2, "44.1 kHz absolute split must stay one two-operation batch");
    const auto leftFields = operations[0].toObject().value(QStringLiteral("fields")).toObject();
    const auto right = operations[1].toObject().value(QStringLiteral("clip")).toObject();
    check(leftFields.value(QStringLiteral("source_end_frame")).toDouble() == 18'875.0 &&
          right.value(QStringLiteral("source_start_frame")).toDouble() == 18'875.0,
          "absolute split did not use the canonical 44.1 kHz frame at QN 4.25");
    check(leftFields.value(QStringLiteral("absolute_duration_frames")).toDouble() == 18'375.0,
          "absolute split left half was not anchored to the frame-time endpoint");
    check(right.value(QStringLiteral("absolute_frame_anchor")).toDouble() == 95'550.0 &&
          right.value(QStringLiteral("absolute_duration_frames")).toDouble() == 89'670.0,
          "absolute split right half did not preserve its exact project-frame window");
    check(qnField(right, QStringLiteral("start")) == 4.25 &&
          qnField(right, QStringLiteral("length")) == 3.25,
          "absolute split did not publish the matching musical frame-window projection");
}


void testSplitIsOneBatchWithAdjacentHalfOpenSourceRanges() {
    ArrangementProbe canvas;
    setup(canvas, audioProject());
    canvas.setSelectedIds({QStringLiteral("clip-a")});
    canvas.setPlayheadQuarterNotes(6.0);
    int batches = 0;
    QJsonArray operations;
    QString label;
    QObject::connect(&canvas, &TimelineCanvas::editBatchRequested, &canvas,
        [&](const QJsonArray& ops, const QString& name) { operations = ops; label = name; ++batches; });
    check(canvas.splitSelectedAudioAtPlayhead(), "split at playhead was not accepted");
    check(batches == 1 && operations.size() == 2, "split must be one two-operation batch");
    check(label == QStringLiteral("在播放头拆分音频片段"), "split transaction intent label changed");
    const auto left = operations[0].toObject();
    const auto leftFields = left.value(QStringLiteral("fields")).toObject();
    const auto right = operations[1].toObject().value(QStringLiteral("clip")).toObject();
    check(left.value(QStringLiteral("op")).toString() == QStringLiteral("clip.update"), "split first op must trim left clip");
    check(operations[1].toObject().value(QStringLiteral("op")).toString() == QStringLiteral("clip.create"),
          "split second op must create right clip");
    check(leftFields.value(QStringLiteral("source_end_frame")).toDouble() == 88'200.0,
          "left half must end at the split source frame");
    check(right.value(QStringLiteral("source_start_frame")).toDouble() == 88'200.0 &&
          right.value(QStringLiteral("source_end_frame")).toDouble() == 176'400.0,
          "right half must start at the split frame and retain the original end");
    check(right.value(QStringLiteral("start")).toObject().value(QStringLiteral("numerator")).toDouble() /
          right.value(QStringLiteral("start")).toObject().value(QStringLiteral("denominator")).toDouble() == 6.0,
          "right split clip timeline start is not QN 6");
}

void testAudioDoubleClickUsesAudioScopeAndEmptyProjectClearsSelection() {
    ArrangementProbe canvas;
    setup(canvas, audioProject(QStringLiteral("musical"), false, QStringLiteral("reference")));
    QString clipId, scope;
    QObject::connect(&canvas, &TimelineCanvas::openClipRequested, &canvas,
        [&](const QString& id, const QString& editScope) { clipId = id; scope = editScope; });
    check(canvas.doubleClick({250.0, 50.0}), "reference waveform clip did not open");
    check(clipId == QStringLiteral("clip-a") && scope == QStringLiteral("audio"),
          "audio/reference navigation entered MIDI Pattern scope");
    canvas.setSelectedIds({QStringLiteral("clip-a")});
    canvas.setSelectionStartQuarterNotes(2.0);
    canvas.setSelectionEndQuarterNotes(7.0);
    canvas.setProject(QJsonObject{{QStringLiteral("tracks"), QJsonArray{}}});
    check(canvas.selectedIds().isEmpty() && canvas.selectionStartQuarterNotes() == 0.0 &&
          canvas.selectionEndQuarterNotes() == 0.0, "empty project retained clip focus guides");
}

QJsonObject pianoBoundaryProject() {
    QJsonArray notes{
        QJsonObject{{QStringLiteral("id"), QStringLiteral("bottom-visible")},
            {QStringLiteral("start"), timeValue(0)}, {QStringLiteral("length"), timeValue(1, 2)},
            {QStringLiteral("pitch"), 53}, {QStringLiteral("velocity"), 0.8}},
        QJsonObject{{QStringLiteral("id"), QStringLiteral("below-content")},
            {QStringLiteral("start"), timeValue(0)}, {QStringLiteral("length"), timeValue(1, 2)},
            {QStringLiteral("pitch"), 52}, {QStringLiteral("velocity"), 0.8}}};
    return {{QStringLiteral("tracks"), QJsonArray{QJsonObject{
                {QStringLiteral("id"), QStringLiteral("track-midi")},
                {QStringLiteral("kind"), QStringLiteral("instrument")}, {QStringLiteral("order"), 0}}}},
        {QStringLiteral("patterns"), QJsonArray{QJsonObject{{QStringLiteral("id"), QStringLiteral("pattern-a")},
                {QStringLiteral("loop_duration"), timeValue(4)}, {QStringLiteral("notes"), notes}}}},
        {QStringLiteral("clips"), QJsonArray{QJsonObject{{QStringLiteral("id"), QStringLiteral("clip-midi")},
                {QStringLiteral("track_id"), QStringLiteral("track-midi")},
                {QStringLiteral("pattern_id"), QStringLiteral("pattern-a")},
                {QStringLiteral("start"), timeValue(0)}, {QStringLiteral("length"), timeValue(4)},
                {QStringLiteral("loop"), false}}}}};
}

void setupPianoBoundary(PianoProbe& canvas, const QJsonObject& project) {
    canvas.setWidth(300);
    canvas.setHeight(300);
    canvas.setKeyboardWidth(68.0);
    canvas.setPixelsPerQuarter(50.0);
    canvas.setVisibleStartQuarterNotes(0.0);
    canvas.setProject(project);
    canvas.setClipId(QStringLiteral("clip-midi"));
    canvas.setTopPitch(70);
}

QJsonObject velocityNote(const QString& id, int startNumerator, int startDenominator,
                         int pitch, double velocity) {
    return {{QStringLiteral("id"), id}, {QStringLiteral("start"), timeValue(startNumerator, startDenominator)},
        {QStringLiteral("length"), timeValue(1)}, {QStringLiteral("pitch"), pitch},
        {QStringLiteral("velocity"), velocity}};
}

QJsonObject pianoVelocityProject(const QJsonArray& notes) {
    return {{QStringLiteral("tracks"), QJsonArray{QJsonObject{
                {QStringLiteral("id"), QStringLiteral("track-midi")},
                {QStringLiteral("kind"), QStringLiteral("instrument")}, {QStringLiteral("order"), 0}}}},
        {QStringLiteral("patterns"), QJsonArray{QJsonObject{{QStringLiteral("id"), QStringLiteral("pattern-a")},
                {QStringLiteral("loop_duration"), timeValue(4)}, {QStringLiteral("notes"), notes}}}},
        {QStringLiteral("clips"), QJsonArray{QJsonObject{{QStringLiteral("id"), QStringLiteral("clip-midi")},
                {QStringLiteral("track_id"), QStringLiteral("track-midi")},
                {QStringLiteral("pattern_id"), QStringLiteral("pattern-a")},
                {QStringLiteral("start"), timeValue(0)}, {QStringLiteral("length"), timeValue(4)},
                {QStringLiteral("loop"), false}}}}};
}

void testVelocityHitTestingUsesStemAndDisambiguatesChords() {
    const QJsonObject project = pianoVelocityProject(QJsonArray{
        velocityNote(QStringLiteral("top-overlap"), 1, 2, 70, 0.9),
        velocityNote(QStringLiteral("selected-lower"), 1, 1, 60, 0.2)});
    PianoProbe overlap;
    setupPianoBoundary(overlap, project);
    overlap.setIndependentCopy(true);
    overlap.setSelectedIds({QStringLiteral("selected-lower")});
    QString targetId;
    QJsonObject initial;
    double updatedVelocity = -1.0;
    QObject::connect(&overlap, &TimelineCanvas::gestureBegan, &overlap,
        [&](const QString& kind, const QJsonObject& target, const QJsonObject& values) {
            if (kind != QStringLiteral("note.velocity")) return;
            targetId = target.value(QStringLiteral("note_id")).toString();
            initial = values;
        });
    QObject::connect(&overlap, &TimelineCanvas::gestureUpdated, &overlap,
        [&](const QJsonObject& values) { updatedVelocity = values.value(QStringLiteral("velocity")).toDouble(-1.0); });
    constexpr double laneY = 260.0;
    check(overlap.press({118.0, laneY}), "velocity stem beneath an overlapping high note was not hittable");
    check(targetId == QStringLiteral("selected-lower"),
          "an unrelated top-pitch note hijacked the velocity edit");
    check(overlap.selectedIds() == QStringList{QStringLiteral("selected-lower")},
          "velocity hit did not preserve the selected note");
    check(initial.value(QStringLiteral("scope")).toString() == QStringLiteral("clip") &&
          initial.value(QStringLiteral("independentCopy")).toBool(),
          "velocity gesture lost independent-copy scope");
    check(std::abs(updatedVelocity - (300.0 - laneY) / 64.0) < 1e-9,
          "velocity drag did not use the pointer's normalized lane value");
    overlap.release({118.0, laneY});

    PianoProbe handleEdge;
    setupPianoBoundary(handleEdge, pianoVelocityProject(QJsonArray{
        velocityNote(QStringLiteral("edge-note"), 1, 1, 60, 0.5)}));
    targetId.clear();
    QObject::connect(&handleEdge, &TimelineCanvas::gestureBegan, &handleEdge,
        [&](const QString& kind, const QJsonObject& target, const QJsonObject&) {
            if (kind == QStringLiteral("note.velocity"))
                targetId = target.value(QStringLiteral("note_id")).toString();
        });
    check(handleEdge.press({107.5, laneY}),
          "velocity handle's visible edge hit area was rejected");
    check(targetId == QStringLiteral("edge-note"),
          "clicking just outside the velocity bar did not hit its expanded handle area");
    handleEdge.release({107.5, laneY});

    PianoProbe selectedChord;
    setupPianoBoundary(selectedChord, pianoVelocityProject(QJsonArray{
        velocityNote(QStringLiteral("chord-low"), 1, 1, 60, 0.2),
        velocityNote(QStringLiteral("chord-high"), 1, 1, 64, 0.8)}));
    selectedChord.setSelectedIds({QStringLiteral("chord-high")});
    targetId.clear();
    QObject::connect(&selectedChord, &TimelineCanvas::gestureBegan, &selectedChord,
        [&](const QString& kind, const QJsonObject& target, const QJsonObject&) {
            if (kind == QStringLiteral("note.velocity"))
                targetId = target.value(QStringLiteral("note_id")).toString();
        });
    check(selectedChord.press({118.0, laneY}), "shared chord velocity midpoint was rejected");
    check(targetId == QStringLiteral("chord-high"),
          "the selected chord note did not win an overlapping velocity hit");
    selectedChord.release({118.0, laneY});

    PianoProbe individualChord;
    setupPianoBoundary(individualChord, pianoVelocityProject(QJsonArray{
        velocityNote(QStringLiteral("chord-low"), 1, 1, 60, 0.2),
        velocityNote(QStringLiteral("chord-middle"), 1, 1, 64, 0.5),
        velocityNote(QStringLiteral("chord-high"), 1, 1, 67, 0.8)}));
    individualChord.setIndependentCopy(false);
    const QList<QPair<double, QString>> chordStems{
        {106.0, QStringLiteral("chord-low")},
        {118.0, QStringLiteral("chord-middle")},
        {130.0, QStringLiteral("chord-high")}};
    bool sharedScope = false;
    QObject::connect(&individualChord, &TimelineCanvas::gestureBegan, &individualChord,
        [&](const QString& kind, const QJsonObject& target, const QJsonObject& initialValues) {
            if (kind != QStringLiteral("note.velocity")) return;
            targetId = target.value(QStringLiteral("note_id")).toString();
            sharedScope = initialValues.value(QStringLiteral("scope")).toString() ==
                QStringLiteral("shared");
        });
    for (const auto& [x, expectedId] : chordStems) {
        targetId.clear();
        sharedScope = false;
        check(individualChord.press({x, laneY}), "individual chord velocity stem was not hittable");
        check(targetId == expectedId,
              "clicking a chord's distinct velocity stem selected a different note");
        check(sharedScope, "velocity gesture changed shared-edit scope");
        check(individualChord.selectedIds() == QStringList{expectedId},
              "individual chord velocity edit did not select its target note");
        individualChord.release({x, laneY});
    }
    PianoProbe offscreenChord;
    setupPianoBoundary(offscreenChord, pianoVelocityProject(QJsonArray{
        velocityNote(QStringLiteral("offscreen-low"), -1, 10, 60, 0.2),
        velocityNote(QStringLiteral("offscreen-middle"), -1, 10, 64, 0.5),
        velocityNote(QStringLiteral("offscreen-high"), -1, 10, 67, 0.8)}));
    QString offscreenGesture;
    QObject::connect(&offscreenChord, &TimelineCanvas::gestureBegan, &offscreenChord,
        [&](const QString& kind, const QJsonObject&, const QJsonObject&) { offscreenGesture = kind; });
    check(offscreenChord.press({68.0, laneY}), "offscreen velocity lane pointer was rejected");
    check(offscreenGesture.isEmpty() && offscreenChord.selectedIds().isEmpty(),
          "an offscreen chord onset was clamped into the visible velocity lane");
    offscreenChord.release({68.0, laneY});
}

void testPianoNotesAndHitTestsStayInsideContentBounds() {
    const auto project = pianoBoundaryProject();
    PianoProbe render;
    setupPianoBoundary(render, project);
    QSGNode* root = render.renderOnce();
    check(root && root->childCount() >= 4, "piano scene graph layers are missing");
    auto* content = static_cast<QSGGeometryNode*>(root->childAtIndex(1));
    const auto* vertices = content->geometry()->vertexDataAsColoredPoint2D();
    int noteVertices = 0;
    for (int i = 0; i < content->geometry()->vertexCount(); ++i) {
        const auto& vertex = vertices[i];
        if (vertex.r != 201 || vertex.g != 140 || vertex.b != 229 || vertex.a != 255) continue;
        ++noteVertices;
        check(vertex.x >= 68.0f && vertex.y >= 26.0f && vertex.y <= 236.0f,
              "piano note geometry crossed the keyboard/content/velocity boundary");
    }
    check(noteVertices >= 6, "bottom visible note did not render");
    delete root;

    QString hitKind;
    PianoProbe keyboard;
    setupPianoBoundary(keyboard, project);
    QObject::connect(&keyboard, &TimelineCanvas::gestureBegan, &keyboard,
        [&](const QString& kind, const QJsonObject&, const QJsonObject&) { hitKind = kind; });
    check(keyboard.press({67.0, 232.0}), "keyboard-area pointer was rejected");
    check(hitKind.isEmpty(), "keyboard area hit an adjacent piano note");

    PianoProbe note;
    setupPianoBoundary(note, project);
    QObject::connect(&note, &TimelineCanvas::gestureBegan, &note,
        [&](const QString& kind, const QJsonObject&, const QJsonObject&) { hitKind = kind; });
    hitKind.clear();
    check(note.press({68.0, 232.0}), "bottom visible note was not hittable");
    check(hitKind == QStringLiteral("note.move"), "content area hit test did not choose the note");
    note.release({68.0, 232.0});

    PianoProbe velocity;
    setupPianoBoundary(velocity, project);
    QObject::connect(&velocity, &TimelineCanvas::gestureBegan, &velocity,
        [&](const QString& kind, const QJsonObject&, const QJsonObject&) { hitKind = kind; });
    hitKind.clear();
    check(velocity.press({68.0, 236.0}), "velocity lane pointer was rejected");
    check(hitKind == QStringLiteral("note.velocity"), "velocity lane hit a piano note instead");
    velocity.release({68.0, 236.0});
}

void testGhostNotesAreOptionalDimAndReadOnly() {
    const QJsonArray tracks{
        QJsonObject{{QStringLiteral("id"), QStringLiteral("track-active")},
            {QStringLiteral("kind"), QStringLiteral("instrument")}, {QStringLiteral("order"), 0}},
        QJsonObject{{QStringLiteral("id"), QStringLiteral("track-ghost")},
            {QStringLiteral("kind"), QStringLiteral("instrument")}, {QStringLiteral("order"), 1}}};
    const QJsonObject activeNote{{QStringLiteral("id"), QStringLiteral("active-note")},
        {QStringLiteral("start"), timeValue(0)}, {QStringLiteral("length"), timeValue(1, 2)},
        {QStringLiteral("pitch"), 60}, {QStringLiteral("velocity"), 0.8}};
    const QJsonObject ghostNote{{QStringLiteral("id"), QStringLiteral("ghost-note")},
        {QStringLiteral("start"), timeValue(3, 2)}, {QStringLiteral("length"), timeValue(1, 2)},
        {QStringLiteral("pitch"), 62}, {QStringLiteral("velocity"), 0.3}};
    const QJsonObject activePattern{{QStringLiteral("id"), QStringLiteral("pattern-active")},
        {QStringLiteral("loop_duration"), timeValue(4)}, {QStringLiteral("notes"), QJsonArray{activeNote}}};
    const QJsonObject ghostPattern{{QStringLiteral("id"), QStringLiteral("pattern-ghost")},
        {QStringLiteral("loop_duration"), timeValue(2)}, {QStringLiteral("notes"), QJsonArray{ghostNote}}};
    const QJsonObject activeClip{{QStringLiteral("id"), QStringLiteral("clip-active")},
        {QStringLiteral("track_id"), QStringLiteral("track-active")},
        {QStringLiteral("pattern_id"), QStringLiteral("pattern-active")},
        {QStringLiteral("start"), timeValue(8)}, {QStringLiteral("length"), timeValue(4)},
        {QStringLiteral("source_offset"), timeValue(0)}, {QStringLiteral("loop"), false}};
    const QJsonObject ghostClip{{QStringLiteral("id"), QStringLiteral("clip-ghost")},
        {QStringLiteral("track_id"), QStringLiteral("track-ghost")},
        {QStringLiteral("pattern_id"), QStringLiteral("pattern-ghost")},
        {QStringLiteral("start"), timeValue(8)}, {QStringLiteral("length"), timeValue(4)},
        {QStringLiteral("source_offset"), timeValue(1, 2)}, {QStringLiteral("transpose"), 2},
        {QStringLiteral("loop"), true}};
    const QJsonObject project{{QStringLiteral("tracks"), tracks},
        {QStringLiteral("patterns"), QJsonArray{activePattern, ghostPattern}},
        {QStringLiteral("clips"), QJsonArray{activeClip, ghostClip}}};
    const auto setupGhostProject = [&](PianoProbe& canvas, bool enableGhost) {
        canvas.setWidth(300);
        canvas.setHeight(300);
        canvas.setKeyboardWidth(68.0);
        canvas.setPixelsPerQuarter(50.0);
        canvas.setVisibleStartQuarterNotes(8.0);
        canvas.setProject(project);
        canvas.setClipId(QStringLiteral("clip-active"));
        canvas.setTopPitch(70);
        if (enableGhost) canvas.setGhostTrackId(QStringLiteral("track-ghost"));
    };

    PianoProbe disabled;
    setupGhostProject(disabled, false);
    QSGNode* disabledRoot = disabled.renderOnce();
    auto* disabledContent = static_cast<QSGGeometryNode*>(disabledRoot->childAtIndex(1));
    const int ordinaryVertices = disabledContent->geometry()->vertexCount();
    delete disabledRoot;

    PianoProbe rendered;
    setupGhostProject(rendered, true);
    rendered.setRootPitchClass(4);
    QSGNode* root = rendered.renderOnce();
    check(root && root->childCount() >= 4, "ghost-enabled piano scene graph is incomplete");
    auto* content = static_cast<QSGGeometryNode*>(root->childAtIndex(1));
    const auto* contentVertices = content->geometry()->vertexDataAsColoredPoint2D();
    int ghostVertices = 0;
    double minGhostX = std::numeric_limits<double>::max();
    double maxGhostX = std::numeric_limits<double>::lowest();
    double minGhostY = std::numeric_limits<double>::max();
    double maxGhostY = std::numeric_limits<double>::lowest();
    for (int i = 0; i < content->geometry()->vertexCount(); ++i) {
        const auto& vertex = contentVertices[i];
        if (vertex.r == 40 && vertex.g == 59 && vertex.b == 68 && vertex.a == 92) {
            ++ghostVertices;
            minGhostX = std::min(minGhostX, static_cast<double>(vertex.x));
            maxGhostX = std::max(maxGhostX, static_cast<double>(vertex.x));
            minGhostY = std::min(minGhostY, static_cast<double>(vertex.y));
            maxGhostY = std::max(maxGhostY, static_cast<double>(vertex.y));
        }
    }
    check(ghostVertices == 12 && content->geometry()->vertexCount() == ordinaryVertices + 12,
          "looped/offset ghost notes did not add exactly two dim batched quads");
    check(std::abs(minGhostX - 118.0) < 0.01 && std::abs(maxGhostX - 243.0) < 0.01 &&
          std::abs(minGhostY - 99.0) < 0.01 && std::abs(maxGhostY - 109.0) < 0.01,
          "ghost note offsets, loop repeats or transpose were not projected in arrangement time");
    auto* grid = static_cast<QSGGeometryNode*>(root->childAtIndex(0));
    const auto* gridVertices = grid->geometry()->vertexDataAsColoredPoint2D();
    int rootMarkers = 0;
    for (int i = 0; i < grid->geometry()->vertexCount(); ++i) {
        const auto& vertex = gridVertices[i];
        if (vertex.r == 180 && vertex.g == 133 && vertex.b == 70 && vertex.a == 180) {
            ++rootMarkers;
            check(vertex.x < 68.0f, "root pitch highlight escaped the piano keyboard gutter");
        }
    }
    check(rootMarkers >= 6, "root pitch class was not highlighted in the keyboard gutter");
    delete root;

    const QString screenshotPath = qEnvironmentVariable("DIVISI_TIMELINE_GHOST_SCREENSHOT");
    if (!screenshotPath.isEmpty()) {
        QQuickWindow window;
        window.setColor(QColor("#181b20"));
        window.resize(2048, 1152);
        PianoProbe visual(window.contentItem());
        visual.setWidth(2048);
        visual.setHeight(1152);
        visual.setKeyboardWidth(68.0);
        visual.setPixelsPerQuarter(60.0);
        visual.setVisibleStartQuarterNotes(8.0);
        visual.setProject(project);
        visual.setClipId(QStringLiteral("clip-active"));
        visual.setTopPitch(70);
        visual.setGhostTrackId(QStringLiteral("track-ghost"));
        visual.setRootPitchClass(4);
        window.show();
        QGuiApplication::processEvents();
        const QImage image = window.grabWindow();
        check(!image.isNull() && image.save(screenshotPath),
              "failed to save isolated ghost-note/root-key visual evidence");
        window.hide();
    }
    QString gestureKind;
    PianoProbe hitTest;
    setupGhostProject(hitTest, true);
    QObject::connect(&hitTest, &TimelineCanvas::gestureBegan, &hitTest,
        [&](const QString& kind, const QJsonObject&, const QJsonObject&) { gestureKind = kind; });
    check(hitTest.press({118.0, 100.0}), "ghost coordinate was rejected by the canvas");
    check(gestureKind.isEmpty() && hitTest.selectedIds().isEmpty(),
          "read-only ghost note participated in hit testing or selection");
    hitTest.release({118.0, 100.0});
}

void testStagedMergeMarksRenderAndClearWithoutAffectingCommittedNotes() {
    const QJsonObject base = pianoVelocityProject(QJsonArray{
        velocityNote(QStringLiteral("changed-note"), 0, 1, 60, 0.5),
        velocityNote(QStringLiteral("deleted-note"), 1, 1, 62, 0.6)});
    const QJsonObject candidate = pianoVelocityProject(QJsonArray{
        velocityNote(QStringLiteral("changed-note"), 1, 2, 61, 0.8),
        velocityNote(QStringLiteral("added-note"), 2, 1, 64, 0.7)});
    PianoProbe piano;
    setupPianoBoundary(piano, base);
    piano.setStagedMergePreview(QJsonObject{
        {QStringLiteral("valid"), true}, {QStringLiteral("project"), candidate}});
    QSGNode* pianoRoot = piano.renderOnce();
    auto* pianoContent = static_cast<QSGGeometryNode*>(pianoRoot->childAtIndex(1));
    check(colorVertexCount(pianoContent, QColor("#d7c3f2")) >= 12,
          "staged added/changed notes did not render as batched dashed outlines");
    check(colorVertexCount(pianoContent, QColor("#e8b69f")) >= 6,
          "staged note deletion did not retain a distinct dashed mark");
    delete pianoRoot;
    piano.setStagedMergePreview({});
    pianoRoot = piano.renderOnce();
    pianoContent = static_cast<QSGGeometryNode*>(pianoRoot->childAtIndex(1));
    check(colorVertexCount(pianoContent, QColor("#d7c3f2")) == 0 &&
          colorVertexCount(pianoContent, QColor("#e8b69f")) == 0,
          "clearing a staged proposal left candidate outlines in the piano scene");
    delete pianoRoot;
    QJsonObject sharedBase = pianoVelocityProject(QJsonArray{
        velocityNote(QStringLiteral("shared-note"), 1, 1, 60, 0.5)});
    QJsonObject secondInstance = sharedBase.value(QStringLiteral("clips")).toArray().first().toObject();
    secondInstance.insert(QStringLiteral("id"), QStringLiteral("clip-shared-copy"));
    secondInstance.insert(QStringLiteral("start"), timeValue(4));
    secondInstance.insert(QStringLiteral("source_offset"), timeValue(1));
    QJsonArray sharedClips = sharedBase.value(QStringLiteral("clips")).toArray();
    sharedClips.append(secondInstance);
    sharedBase.insert(QStringLiteral("clips"), sharedClips);
    QJsonObject sharedCandidate = sharedBase;
    const QJsonObject changedPatternProject = pianoVelocityProject(QJsonArray{
        velocityNote(QStringLiteral("shared-note"), 1, 2, 61, 0.8)});
    sharedCandidate.insert(QStringLiteral("patterns"),
                           changedPatternProject.value(QStringLiteral("patterns")));
    QJsonObject movedInstance = secondInstance;
    movedInstance.insert(QStringLiteral("source_offset"), timeValue(3, 2));
    sharedClips.replace(1, movedInstance);
    sharedCandidate.insert(QStringLiteral("clips"), sharedClips);
    PianoProbe sharedPiano;
    setupPianoBoundary(sharedPiano, sharedBase);
    sharedPiano.setClipId(QStringLiteral("clip-shared-copy"));
    sharedPiano.setVisibleStartQuarterNotes(2.0);
    sharedPiano.setStagedMergePreview(QJsonObject{
        {QStringLiteral("valid"), true}, {QStringLiteral("project"), sharedCandidate}});
    QSGNode* sharedRoot = sharedPiano.renderOnce();
    auto* sharedContent = static_cast<QSGGeometryNode*>(sharedRoot->childAtIndex(1));
    const auto* sharedVertices = sharedContent->geometry()->vertexDataAsColoredPoint2D();
    float proposedMinX = std::numeric_limits<float>::max();
    for (int i = 0; i < sharedContent->geometry()->vertexCount(); ++i) {
        if (sharedVertices[i].r == 215 && sharedVertices[i].g == 195 &&
            sharedVertices[i].b == 242 && sharedVertices[i].a == 255 &&
            sharedVertices[i].y < 236.0f)
            proposedMinX = std::min(proposedMinX, sharedVertices[i].x);
    }
    check(std::abs(proposedMinX - 118.0f) < 1.0f,
          "shared pattern preview did not use the selected clip's pinned source offset");
    delete sharedRoot;
    const QJsonObject triadBase = pianoVelocityProject(QJsonArray{
        velocityNote(QStringLiteral("voice-low"), 1, 2, 60, 0.2),
        velocityNote(QStringLiteral("voice-middle"), 1, 2, 62, 0.5),
        velocityNote(QStringLiteral("voice-high"), 1, 2, 64, 0.7)});
    const QJsonObject triadCandidate = pianoVelocityProject(QJsonArray{
        velocityNote(QStringLiteral("voice-low"), 1, 2, 60, 0.2),
        velocityNote(QStringLiteral("voice-middle"), 1, 2, 62, 0.5),
        velocityNote(QStringLiteral("voice-high"), 1, 2, 64, 0.9)});
    PianoProbe triad;
    setupPianoBoundary(triad, triadBase);
    triad.setStagedMergePreview(QJsonObject{
        {QStringLiteral("valid"), true}, {QStringLiteral("project"), triadCandidate}});
    QSGNode* triadRoot = triad.renderOnce();
    auto* triadContent = static_cast<QSGGeometryNode*>(triadRoot->childAtIndex(1));
    const auto* triadVertices = triadContent->geometry()->vertexDataAsColoredPoint2D();
    float ghostMinX = std::numeric_limits<float>::max();
    float ghostMaxX = std::numeric_limits<float>::lowest();
    for (int i = 0; i < triadContent->geometry()->vertexCount(); ++i) {
        const auto& vertex = triadVertices[i];
        if (vertex.r != 215 || vertex.g != 195 || vertex.b != 242 ||
            vertex.a != 255 || vertex.y < 236.0f)
            continue;
        ghostMinX = std::min(ghostMinX, vertex.x);
        ghostMaxX = std::max(ghostMaxX, vertex.x);
    }
    const float ghostX = (ghostMinX + ghostMaxX) * 0.5f;
    check(std::abs(ghostX - 105.0f) < 1.0f,
          "highest staged chord voice velocity mark did not retain its committed slot");
    delete triadRoot;
    QString gestureKind;
    QString gestureNoteId;
    QObject::connect(&triad, &TimelineCanvas::gestureBegan, &triad,
        [&](const QString& kind, const QJsonObject& target, const QJsonObject&) {
            gestureKind = kind;
            gestureNoteId = target.value(QStringLiteral("note_id")).toString();
        });
    check(triad.press({ghostX, 250.0}), "staged chord velocity column was not hittable");
    check(gestureKind == QStringLiteral("note.velocity") &&
          gestureNoteId == QStringLiteral("voice-high"),
          "staged velocity outline did not align with the actual highest-voice hit target");
    triad.release({ghostX, 250.0});
    ArrangementProbe arrangementNotes;
    setup(arrangementNotes, base);
    arrangementNotes.setStagedMergePreview(QJsonObject{
        {QStringLiteral("valid"), true}, {QStringLiteral("project"), candidate}});
    QSGNode* notesRoot = arrangementNotes.renderOnce();
    auto* notesContent = static_cast<QSGGeometryNode*>(notesRoot->childAtIndex(1));
    check(colorVertexCount(notesContent, QColor("#d7c3f2")) >= 6,
          "staged note changes did not render as ghost outlines inside arrangement clips");
    delete notesRoot;
    arrangementNotes.setStagedMergePreview({});
    notesRoot = arrangementNotes.renderOnce();
    notesContent = static_cast<QSGGeometryNode*>(notesRoot->childAtIndex(1));
    check(colorVertexCount(notesContent, QColor("#d7c3f2")) == 0,
          "clearing a staged proposal left note outlines inside arrangement clips");
    delete notesRoot;

    const QJsonObject arrangementBase = audioProject(QStringLiteral("musical"), false);
    QJsonObject arrangementCandidate = arrangementBase;
    QJsonObject movedClip = arrangementCandidate.value(QStringLiteral("clips")).toArray().first().toObject();
    movedClip.insert(QStringLiteral("start"), timeValue(6));
    arrangementCandidate.insert(QStringLiteral("clips"), QJsonArray{movedClip});
    ArrangementProbe arrangement;
    setup(arrangement, arrangementBase);
    arrangement.setStagedMergePreview(QJsonObject{
        {QStringLiteral("valid"), true}, {QStringLiteral("project"), arrangementCandidate}});
    QSGNode* arrangementRoot = arrangement.renderOnce();
    auto* arrangementContent = static_cast<QSGGeometryNode*>(arrangementRoot->childAtIndex(1));
    check(colorVertexCount(arrangementContent, QColor("#d7c3f2")) >= 12,
          "staged clip movement did not render a batched dashed arrangement outline");
    delete arrangementRoot;
    arrangement.setStagedMergePreview({});
    arrangementRoot = arrangement.renderOnce();
    arrangementContent = static_cast<QSGGeometryNode*>(arrangementRoot->childAtIndex(1));
    check(colorVertexCount(arrangementContent, QColor("#d7c3f2")) == 0,
          "clearing a staged proposal left candidate clip outlines in arrangement");
    delete arrangementRoot;
}

void testArrangementRulerLabelsHaveReadableLightInkAtDenseZoom() {
    QQuickWindow window;
    window.setColor(QColor("#181b20"));
    window.resize(420, 72);
    const QJsonObject project{
        {QStringLiteral("sample_rate"), 48'000},
        {QStringLiteral("tempo_map"), QJsonArray{QJsonObject{
            {QStringLiteral("at"), timeValue(0)}, {QStringLiteral("bpm"), 120.0}}}},
        {QStringLiteral("tracks"), QJsonArray{}},
        {QStringLiteral("patterns"), QJsonArray{}},
        {QStringLiteral("clips"), QJsonArray{}},
        {QStringLiteral("time_signature_map"), QJsonArray{QJsonObject{
            {QStringLiteral("at"), timeValue(0)}, {QStringLiteral("numerator"), 4},
            {QStringLiteral("denominator"), 4}}}}};
    ArrangementProbe canvas(window.contentItem());
    canvas.setWidth(420);
    canvas.setHeight(72);
    canvas.setHeaderHeight(32.0);
    canvas.setPixelsPerQuarter(4.0);
    canvas.setVisibleStartQuarterNotes(400'000.0);
    canvas.setProject(project);
    window.show();
    QGuiApplication::processEvents();
    const QImage image = window.grabWindow();
    check(!image.isNull(), "ruler label contrast test did not render a QQuickWindow frame");
    const double ratio = window.effectiveDevicePixelRatio();
    const int rulerPixels = std::min(image.height(), static_cast<int>(std::ceil(canvas.headerHeight() * ratio)));
    int readablePixels = 0;
    for (int y = 0; y < rulerPixels; ++y) {
        for (int x = 0; x < image.width(); ++x) {
            const QColor pixel = image.pixelColor(x, y);
            if (pixel.red() > 175 && pixel.green() > 170 && pixel.blue() > 155)
                ++readablePixels;
        }
    }
    window.hide();
    check(readablePixels > 20,
          "far-zoom high-digit bar labels are missing or lack high-contrast light ink");
}
void testNonuniformRulerMarkersShortBarsAndSevenEighthBeats() {
    QJsonObject project = nonuniformAbsoluteProject();
    project.insert(QStringLiteral("time_signature_map"), QJsonArray{
        QJsonObject{{QStringLiteral("at"), timeValue(0)},
            {QStringLiteral("numerator"), 4}, {QStringLiteral("denominator"), 4}},
        QJsonObject{{QStringLiteral("at"), timeValue(5)},
            {QStringLiteral("numerator"), 3}, {QStringLiteral("denominator"), 4}},
        QJsonObject{{QStringLiteral("at"), timeValue(7)},
            {QStringLiteral("numerator"), 7}, {QStringLiteral("denominator"), 8}}});
    ArrangementProbe canvas;
    setup(canvas, project);
    QSGNode* root = canvas.renderOnce();
    auto* grid = static_cast<QSGGeometryNode*>(root->childAtIndex(0));
    const QColor tempoMarker(0xe2, 0xa2, 0x62, 190);
    const QColor meterMarker(0x78, 0xb9, 0xc8, 200);
    const QColor beatLine(0x58, 0x60, 0x6b, 90);
    check(hasGridVertexAt(grid, tempoMarker, 200.5) &&
          hasGridVertexAt(grid, meterMarker, 250.5) &&
          hasGridVertexAt(grid, meterMarker, 350.5),
          "nonuniform tempo/meter boundaries or shortened bar start were not drawn at canonical QN positions");
    check(hasGridVertexAt(grid, beatLine, 375.5),
          "7/8 beat grid did not place the second eighth-note beat at QN 7.5");
    delete root;

    ArrangementProbe legacy;
    setup(legacy, audioProject(QStringLiteral("musical"), false));
    root = legacy.renderOnce();
    grid = static_cast<QSGGeometryNode*>(root->childAtIndex(0));
    check(!hasGridVertexAt(grid, tempoMarker, 200.5) &&
          !hasGridVertexAt(grid, meterMarker, 200.5),
          "legacy single-tempo 4/4 ruler gained unnecessary map markers");
    delete root;

    QQuickWindow window;
    window.setColor(QColor("#181b20"));
    window.resize(560, 76);
    ArrangementProbe labels(window.contentItem());
    labels.setWidth(560);
    labels.setHeight(76);
    labels.setHeaderHeight(32.0);
    labels.setPixelsPerQuarter(50.0);
    labels.setVisibleStartQuarterNotes(3.0);
    labels.setProject(project);
    window.show();
    QGuiApplication::processEvents();
    const QImage image = window.grabWindow();
    check(!image.isNull(), "nonuniform timing ruler did not render a QQuickWindow frame");
    const double ratio = window.effectiveDevicePixelRatio();
    const int markerLeft = static_cast<int>(std::floor((200.0 + 5.0) * ratio));
    const int markerRight = static_cast<int>(std::ceil((320.0) * ratio));
    const int rulerBottom = std::min(image.height(), static_cast<int>(std::ceil(15.0 * ratio)));
    int markerInkPixels = 0;
    for (int y = 0; y < rulerBottom; ++y) {
        for (int x = markerLeft; x < std::min(markerRight, image.width()); ++x) {
            const QColor pixel = image.pixelColor(x, y);
            if (pixel.green() > 110 && pixel.blue() > 100 &&
                pixel.green() > pixel.red() + 25 && pixel.blue() > pixel.red() + 15)
                ++markerInkPixels;
        }
    }
    window.hide();
    check(markerInkPixels > 5,
          "multi-segment ruler did not label the 150 BPM / 7/8 marker in its timing context");
}


void testQsgPathBatchesOneHundredThousandNotes() {
    QJsonArray notes;
    constexpr int noteCount = 100'000;
    for (int i = 0; i < noteCount; ++i) {
        notes.append(QJsonObject{{QStringLiteral("id"), QStringLiteral("n%1").arg(i)},
            {QStringLiteral("start"), QJsonObject{{QStringLiteral("numerator"), i},
                {QStringLiteral("denominator"), noteCount / 8}}},
            {QStringLiteral("length"), timeValue(1, 16)}, {QStringLiteral("pitch"), 60 + (i % 24)},
            {QStringLiteral("velocity"), 0.8}});
    }
    QJsonObject project{{QStringLiteral("tracks"), QJsonArray{QJsonObject{
            {QStringLiteral("id"), QStringLiteral("track-midi")}, {QStringLiteral("kind"), QStringLiteral("instrument")},
            {QStringLiteral("order"), 0}}}},
        {QStringLiteral("patterns"), QJsonArray{QJsonObject{{QStringLiteral("id"), QStringLiteral("pattern-a")},
            {QStringLiteral("loop_duration"), timeValue(8)}, {QStringLiteral("notes"), notes}}}},
        {QStringLiteral("clips"), QJsonArray{QJsonObject{{QStringLiteral("id"), QStringLiteral("clip-midi")},
            {QStringLiteral("track_id"), QStringLiteral("track-midi")}, {QStringLiteral("pattern_id"), QStringLiteral("pattern-a")},
            {QStringLiteral("start"), timeValue(0)}, {QStringLiteral("length"), timeValue(8)},
            {QStringLiteral("loop"), false}}}}};
    PianoProbe canvas;
    canvas.setWidth(1200); canvas.setHeight(500); canvas.setPixelsPerQuarter(100.0);
    canvas.setProject(project); canvas.setClipId(QStringLiteral("clip-midi")); canvas.setTopPitch(87);
    QSGNode* root = canvas.renderOnce();
    check(root && root->childCount() >= 4, "QSG scene graph layers were not batched");
    auto* content = static_cast<QSGGeometryNode*>(root->childAtIndex(1));
    check(content->geometry() && content->geometry()->vertexCount() >= noteCount * 6,
          "100k notes did not reach the batched QSG content geometry");
    delete root;
}
}

int main(int argc, char** argv) {
    QGuiApplication app(argc, argv);
    try {
        testMusicalLeftTrimUsesAssetRateAndTempoMap();
        testMusicalRightTrimUsesSourceRate();
        testAbsoluteLeftTrimUpdatesProjectAndSourceFrames();
        testNonuniformAbsolutePositionAndTrimAt44100();
        testNonuniformAbsoluteSplitIsTimeAnchoredAt44100();
        testSplitIsOneBatchWithAdjacentHalfOpenSourceRanges();
        testAudioDoubleClickUsesAudioScopeAndEmptyProjectClearsSelection();
        testVelocityHitTestingUsesStemAndDisambiguatesChords();
        testPianoNotesAndHitTestsStayInsideContentBounds();
        testGhostNotesAreOptionalDimAndReadOnly();
        testStagedMergeMarksRenderAndClearWithoutAffectingCommittedNotes();
        testArrangementRulerLabelsHaveReadableLightInkAtDenseZoom();
        testNonuniformRulerMarkersShortBarsAndSevenEighthBeats();
        testQsgPathBatchesOneHundredThousandNotes();
    } catch (const std::exception& error) {
        std::cerr << "timeline_audio: " << error.what() << '\n';
        return 1;
    }
    std::cout << "timeline_audio: all checks passed\n";
    return 0;
}
