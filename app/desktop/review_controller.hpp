#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QUrl>

#include <functional>
#include <utility>

namespace divisi::desktop {

class StudioController;

/// Trusted Qt-side review state and identity boundary. Studio's worker remains
/// the only owner of Session, immutable projects, rendered PCM and LiveRuntime.
class ReviewController final : public QObject {
    Q_OBJECT
    Q_PROPERTY(QJsonObject analysis READ analysis NOTIFY analysisChanged)
    Q_PROPERTY(bool analysisBusy READ analysisBusy NOTIFY analysisChanged)
    Q_PROPERTY(double analysisProgress READ analysisProgress NOTIFY analysisChanged)
    Q_PROPERTY(QString analysisError READ analysisError NOTIFY analysisChanged)
    Q_PROPERTY(bool analysisStale READ analysisStale NOTIFY analysisChanged)
    Q_PROPERTY(QJsonObject analysisProvenance READ analysisProvenance NOTIFY analysisChanged)
    Q_PROPERTY(QJsonObject tap READ tap NOTIFY tapChanged)
    Q_PROPERTY(bool tapBusy READ tapBusy NOTIFY tapChanged)
    Q_PROPERTY(QString tapError READ tapError NOTIFY tapChanged)
    Q_PROPERTY(QJsonObject comparison READ comparison NOTIFY comparisonChanged)
    Q_PROPERTY(bool compareBusy READ compareBusy NOTIFY comparisonChanged)
    Q_PROPERTY(double compareProgress READ compareProgress NOTIFY comparisonChanged)
    Q_PROPERTY(QString compareError READ compareError NOTIFY comparisonChanged)
    Q_PROPERTY(bool compareStale READ compareStale NOTIFY comparisonChanged)
    Q_PROPERTY(QJsonObject compareProvenance READ compareProvenance NOTIFY comparisonChanged)
    Q_PROPERTY(QJsonArray previews READ previews NOTIFY previewsChanged)
    Q_PROPERTY(bool blind READ blind NOTIFY blindChanged)
    Q_PROPERTY(bool monitorActive READ monitorActive NOTIFY monitorChanged)
    Q_PROPERTY(bool monitorStartPending READ monitorStartPending NOTIFY monitorChanged)
    Q_PROPERTY(bool monitorPaused READ monitorPaused NOTIFY monitorChanged)
    Q_PROPERTY(int requestedSlot READ requestedSlot NOTIFY monitorChanged)
    Q_PROPERTY(int audibleSlot READ audibleSlot NOTIFY monitorChanged)
    Q_PROPERTY(QString audibleBranchName READ audibleBranchName NOTIFY monitorChanged)
    Q_PROPERTY(QString audibleRevisionId READ audibleRevisionId NOTIFY monitorChanged)
    Q_PROPERTY(bool matchingEnabled READ matchingEnabled NOTIFY monitorChanged)
    Q_PROPERTY(bool repeatEnabled READ repeatEnabled NOTIFY monitorChanged)
    Q_PROPERTY(QString monitorStatus READ monitorStatus NOTIFY monitorChanged)
    Q_PROPERTY(QJsonObject monitorMeasurement READ monitorMeasurement NOTIFY monitorChanged)
    Q_PROPERTY(qulonglong projectEpoch READ projectEpoch NOTIFY projectEpochChanged)

public:
    explicit ReviewController(StudioController* studio);
    ~ReviewController() override = default;
    struct HostCallbacks {
        std::function<void(const QString&, qulonglong, const QJsonObject&)> submitAnalysis;
        std::function<void(const QString&, qulonglong)> cancelAnalysis;
        std::function<void(const QString&, qulonglong, const QJsonObject&)> submitTap;
        std::function<void(const QString&, qulonglong)> cancelTap;
        std::function<void(const QString&, qulonglong, const QJsonObject&)> submitComparison;
        std::function<void(const QString&, qulonglong)> cancelComparison;
        std::function<void(const QString&, const QString&, qulonglong)> auditionAnalysis;
        std::function<void(const QString&, qulonglong)> stopAnalysisAudition;
        std::function<void(const QString&, qulonglong, int, qint64, bool, bool)> startComparisonAudition;
        std::function<void(const QString&, qulonglong, int)> selectComparisonMember;
        std::function<void(const QString&, qulonglong, bool)> setComparisonMatching;
        std::function<void(const QString&, qulonglong, bool)> setComparisonRepeating;
        std::function<void(const QString&, qulonglong)> stopAudition;
        std::function<void(const QString&, qulonglong, bool)> setAuditionPaused;
    };
    /// Installed by Studio in C++ only; intentionally absent from the QML meta-object.
    void setHostCallbacks(HostCallbacks callbacks) { hostCallbacks_ = std::move(callbacks); }

