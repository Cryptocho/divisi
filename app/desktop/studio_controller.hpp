#pragma once
#include "trial_workspace.hpp"

#include <QJsonArray>
#include <QJsonObject>
#include <QImage>
#include <QObject>
#include <QString>
#include <QThread>
#include <QStringList>
#include <QTimer>
#include <QThreadPool>

#include <atomic>
#include <memory>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

#include <functional>
#include <divisi/gateway.hpp>

#include <stop_token>

namespace divisi::desktop {
class ProjectMusicTime;

class AccessController;
class ReviewController;
class StudioReview;
class StudioTrials;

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
    Q_PROPERTY(QJsonObject externalRecoveryStatus READ externalRecoveryStatus NOTIFY projectChanged)
    Q_PROPERTY(bool readOnlyRecovery READ readOnlyRecovery NOTIFY projectChanged)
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
    Q_PROPERTY(bool automationWriteArmed READ automationWriteArmed NOTIFY automationWriteChanged)
    Q_PROPERTY(QString automationWriteTarget READ automationWriteTarget NOTIFY automationWriteChanged)
    Q_PROPERTY(QJsonObject deviceCatalog READ deviceCatalog CONSTANT)
    Q_PROPERTY(QJsonObject modularNodeCatalog READ modularNodeCatalog CONSTANT)
    Q_PROPERTY(QJsonObject modulationSourceCatalog READ modulationSourceCatalog CONSTANT)
    Q_PROPERTY(QJsonArray synthModulationSourceCatalog READ synthModulationSourceCatalog CONSTANT)
    Q_PROPERTY(QObject* delivery READ delivery CONSTANT)
    Q_PROPERTY(QObject* trialWorkspace READ trialWorkspace CONSTANT)
    Q_PROPERTY(QObject* musicTime READ musicTime NOTIFY projectChanged)
    Q_PROPERTY(bool canUndo READ canUndo NOTIFY historyChanged)
    Q_PROPERTY(bool canRedo READ canRedo NOTIFY historyChanged)
    Q_PROPERTY(QJsonArray history READ history NOTIFY historyChanged)
    Q_PROPERTY(QJsonArray branches READ branches NOTIFY historyChanged)
    Q_PROPERTY(QJsonObject capabilities READ capabilities NOTIFY capabilitiesChanged)
    Q_PROPERTY(QJsonArray midiTakes READ midiTakes NOTIFY midiTakesChanged)
    Q_PROPERTY(QJsonObject audioRecording READ audioRecording NOTIFY audioRecordingChanged)
    Q_PROPERTY(QJsonObject audioBake READ audioBake NOTIFY audioBakeChanged)
    Q_PROPERTY(QJsonObject trackFreeze READ trackFreeze NOTIFY trackFreezeChanged)
    Q_PROPERTY(QJsonObject liveGraphStatus READ liveGraphStatus NOTIFY liveGraphStatusChanged)
    Q_PROPERTY(QJsonArray assetStatuses READ assetStatuses NOTIFY assetStatusesChanged)
    Q_PROPERTY(QJsonArray midiInputDevices READ midiInputDevices NOTIFY midiDevicesChanged)
    Q_PROPERTY(QString midiInputDeviceId READ midiInputDeviceId NOTIFY midiDevicesChanged)
    Q_PROPERTY(QString midiInputDeviceName READ midiInputDeviceName NOTIFY midiDevicesChanged)
    Q_PROPERTY(QString midiInputError READ midiInputError NOTIFY midiDevicesChanged)
    Q_PROPERTY(QJsonArray audioOutputDevices READ audioOutputDevices NOTIFY audioDevicesChanged)
    Q_PROPERTY(QString audioOutputDeviceId READ audioOutputDeviceId NOTIFY audioDevicesChanged)
    Q_PROPERTY(QString audioOutputError READ audioOutputError NOTIFY audioDevicesChanged)
    Q_PROPERTY(QString armedMidiTrackId READ armedMidiTrackId NOTIFY midiStateChanged)
    Q_PROPERTY(bool midiMonitorEnabled READ midiMonitorEnabled NOTIFY midiStateChanged)
    Q_PROPERTY(bool metronomeEnabled READ metronomeEnabled NOTIFY midiStateChanged)
    Q_PROPERTY(double viewportStartQuarterNotes READ viewportStartQuarterNotes NOTIFY viewportChanged)
    Q_PROPERTY(double viewportQuarterNotesPerPixel READ viewportQuarterNotesPerPixel NOTIFY viewportChanged)
    Q_PROPERTY(double viewportVerticalOffset READ viewportVerticalOffset NOTIFY viewportChanged)

