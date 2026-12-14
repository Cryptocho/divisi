#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QQuickItem>
#include <QStringList>
#include <QVariantList>

#include <memory>

namespace divisi::desktop {

/// Shared, batched scene-graph timeline interaction surface.
/// The supplied project is a read-only StudioController JSON projection.
class TimelineCanvas : public QQuickItem {
    Q_OBJECT
    Q_PROPERTY(QJsonObject project READ project WRITE setProject NOTIFY projectChanged)
    Q_PROPERTY(QJsonObject waveformPeaks READ waveformPeaks WRITE setWaveformPeaks NOTIFY waveformPeaksChanged)
    Q_PROPERTY(QJsonObject stagedMergePreview READ stagedMergePreview WRITE setStagedMergePreview NOTIFY stagedMergePreviewChanged)
    Q_PROPERTY(double pixelsPerQuarter READ pixelsPerQuarter WRITE setPixelsPerQuarter NOTIFY viewportChanged)
    Q_PROPERTY(double visibleStartQuarterNotes READ visibleStartQuarterNotes WRITE setVisibleStartQuarterNotes NOTIFY viewportChanged)
    Q_PROPERTY(double playheadQuarterNotes READ playheadQuarterNotes WRITE setPlayheadQuarterNotes NOTIFY playheadQuarterNotesChanged)
    Q_PROPERTY(double loopStartQuarterNotes READ loopStartQuarterNotes WRITE setLoopStartQuarterNotes NOTIFY loopChanged)
    Q_PROPERTY(double loopEndQuarterNotes READ loopEndQuarterNotes WRITE setLoopEndQuarterNotes NOTIFY loopChanged)
    Q_PROPERTY(bool loopEnabled READ loopEnabled WRITE setLoopEnabled NOTIFY loopChanged)
    Q_PROPERTY(double selectionStartQuarterNotes READ selectionStartQuarterNotes WRITE setSelectionStartQuarterNotes NOTIFY selectionChanged)
    Q_PROPERTY(double selectionEndQuarterNotes READ selectionEndQuarterNotes WRITE setSelectionEndQuarterNotes NOTIFY selectionChanged)
    Q_PROPERTY(QStringList selectedIds READ selectedIds WRITE setSelectedIds NOTIFY selectedIdsChanged)
    Q_PROPERTY(QString toolMode READ toolMode WRITE setToolMode NOTIFY toolModeChanged)
    Q_PROPERTY(double snapQuarterNotes READ snapQuarterNotes WRITE setSnapQuarterNotes NOTIFY snapQuarterNotesChanged)
    Q_PROPERTY(bool independentCopy READ independentCopy WRITE setIndependentCopy NOTIFY independentCopyChanged)
    Q_PROPERTY(double textScale READ textScale WRITE setTextScale NOTIFY appearanceChanged)
    Q_PROPERTY(double densityScale READ densityScale WRITE setDensityScale NOTIFY appearanceChanged)

public:
    struct Private;
    explicit TimelineCanvas(QQuickItem* parent = nullptr);
    ~TimelineCanvas() override;

    [[nodiscard]] QJsonObject project() const;
    void setProject(const QJsonObject& project);
    [[nodiscard]] QJsonObject waveformPeaks() const;
    void setWaveformPeaks(const QJsonObject& peaks);
    [[nodiscard]] QJsonObject stagedMergePreview() const;
    void setStagedMergePreview(const QJsonObject& preview);
    [[nodiscard]] double pixelsPerQuarter() const noexcept;
    void setPixelsPerQuarter(double value);
    [[nodiscard]] double visibleStartQuarterNotes() const noexcept;
    void setVisibleStartQuarterNotes(double value);
    [[nodiscard]] double playheadQuarterNotes() const noexcept;
    void setPlayheadQuarterNotes(double value);
    [[nodiscard]] double loopStartQuarterNotes() const noexcept;
    void setLoopStartQuarterNotes(double value);
    [[nodiscard]] double loopEndQuarterNotes() const noexcept;
    void setLoopEndQuarterNotes(double value);
    [[nodiscard]] bool loopEnabled() const noexcept;
    void setLoopEnabled(bool value);
    [[nodiscard]] double selectionStartQuarterNotes() const noexcept;
    void setSelectionStartQuarterNotes(double value);
    [[nodiscard]] double selectionEndQuarterNotes() const noexcept;
    void setSelectionEndQuarterNotes(double value);
    [[nodiscard]] QStringList selectedIds() const;
    void setSelectedIds(const QStringList& ids);
    [[nodiscard]] QString toolMode() const;
    void setToolMode(const QString& mode);
    [[nodiscard]] double snapQuarterNotes() const noexcept;
    void setSnapQuarterNotes(double value);
    [[nodiscard]] bool independentCopy() const noexcept;
    void setIndependentCopy(bool value);
    [[nodiscard]] double textScale() const noexcept;
    void setTextScale(double value);
    [[nodiscard]] double densityScale() const noexcept;
    void setDensityScale(double value);