    [[nodiscard]] QJsonObject analysis() const { return analysis_; }
    [[nodiscard]] bool analysisBusy() const noexcept { return analysisBusy_; }
    [[nodiscard]] double analysisProgress() const noexcept { return analysisProgress_; }
    [[nodiscard]] QString analysisError() const {
        if (analysisBusy_ || !analysisError_.isEmpty()) return analysisError_;
        return analysisAuditionError_;
    }
    [[nodiscard]] bool analysisStale() const noexcept { return analysisStale_; }
    [[nodiscard]] QJsonObject analysisProvenance() const { return analysisProvenance_; }
    [[nodiscard]] QJsonObject tap() const { return tap_; }
    [[nodiscard]] bool tapBusy() const noexcept { return tapBusy_; }
    [[nodiscard]] QString tapError() const { return tapError_; }
    [[nodiscard]] QJsonObject comparison() const { return comparison_; }
    [[nodiscard]] bool compareBusy() const noexcept { return compareBusy_; }
    [[nodiscard]] double compareProgress() const noexcept { return compareProgress_; }
    [[nodiscard]] QString compareError() const { return compareError_; }
    [[nodiscard]] bool compareStale() const noexcept { return compareStale_; }
    [[nodiscard]] QJsonObject compareProvenance() const { return compareProvenance_; }
    [[nodiscard]] QJsonArray previews() const { return previews_; }
    [[nodiscard]] bool blind() const noexcept { return blind_; }
    [[nodiscard]] bool monitorActive() const noexcept { return monitorActive_ || monitorStartPending_; }
    [[nodiscard]] bool monitorStartPending() const noexcept { return monitorStartPending_; }
    [[nodiscard]] bool monitorPaused() const noexcept { return monitorPaused_; }
    [[nodiscard]] int requestedSlot() const noexcept { return requestedSlot_; }
    [[nodiscard]] int audibleSlot() const noexcept { return audibleSlot_; }
    [[nodiscard]] QString audibleBranchName() const {
        return blind_ ? QString{} : audibleBranchName_;
    }
    [[nodiscard]] QString audibleRevisionId() const {
        return blind_ ? QString{} : audibleRevisionId_;
    }
    [[nodiscard]] bool matchingEnabled() const noexcept { return matchingEnabled_; }
    [[nodiscard]] bool repeatEnabled() const noexcept { return repeatEnabled_; }
    [[nodiscard]] QString monitorStatus() const { return monitorStatus_; }
    [[nodiscard]] QJsonObject monitorMeasurement() const { return monitorMeasurement_; }
    [[nodiscard]] qulonglong projectEpoch() const noexcept { return projectEpoch_; }