    Q_PROPERTY(QObject* review READ review CONSTANT)
    Q_PROPERTY(QObject* access READ access CONSTANT)
    Q_PROPERTY(quint64 projectEpoch READ projectEpoch NOTIFY projectEpochChanged)
    Q_PROPERTY(QJsonObject stagedMerge READ stagedMerge NOTIFY stagedMergeChanged)
    Q_PROPERTY(bool stagedMergeBusy READ stagedMergeBusy NOTIFY stagedMergeChanged)
    Q_PROPERTY(QString stagedMergeError READ stagedMergeError NOTIFY stagedMergeChanged)
    Q_PROPERTY(QJsonObject stagedMergePreview READ stagedMergePreview NOTIFY stagedMergePreviewChanged)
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
    [[nodiscard]] QJsonObject externalRecoveryStatus() const { return externalRecoveryStatus_; }
    [[nodiscard]] bool readOnlyRecovery() const noexcept { return readOnlyRecovery_; }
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
    [[nodiscard]] QJsonObject modularNodeCatalog() const;
    [[nodiscard]] QJsonObject modulationSourceCatalog() const;
    [[nodiscard]] QJsonArray synthModulationSourceCatalog() const;
    [[nodiscard]] bool automationWriteArmed() const;
    [[nodiscard]] QString automationWriteTarget() const;

    [[nodiscard]] QObject* delivery() const;
    [[nodiscard]] QObject* trialWorkspace() const;
    [[nodiscard]] bool canUndo() const;
    [[nodiscard]] bool canRedo() const;
    [[nodiscard]] QJsonArray history() const;
    [[nodiscard]] QJsonArray branches() const;
    [[nodiscard]] QJsonObject capabilities() const;
    [[nodiscard]] QJsonArray midiTakes() const;
    [[nodiscard]] QJsonArray assetStatuses() const;
    [[nodiscard]] QJsonObject audioRecording() const;
    [[nodiscard]] QJsonObject audioBake() const;
    [[nodiscard]] QJsonObject trackFreeze() const;
    [[nodiscard]] QJsonObject liveGraphStatus() const;
    [[nodiscard]] QJsonArray midiInputDevices() const;
    [[nodiscard]] QString midiInputDeviceId() const;
    [[nodiscard]] QString midiInputDeviceName() const;
    [[nodiscard]] QString midiInputError() const;
    [[nodiscard]] QJsonArray audioOutputDevices() const;
    [[nodiscard]] QString audioOutputDeviceId() const;
    [[nodiscard]] QString audioOutputError() const;
    [[nodiscard]] QString armedMidiTrackId() const;
    [[nodiscard]] bool midiMonitorEnabled() const;
    [[nodiscard]] bool metronomeEnabled() const;
    [[nodiscard]] QJsonObject engineStats() const;
    [[nodiscard]] double viewportStartQuarterNotes() const;
    [[nodiscard]] double viewportQuarterNotesPerPixel() const;
    [[nodiscard]] double viewportVerticalOffset() const;
    [[nodiscard]] QObject* review() const;
    [[nodiscard]] QObject* musicTime() const;
    [[nodiscard]] QObject* access() const;
    [[nodiscard]] quint64 projectEpoch() const noexcept {
        return projectEpoch_.load(std::memory_order_acquire);
    }
    [[nodiscard]] QJsonObject stagedMerge() const { return stagedMerge_; }
    [[nodiscard]] QJsonObject stagedMergePreview() const { return stagedMergePreview_; }
    [[nodiscard]] bool stagedMergeBusy() const noexcept { return stagedMergeBusy_; }
    [[nodiscard]] QString stagedMergeError() const { return stagedMergeError_; }
    void requestReviewImage(const QString& jobId, const QString& artifactId,
                            std::function<void(QImage, QString)> completion);

