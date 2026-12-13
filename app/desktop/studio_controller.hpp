#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QObject>
#include <QString>
#include <QThread>
#include <QStringList>
#include <QTimer>

#include <atomic>
#include <memory>

#include <functional>
#include <divisi/gateway.hpp>

#include <stop_token>

namespace divisi::desktop {

struct LaunchOptions {
    QString projectPath;
    QString gatewayRuntimeDirectory;
    QString debugSocketPath;
    bool demo{false};
    bool audio{true};
};

/// Qt-facing adapter for the single Session service and the Live observation/transport layer.
/// Project JSON is a read-only projection; all mutations are service commands.
class StudioController final : public QObject {
    Q_OBJECT
    Q_PROPERTY(QString projectName READ projectName NOTIFY projectChanged)
    Q_PROPERTY(QString projectPath READ projectPath NOTIFY projectPathChanged)
    Q_PROPERTY(QString statusText READ statusText NOTIFY statusChanged)
    Q_PROPERTY(QString errorText READ errorText NOTIFY errorChanged)
    Q_PROPERTY(bool loading READ loading NOTIFY loadingChanged)
    Q_PROPERTY(bool dirty READ dirty NOTIFY dirtyChanged)
    Q_PROPERTY(QString branchName READ branchName NOTIFY revisionChanged)
    Q_PROPERTY(QString revisionId READ revisionId NOTIFY revisionChanged)
    Q_PROPERTY(QJsonObject project READ project NOTIFY projectChanged)
    Q_PROPERTY(QString selectedTrackId READ selectedTrackId NOTIFY selectionChanged)
    Q_PROPERTY(QString selectedClipId READ selectedClipId NOTIFY selectionChanged)
    Q_PROPERTY(bool playing READ playing NOTIFY transportChanged)
    Q_PROPERTY(double playheadQuarterNotes READ playheadQuarterNotes NOTIFY transportChanged)
    Q_PROPERTY(bool loopEnabled READ loopEnabled NOTIFY loopChanged)
    Q_PROPERTY(double loopStartQuarterNotes READ loopStartQuarterNotes NOTIFY loopChanged)
    Q_PROPERTY(double loopEndQuarterNotes READ loopEndQuarterNotes NOTIFY loopChanged)
    Q_PROPERTY(double masterPeakLeft READ masterPeakLeft NOTIFY metersChanged)
    Q_PROPERTY(double masterPeakRight READ masterPeakRight NOTIFY metersChanged)
    Q_PROPERTY(QJsonObject trackPeaks READ trackPeaks NOTIFY metersChanged)
    Q_PROPERTY(QJsonObject parameterReadouts READ parameterReadouts NOTIFY parameterReadoutsChanged)
    Q_PROPERTY(QJsonObject deviceCatalog READ deviceCatalog CONSTANT)
    Q_PROPERTY(bool canUndo READ canUndo NOTIFY historyChanged)
    Q_PROPERTY(bool canRedo READ canRedo NOTIFY historyChanged)
    Q_PROPERTY(QJsonArray history READ history NOTIFY historyChanged)
    Q_PROPERTY(QJsonArray branches READ branches NOTIFY historyChanged)
    Q_PROPERTY(QJsonObject capabilities READ capabilities NOTIFY capabilitiesChanged)
    Q_PROPERTY(double viewportStartQuarterNotes READ viewportStartQuarterNotes NOTIFY viewportChanged)
    Q_PROPERTY(double viewportQuarterNotesPerPixel READ viewportQuarterNotesPerPixel NOTIFY viewportChanged)
    Q_PROPERTY(double viewportVerticalOffset READ viewportVerticalOffset NOTIFY viewportChanged)

public:
    explicit StudioController(LaunchOptions options, QObject* parent = nullptr);
    ~StudioController() override;

    [[nodiscard]] QString projectName() const;
    [[nodiscard]] QString projectPath() const;
    [[nodiscard]] QString statusText() const;
    [[nodiscard]] QString errorText() const;
    [[nodiscard]] bool loading() const;
    [[nodiscard]] bool dirty() const;
    [[nodiscard]] QString branchName() const;
    [[nodiscard]] QString revisionId() const;
    [[nodiscard]] QJsonObject project() const;
    [[nodiscard]] QString selectedTrackId() const;
    [[nodiscard]] QString selectedClipId() const;
    [[nodiscard]] bool playing() const;
    [[nodiscard]] double playheadQuarterNotes() const;
    [[nodiscard]] bool loopEnabled() const;
    [[nodiscard]] double loopStartQuarterNotes() const;
    [[nodiscard]] double loopEndQuarterNotes() const;
    [[nodiscard]] double masterPeakLeft() const;
    [[nodiscard]] double masterPeakRight() const;
    [[nodiscard]] QJsonObject trackPeaks() const;
    [[nodiscard]] QJsonObject parameterReadouts() const;
    [[nodiscard]] QJsonObject deviceCatalog() const;
    [[nodiscard]] bool canUndo() const;
    [[nodiscard]] bool canRedo() const;
    [[nodiscard]] QJsonArray history() const;
    [[nodiscard]] QJsonArray branches() const;
    [[nodiscard]] QJsonObject capabilities() const;
    [[nodiscard]] QJsonObject engineStats() const;
    [[nodiscard]] double viewportStartQuarterNotes() const;
    [[nodiscard]] double viewportQuarterNotesPerPixel() const;
    [[nodiscard]] double viewportVerticalOffset() const;