    Q_INVOKABLE QString requestAnalysis(const QJsonObject& request);
    Q_INVOKABLE void cancelAnalysis();
    Q_INVOKABLE QString requestTap(const QJsonObject& request);
    Q_INVOKABLE void cancelTap();
    Q_INVOKABLE QString requestComparison(const QJsonObject& request);
    Q_INVOKABLE QString requestHistoricalComparison(const QJsonObject& options,
        const QString& branch, const QString& beforeRevision, const QString& afterRevision,
        const QString& projectPath, qulonglong displayedEpoch);
    Q_INVOKABLE void cancelComparison();
    Q_INVOKABLE void setBlind(bool enabled);
    Q_INVOKABLE void reveal();
    Q_INVOKABLE void auditionSlot(int neutralSlot);
    Q_INVOKABLE void auditionAnalysis();
    Q_INVOKABLE void inspectRevealedBranch(int neutralSlot);
    Q_INVOKABLE void setMatching(bool enabled);
    Q_INVOKABLE void setRepeating(bool enabled);
    Q_INVOKABLE void stopMonitor();
    Q_INVOKABLE void pauseMonitor(bool paused);
    Q_INVOKABLE void setMonitorVisible(bool visible);
    Q_INVOKABLE QUrl imageUri(const QString& jobId, const QString& artifactId) const;
    Q_INVOKABLE void setReviewRange(qint64 startFrame, qint64 endFrame,
                                    int sampleRate);

public:
    /// Host callbacks are plain C++ methods and must be delivered on this object's GUI thread.
    void deliverAnalysisProgress(const QString& requestId, qulonglong epoch,
                                 double progress, const QString& status);
    void deliverAnalysisResult(const QString& requestId, qulonglong epoch,
                               const QJsonObject& result);
    void deliverTapProgress(const QString& requestId, qulonglong epoch,
                           double progress, const QString& status);
    void deliverTapResult(const QString& requestId, qulonglong epoch,
                         const QJsonObject& result);
    void deliverComparisonProgress(const QString& requestId, qulonglong epoch,
                                   double progress, const QString& status);
    void deliverComparisonResult(const QString& requestId, qulonglong epoch,
                                 const QJsonObject& result);
    void deliverMonitorReport(const QString& groupId, qulonglong epoch,
                              const QJsonObject& report);
    void deliverMonitorPending(const QString& groupId, qulonglong epoch,
                               const QString& kind);
    void deliverAudibleIdentity(const QString& branch, const QString& revision,
                                qulonglong epoch);
    void resetForProject();
    void resetForProject(qulonglong nextEpoch);

    void deliverAnalysisError(const QString& requestId, qulonglong epoch,
                              const QString& error);
    void deliverAnalysisCancelled(const QString& requestId, qulonglong epoch);
    void deliverTapError(const QString& requestId, qulonglong epoch,
                         const QString& error);
    void deliverTapCancelled(const QString& requestId, qulonglong epoch);
    void deliverComparisonError(const QString& requestId, qulonglong epoch,
                                const QString& error);
    void deliverComparisonCancelled(const QString& requestId, qulonglong epoch);
    void setTrustedPreviews(const QJsonArray& previews);
    void deliverMonitorError(const QString& groupId, qulonglong epoch,
                             const QString& error);
signals:
    void analysisChanged();
    void tapChanged();
    void previewsChanged();
    void comparisonChanged();
    void blindChanged();
    void monitorChanged();
    void projectEpochChanged();
    void rangeSelected(qint64 startFrame, qint64 endFrame, int sampleRate);
    void inspectBranch(const QString& branchName, const QString& revisionId);