    Q_INVOKABLE void start();
    Q_INVOKABLE void openProject(const QString& path);
    Q_INVOKABLE void saveProject();
    Q_INVOKABLE void saveProjectAs(const QString& path);
    Q_INVOKABLE void saveProjectAs(const QString& path, bool confirmed);
    Q_INVOKABLE void newProject();
    Q_INVOKABLE void loadDemo();
    Q_INVOKABLE void refreshAssetStatuses();
    Q_INVOKABLE void importAudioClip(const QString& sourcePath,
                                     const QString& branch,
                                     const QString& expectedHead,
                                     const QString& trackId,
                                     double startQuarterNotes,
                                     quint64 sourceStartFrame,
                                     quint64 sourceEndFrame);
    Q_INVOKABLE void importAudioClip(const QString& sourcePath,
                                     const QString& branch,
                                     const QString& expectedHead,
                                     const QString& trackId,
                                     double startQuarterNotes,
                                     quint64 sourceStartFrame,
                                     quint64 sourceEndFrame,
                                     bool referenceTrack);
    Q_INVOKABLE void importSamplerPad(const QString& sourcePath,
                                      const QString& branch,
                                      const QString& expectedHead,
                                      const QString& deviceId,
                                      const QString& trackId,
                                      const QString& deviceKind,
                                      int key,
                                      int rootKey,
                                      quint64 sourceStartFrame,
                                      quint64 sourceEndFrame,
                                      double gain,
                                      const QString& chokeGroup,
                                      const QString& label);
    Q_INVOKABLE void importWavetableAsset(const QString& sourcePath,
                                          const QString& branch,
                                          const QString& expectedHead,
                                          const QString& deviceId);
    Q_INVOKABLE void importWavetableAsset(const QString& sourcePath,
                                          const QString& branch,
                                          const QString& expectedHead,
                                          const QString& deviceId,
                                          int assetIndex);
    Q_INVOKABLE void instantiateBuiltInKit(const QString& kitId,
                                           const QString& branch,
                                           const QString& expectedHead);
    Q_INVOKABLE void instantiateBuiltInKit(const QString& kitId,
                                           const QString& branch,
                                           const QString& expectedHead,
                                           const QString& trackId);
    Q_INVOKABLE void instantiateBuiltInKit(const QString& kitId,
                                           const QString& branch,
                                           const QString& expectedHead,
                                           const QString& trackId,
                                           quint64 seed);
    Q_INVOKABLE void relinkAssetSource(const QString& assetId,
                                       const QString& sourcePath,
                                       const QString& expectedSha256,
                                       const QString& branch,
                                       const QString& expectedHead);
    Q_INVOKABLE void replaceAsset(const QString& assetId,
                                  const QString& sourcePath,
                                  bool confirmed,
                                  const QString& branch,
                                  const QString& expectedHead);
    Q_INVOKABLE QString newEntityId(const QString& prefix) const;
    Q_INVOKABLE void startMidiTake(const QString& trackId);
    Q_INVOKABLE void stopMidiTake();
    Q_INVOKABLE void acceptTake(const QString& takeId);
    Q_INVOKABLE void retryTake(const QString& takeId);
    Q_INVOKABLE void discardTake(const QString& takeId);
    Q_INVOKABLE void refreshMidiInputDevices();
    Q_INVOKABLE void selectMidiInputDevice(const QString& sourceId, int sourceSlot);
    Q_INVOKABLE void refreshAudioOutputDevices();
    Q_INVOKABLE void selectAudioOutputDevice(const QString& deviceId);
    Q_INVOKABLE void audioRecordingAction(const QString& action, const QJsonObject& options);
    Q_INVOKABLE void audioBakeAction(const QString& action, const QJsonObject& options);
    Q_INVOKABLE void trackFreezeAction(const QString& action, const QJsonObject& options);
    Q_INVOKABLE void armMidiTake(const QString& trackId);
    Q_INVOKABLE void beginMidiTake();
    Q_INVOKABLE void endMidiTake();
    Q_INVOKABLE void auditionMidiNote(const QString& trackId, int pitch, int velocity, bool pressed);
    Q_INVOKABLE void keyboardMidiNote(int pitch, int velocity, bool pressed);
    Q_INVOKABLE void releaseKeyboardMidiNotes();
    Q_INVOKABLE void setMidiMonitorEnabled(bool enabled);
    Q_INVOKABLE void setMetronomeEnabled(bool enabled);
    Q_INVOKABLE void requestWaveformPeaks(const QString& sourceId,
                                          const QString& requestId);
    Q_INVOKABLE void requestWaveformPeaks(const QString& sourceId,
                                          const QString& requestId,
                                          int bins);
    Q_INVOKABLE void requestAssetWaveformPeaks(const QString& assetId,
                                               const QString& requestId,
                                               quint64 startFrame,
                                               quint64 endFrame);
    Q_INVOKABLE void requestAssetWaveformPeaks(const QString& assetId,
                                               const QString& requestId,
                                               quint64 startFrame,
                                               quint64 endFrame,
                                               int bins);
    Q_INVOKABLE void dispatchBatch(const QJsonArray& operations,
                                   const QString& label,
                                   const QString& expectedHead,
                                   const QString& branch);
    Q_INVOKABLE QString dispatchBatchWithId(const QJsonArray& operations,
                                            const QString& label,
                                            const QString& expectedHead,
                                            const QString& branch);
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
    Q_INVOKABLE void previewStagedMerge(const QString& targetBranch,
                                        const QString& expectedHead,
                                        const QJsonArray& sources);
    Q_INVOKABLE void commitStagedMerge(const QString& transactionId,
                                       const QString& expectedHead);
    Q_INVOKABLE void discardStagedMerge(const QString& transactionId);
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
    Q_INVOKABLE void setAutomationWriteArmed(bool armed, const QString& target);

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
    void dispatchGatewayRequest(nlohmann::json request,
                                divisi::ClientContext client,
                                quint64 expectedEpoch,
                                std::stop_token stopToken,
                                divisi::GatewayCompletion completion);
    void reportHostError(const QString& message);

signals:
    void projectChanged();
    void projectAboutToBeReplaced(quint64 nextEpoch);
    void projectEpochChanged();
    void projectReplaced(quint64 newEpoch, const QString& projectId);
    void stagedMergeChanged();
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
    void automationWriteChanged();