    Q_INVOKABLE void zoom(double factor);
    Q_INVOKABLE void zoomAt(double factor, double localX);
    Q_INVOKABLE void deleteSelection();
    Q_INVOKABLE void duplicateSelection();
    Q_INVOKABLE void cancelGesture();

signals:
    void projectChanged();
    void waveformPeaksChanged();
    void stagedMergePreviewChanged();
    void viewportChanged();
    void playheadQuarterNotesChanged();
    void loopChanged();
    void selectionChanged();
    void selectedIdsChanged();
    void toolModeChanged();
    void snapQuarterNotesChanged();
    void independentCopyChanged();
    void appearanceChanged();
    void editRequested(const QString& operation, const QJsonObject& arguments);
    void editBatchRequested(const QJsonArray& operations, const QString& label);
    void gestureBegan(const QString& kind, const QJsonObject& target, const QJsonObject& initial);
    void gestureUpdated(const QJsonObject& values);
    void gestureFinished(bool commit);
    void selectionIntent(const QStringList& ids);
    void deleteSelectionRequested();
    void duplicateSelectionRequested();
    void playheadSeekRequested(double quarterNotes);
    void loopRangeRequested(bool enabled, double startQuarterNotes, double endQuarterNotes);
    void viewportIntent(double startQuarterNotes, double quarterNotesPerPixel, double verticalOffset);
    void openClipRequested(const QString& clipId, const QString& scope);

protected:
    std::unique_ptr<Private> d;
    QSGNode* updatePaintNode(QSGNode* oldNode, UpdatePaintNodeData* data) override;
    void geometryChange(const QRectF& newGeometry, const QRectF& oldGeometry) override;
    void itemChange(ItemChange change, const ItemChangeData& data) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    void mouseDoubleClickEvent(QMouseEvent* event) override;
    void wheelEvent(QWheelEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;
    [[nodiscard]] double snapped(double quarterNotes) const noexcept;
    void updateSelection(const QStringList& ids);
    void startGesture(const QString& kind, const QJsonObject& target, const QJsonObject& initial);
    void updateGesture(const QJsonObject& values);
    void finishGesture(bool commit);
    void setViewport(double start, double pixelsPerQuarter);
    virtual bool mousePressAt(const QPointF& point, Qt::MouseButton button,
                              Qt::KeyboardModifiers modifiers);
    virtual bool mouseMoveAt(const QPointF& point, Qt::MouseButtons buttons,
                             Qt::KeyboardModifiers modifiers);
    virtual bool mouseReleaseAt(const QPointF& point, Qt::MouseButton button,
                                Qt::KeyboardModifiers modifiers);
    virtual bool mouseDoubleClickAt(const QPointF& point, Qt::MouseButton button,
                                    Qt::KeyboardModifiers modifiers);
    virtual bool keyPressForCanvas(QKeyEvent* event);
    virtual void invalidateProjectCache();
};

class ArrangementCanvas : public TimelineCanvas {
    Q_OBJECT
    Q_PROPERTY(double rowHeight READ rowHeight WRITE setRowHeight NOTIFY layoutChanged)
    Q_PROPERTY(double headerHeight READ headerHeight WRITE setHeaderHeight NOTIFY layoutChanged)
    Q_PROPERTY(double scrollY READ scrollY WRITE setScrollY NOTIFY layoutChanged)
    Q_PROPERTY(QVariantList trackColors READ trackColors WRITE setTrackColors NOTIFY layoutChanged)
public:
    explicit ArrangementCanvas(QQuickItem* parent = nullptr);
    [[nodiscard]] double rowHeight() const noexcept;
    void setRowHeight(double value);
    [[nodiscard]] double headerHeight() const noexcept;
    void setHeaderHeight(double value);
    [[nodiscard]] double scrollY() const noexcept;
    void setScrollY(double value);
    [[nodiscard]] QVariantList trackColors() const;
    void setTrackColors(const QVariantList& colors);
    Q_INVOKABLE void openSelectedClip();
    Q_INVOKABLE bool splitSelectedAudioAtPlayhead();
signals:
    void layoutChanged();
protected:
    bool mousePressAt(const QPointF& point, Qt::MouseButton button,
                      Qt::KeyboardModifiers modifiers) override;
    bool mouseMoveAt(const QPointF& point, Qt::MouseButtons buttons,
                     Qt::KeyboardModifiers modifiers) override;
    bool mouseReleaseAt(const QPointF& point, Qt::MouseButton button,
                        Qt::KeyboardModifiers modifiers) override;
    bool mouseDoubleClickAt(const QPointF& point, Qt::MouseButton button,
                            Qt::KeyboardModifiers modifiers) override;
    bool keyPressForCanvas(QKeyEvent* event) override;
    void invalidateProjectCache() override;
};

class PianoRollCanvas : public TimelineCanvas {
    Q_OBJECT
    Q_PROPERTY(QString clipId READ clipId WRITE setClipId NOTIFY clipIdChanged)
    Q_PROPERTY(double keyboardWidth READ keyboardWidth WRITE setKeyboardWidth NOTIFY layoutChanged)
    Q_PROPERTY(double rulerHeight READ rulerHeight WRITE setRulerHeight NOTIFY layoutChanged)
    Q_PROPERTY(double velocityLaneHeight READ velocityLaneHeight WRITE setVelocityLaneHeight NOTIFY layoutChanged)
    Q_PROPERTY(double noteHeight READ noteHeight WRITE setNoteHeight NOTIFY layoutChanged)
    Q_PROPERTY(int topPitch READ topPitch WRITE setTopPitch NOTIFY layoutChanged)
    Q_PROPERTY(QString ghostTrackId READ ghostTrackId WRITE setGhostTrackId NOTIFY ghostTrackIdChanged)
    Q_PROPERTY(int rootPitchClass READ rootPitchClass WRITE setRootPitchClass NOTIFY rootPitchClassChanged)
public:
    explicit PianoRollCanvas(QQuickItem* parent = nullptr);
    [[nodiscard]] QString clipId() const;
    void setClipId(const QString& id);
    [[nodiscard]] double keyboardWidth() const noexcept;
    void setKeyboardWidth(double value);
    [[nodiscard]] double rulerHeight() const noexcept;
    void setRulerHeight(double value);
    [[nodiscard]] double velocityLaneHeight() const noexcept;
    void setVelocityLaneHeight(double value);
    [[nodiscard]] double noteHeight() const noexcept;
    void setNoteHeight(double value);
    [[nodiscard]] int topPitch() const noexcept;
    void setTopPitch(int pitch);
    [[nodiscard]] QString ghostTrackId() const;
    void setGhostTrackId(const QString& trackId);
    [[nodiscard]] int rootPitchClass() const noexcept;
    void setRootPitchClass(int pitchClass);
    Q_INVOKABLE void openClip(const QString& scope);
signals:
    void clipIdChanged();
    void layoutChanged();
    void ghostTrackIdChanged();
    void rootPitchClassChanged();
protected:
    bool mousePressAt(const QPointF& point, Qt::MouseButton button,
                      Qt::KeyboardModifiers modifiers) override;
    bool mouseMoveAt(const QPointF& point, Qt::MouseButtons buttons,
                     Qt::KeyboardModifiers modifiers) override;
    bool mouseReleaseAt(const QPointF& point, Qt::MouseButton button,
                        Qt::KeyboardModifiers modifiers) override;
    bool mouseDoubleClickAt(const QPointF& point, Qt::MouseButton button,
                            Qt::KeyboardModifiers modifiers) override;
    bool keyPressForCanvas(QKeyEvent* event) override;
    void invalidateProjectCache() override;
};

} // namespace divisi::desktop