    /// No request payload, actual member index or group ID is exposed as a Qt signal.

private:
    struct PendingRequest {
        QString id;
        QString branch;
        QString revision;
        qint64 startFrame{};
        qint64 endFrame{};
        int sampleRate{};
        int memberCount{};
        QJsonObject requestContext;
        QJsonArray expectedMembers;
        QJsonObject expectedSignal;
        QString expectedChannel;
        QString historyBranch;
        QString historyBeforeRevision;
        QString historyAfterRevision;
        QString historyProjectPath;
        qulonglong historyEpoch{};
        bool historicalComparison{};
    };
    [[nodiscard]] QString newRequestId() const;
    [[nodiscard]] bool validateAnalysisRequest(QJsonObject& request,
                                               QString& error) const;
    [[nodiscard]] bool validateTapRequest(QJsonObject& request,
                                          QString& error) const;
    [[nodiscard]] bool validateComparisonRequest(QJsonObject& request,
                                                 QString& error,
                                                 PendingRequest& pending,
                                                 bool historicalPair = false) const;
    [[nodiscard]] QString submitComparisonRequest(const QJsonObject& input,
                                                  PendingRequest pending,
                                                  bool historicalPair);
    [[nodiscard]] static bool validateWindow(const QJsonObject& window,
                                             qint64& startFrame,
                                             qint64& endFrame,
                                             int& sampleRate);
    [[nodiscard]] static QJsonObject projectProvenance(const QJsonObject& result);
    [[nodiscard]] static QJsonObject publicAnalysisProjection(qulonglong epoch,
                                                              const QJsonObject& result);
    [[nodiscard]] QJsonObject publicComparisonProjection(qulonglong epoch,
                                                          const QJsonObject& result) const;
    [[nodiscard]] static QJsonObject redactedComparison(QJsonObject model);
    void regeneratePermutation(int memberCount);
    void rebuildComparisonVisibility();
    void updateStaleness();
    void clearAudibleIdentity();
    void setAnalysisError(QString error);
    void setCompareError(QString error);
    [[nodiscard]] int actualMemberForSlot(int slot) const noexcept;
    [[nodiscard]] int neutralSlotForActual(int member) const noexcept;

    HostCallbacks hostCallbacks_;
    QPointer<StudioController> studio_;
    QJsonObject analysis_;
    QJsonObject analysisProvenance_;
    QJsonObject tap_;
    QJsonObject comparison_;
    QJsonObject compareProvenance_;
    QJsonObject monitorMeasurement_;
    QJsonObject monitorMeasurementPrivate_;
    QJsonArray previews_;
    QJsonObject analysisPrivate_;
    QJsonObject analysisProvenancePrivate_;
    QJsonObject tapPrivate_;
    QJsonObject comparisonPrivate_;
    QJsonArray previewsPrivate_;
    QString analysisErrorPrivate_;
    QString tapErrorPrivate_;
    QString compareErrorPrivate_;
    QString comparisonGroupId_;
    QString monitorKind_;
    int comparisonMemberCount_{};
    bool comparisonGroupReady_{};
    QString comparisonHistoryBranch_;
    QString comparisonHistoryProjectPath_;
    QString comparisonHistoryBeforeRevision_;
    QString comparisonHistoryAfterRevision_;
    qulonglong comparisonHistoryEpoch_{};
    QString analysisError_;
    QString analysisAuditionError_;
    QString tapError_;
    QString compareError_;
    QString monitorStatus_;
    QString audibleBranchName_;
    QString audibleRevisionId_;
    QString analysisRequestId_;
    QString tapRequestId_;
    QString comparisonRequestId_;
    QString monitorGroupId_;
    QString analysisAuditionJobId_;
    QString analysisAuditionObservationId_;
    QString monitorAnalysisJobId_;
    QString monitorAnalysisObservationId_;
    std::optional<PendingRequest> pendingAnalysis_;
    std::optional<PendingRequest> pendingTap_;
    std::optional<PendingRequest> pendingComparison_;
    std::vector<int> slotToMember_;
    std::vector<int> memberToSlot_;
    int requestedActualMember_{-1};
    qulonglong projectEpoch_{1};
    qulonglong monitorReportEpoch_{};
    qulonglong monitorGroupEpoch_{};
    qint64 monitorReportSequence_{-1};
    double analysisProgress_{};
    double compareProgress_{};
    int requestedSlot_{-1};
    int audibleSlot_{-1};
    bool analysisBusy_{};
    bool analysisStale_{};
    bool tapBusy_{};
    bool compareBusy_{};
    bool compareStale_{};
    bool blind_{};
    bool monitorActive_{};
    bool comparisonHistory_{};
    bool comparisonHistoryInvalidated_{};
    bool monitorStartPending_{};
    bool monitorStopRequested_{};
    bool monitorGroupStopSent_{};
    bool matchingEnabled_{true};
    bool repeatEnabled_{true};
    bool monitorVisible_{};
    bool monitorPaused_{};
};

} // namespace divisi::desktop