    void historyChanged();
    void capabilitiesChanged();
    void viewportChanged();
    void midiTakesChanged();
    void midiDevicesChanged();
    void audioDevicesChanged();
    void midiStateChanged();
    void assetStatusesChanged();
    void waveformPeaksReady(const QString& sourceId, const QString& requestId,
                            const QJsonArray& peaks, qint64 firstFrame,
                            qint64 frameCount, int sourceSampleRate,
                            qint64 sourceFrameCount);
    void waveformPeaksFailed(const QString& sourceId, const QString& requestId,
                             const QString& error);
    void audioRecordingChanged();
    void audioBakeChanged();
    void trackFreezeChanged();
    void liveGraphStatusChanged();
    void operationFinished(bool ok, const QString& error);
    void operationFinishedFor(const QString& requestId, bool ok, const QString& error);
    void serviceResult(const QString& method, const QJsonObject& result);
    void stagedMergePreviewChanged();
    void serviceError(const QString& method, const QString& error);

private:
    friend class StudioTrials;
    friend class StudioReview;

    struct State;
    struct Worker;
    struct ReplacementHandshake;
    struct WaveformCache;
    void setStatus(QString text);
    void setError(QString text);
    [[nodiscard]] bool rejectReadOnlyRecoveryEdit(const QString& serviceMethod = {});
    void applyState(State state);
    void invokeWorker(std::function<void(Worker&)> task);
    [[nodiscard]] std::optional<std::vector<std::pair<QString, bool>>> prepareProjectReplacement(
        quint64 nextEpoch, bool notifyReview);
    void cancelPendingProjectReplacementWaiters() noexcept;
    void applyStagedMergeState(QJsonObject stage, bool busy, QString error);
    void applyStagedMergePreview(QJsonObject preview);
    void publishTrustedPreviews(const QJsonArray& previews);