    Q_INVOKABLE void start();
    Q_INVOKABLE void openProject(const QString& path);
    Q_INVOKABLE void saveProject();
    Q_INVOKABLE void saveProjectAs(const QString& path);
    Q_INVOKABLE void newProject();
    Q_INVOKABLE void loadDemo();
    Q_INVOKABLE void play();
    Q_INVOKABLE void pause();
    Q_INVOKABLE void stop();
    Q_INVOKABLE void seek(double quarterNotes);
    Q_INVOKABLE void setLoop(bool enabled, double startQuarterNotes, double endQuarterNotes);
    Q_INVOKABLE void selectBranch(const QString& name);
    Q_INVOKABLE void selectTrack(const QString& id);
    Q_INVOKABLE void selectClip(const QString& id);
    Q_INVOKABLE void setViewport(double startQuarterNotes,
                                 double quarterNotesPerPixel,
                                 double verticalOffset);
    Q_INVOKABLE void serviceRequest(const QString& method, const QJsonObject& params);
    Q_INVOKABLE void setTimelineSelection(const QString& kind,
                                          const QString& clipId,
                                          const QStringList& ids);
    Q_INVOKABLE void deleteTimelineSelection(const QString& kind,
                                              const QString& clipId,
                                              const QStringList& ids);
    Q_INVOKABLE void duplicateTimelineSelection(const QString& kind,
                                                 const QString& clipId,
                                                 const QStringList& ids);
    Q_INVOKABLE void dispatchOperation(const QString& operation, const QJsonObject& arguments);
    Q_INVOKABLE void beginEditGesture(const QString& kind,
                                      const QJsonObject& target,
                                      const QJsonObject& initial);
    Q_INVOKABLE void updateEditGesture(const QJsonObject& values);
    Q_INVOKABLE void endEditGesture();
    Q_INVOKABLE void cancelEditGesture();
    Q_INVOKABLE void beginParameterGesture(const QString& deviceId,
                                            const QString& parameterKey,
                                            double initialValue);
    Q_INVOKABLE void previewParameterGesture(double physicalValue);
    Q_INVOKABLE void endParameterGesture();
    Q_INVOKABLE void cancelParameterGesture();
    Q_INVOKABLE void deleteSelection();
    Q_INVOKABLE void duplicateSelection();
    Q_INVOKABLE void editClip(const QString& clipId, const QString& scope);
    Q_INVOKABLE void undo();
    Q_INVOKABLE void redo();
    void dispatchGatewayRequest(nlohmann::json request,
                                divisi::ClientContext client,
                                std::stop_token stopToken,
                                divisi::GatewayCompletion completion);
    void reportHostError(const QString& message);

signals:
    void projectChanged();
    void projectPathChanged();
    void statusChanged();
    void errorChanged();
    void loadingChanged();
    void dirtyChanged();
    void revisionChanged();
    void selectionChanged();
    void transportChanged();
    void loopChanged();
    void metersChanged();
    void parameterReadoutsChanged();
    void historyChanged();
    void capabilitiesChanged();
    void viewportChanged();
    void operationFinished(bool ok, const QString& error);
    void serviceResult(const QString& method, const QJsonObject& result);
    void serviceError(const QString& method, const QString& error);

private:
    struct State;
    struct Worker;
    void setStatus(QString text);
    void setError(QString text);
    void applyState(State state);
    void invokeWorker(std::function<void(Worker&)> task);

    LaunchOptions options_;
    QThread workerThread_;
    Worker* worker_{};
    QTimer livePollTimer_;
    std::atomic_bool livePollPending_{false};
    QString projectName_;
    QString projectPath_;
    QString statusText_;
    QString errorText_;
    QString branchName_;
    QString revisionId_;
    QJsonObject project_;
    QString selectedTrackId_;
    QString selectedClipId_;
    bool loading_{true};
    bool dirty_{false};
    bool playing_{false};
    double playheadQuarterNotes_{0.0};
    bool loopEnabled_{false};
    double loopStartQuarterNotes_{0.0};
    double loopEndQuarterNotes_{0.0};
    double masterPeakLeft_{0.0};
    double masterPeakRight_{0.0};
    QJsonObject trackPeaks_;
    QJsonObject parameterReadouts_;
    QJsonObject deviceCatalog_;
    bool canUndo_{false};
    bool canRedo_{false};
    QJsonArray history_;
    QJsonArray branches_;
    QJsonObject capabilities_;
    std::atomic<std::shared_ptr<const QJsonObject>> engineStatsSnapshot_{
        std::make_shared<const QJsonObject>()};
    double viewportStartQuarterNotes_{0.0};
    double viewportQuarterNotesPerPixel_{0.1};
    double viewportVerticalOffset_{0.0};
};

} // namespace divisi::desktop