    LaunchOptions options_;
    QThread workerThread_;
    Worker* worker_{};
    ReviewController* review_{};
    AccessController* access_{};
    ProjectMusicTime* musicTime_{};
    std::atomic<quint64> projectEpoch_{1};
    std::atomic_bool reviewBlind_{false};
    std::atomic_bool shuttingDown_{false};
    std::mutex replacementWaitersMutex_;
    std::vector<std::weak_ptr<ReplacementHandshake>> replacementWaiters_;
    divisi::GatewayCapabilities accessCapabilities_{false, false, true, false, false};
    bool accessCapabilitiesInitialized_{};
    bool accessObservationsAvailable_{};
    bool accessMediaChunkAvailable_{};
    bool accessTapAvailable_{};
    bool accessCompareAvailable_{};
    quint64 appliedProjectEpoch_{};
    QJsonObject stagedMerge_;
    QJsonObject stagedMergePreview_;
    QString stagedMergeError_;
    bool stagedMergeBusy_{};
    QTimer livePollTimer_;
    std::atomic_bool livePollPending_{false};
    QString projectName_;
    QString projectPath_;
    QString statusText_;
    QString errorText_;
    QString branchName_;
    QString revisionId_;
    QJsonObject project_;
    QJsonObject externalRecoveryStatus_;
    bool readOnlyRecovery_{};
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
    bool automationWriteArmed_{false};
    QString automationWriteTarget_;
    QJsonObject trackPeaks_;
    QJsonObject parameterReadouts_;
    QJsonObject deviceCatalog_;
    QJsonObject modulationSourceCatalog_;
    QJsonObject modularNodeCatalog_;
    QJsonArray synthModulationSourceCatalog_;
    QObject* delivery_{};
    TrialWorkspace* trialWorkspace_{};
    bool canUndo_{false};
    bool canRedo_{false};
    QJsonArray history_;
    QJsonArray branches_;
    QJsonObject capabilities_;
    QJsonArray midiTakes_;
    QJsonArray assetStatuses_;
    QJsonArray midiInputDevices_;
    QString midiInputDeviceId_;
    QString midiInputDeviceName_;
    QString midiInputError_;
    QJsonArray audioOutputDevices_;
    QJsonObject audioRecording_;
    QJsonObject audioBake_;
    QJsonObject trackFreeze_;
    QJsonObject liveGraphStatus_;
    QString audioOutputDeviceId_;
    QString audioOutputError_;
    QString armedMidiTrackId_;
    bool midiMonitorEnabled_{false};
    bool metronomeEnabled_{false};
    QThreadPool trialPool_;
    std::atomic<std::shared_ptr<const QJsonObject>> engineStatsSnapshot_{
        std::make_shared<const QJsonObject>()};
    double viewportStartQuarterNotes_{0.0};
    double viewportQuarterNotesPerPixel_{0.1};
    double viewportVerticalOffset_{0.0};
    std::shared_ptr<WaveformCache> waveformCache_;
    QThreadPool waveformPool_;
};

} // namespace divisi::desktop
