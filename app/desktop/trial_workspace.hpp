#pragma once

#include <QJsonObject>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QVariantMap>

#include <cstdint>

namespace divisi::desktop {

/// GUI-thread projection and explicit action gateway for the local trial lab.
/// Prepared C++ authority is never exposed to QML; only opaque job IDs are.
class TrialWorkspace final : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool busy READ busy NOTIFY changed)
    Q_PROPERTY(bool committing READ committing NOTIFY changed)
    Q_PROPERTY(bool faustVerified READ faustVerified NOTIFY changed)
    Q_PROPERTY(bool referenceReady READ referenceReady NOTIFY changed)
    Q_PROPERTY(QString statusText READ statusText NOTIFY changed)
    Q_PROPERTY(QString errorText READ errorText NOTIFY changed)
    Q_PROPERTY(QString branch READ branch NOTIFY changed)
    Q_PROPERTY(QString head READ head NOTIFY changed)
    Q_PROPERTY(quint64 faustWorkerRuns READ faustWorkerRuns NOTIFY changed)
    Q_PROPERTY(QString activeJobId READ activeJobId NOTIFY changed)
    Q_PROPERTY(QJsonObject faustReport READ faustReport NOTIFY changed)
    Q_PROPERTY(QJsonObject referenceReport READ referenceReport NOTIFY changed)
    Q_PROPERTY(QJsonObject recoveredRecipe READ recoveredRecipe NOTIFY changed)
public:
    explicit TrialWorkspace(QObject* parent = nullptr);

    [[nodiscard]] bool busy() const noexcept { return busy_; }
    [[nodiscard]] bool committing() const noexcept { return committing_; }
    [[nodiscard]] bool faustVerified() const noexcept { return faustVerified_; }
    [[nodiscard]] bool referenceReady() const noexcept { return referenceReady_; }
    [[nodiscard]] QString statusText() const { return statusText_; }
    [[nodiscard]] QString errorText() const { return errorText_; }
    [[nodiscard]] QString branch() const { return branch_; }
    [[nodiscard]] QString head() const { return head_; }
    [[nodiscard]] QString activeJobId() const { return activeJobId_; }
    [[nodiscard]] QJsonObject faustReport() const { return faustReport_; }
    [[nodiscard]] QJsonObject referenceReport() const { return referenceReport_; }
    [[nodiscard]] QJsonObject recoveredRecipe() const { return recoveredRecipe_; }
    [[nodiscard]] quint64 faustWorkerRuns() const noexcept { return faustWorkerRuns_; }

    /// Studio updates this projection after publishing a current immutable state.
    void updateContext(quint64 projectEpoch, QString projectId, QString branch,
                       QString head, bool loading);

    /// Actions freeze the current branch/head/epoch internally; QML cannot supply
    /// an alternate project authority or resume a stale prepared token.
    Q_INVOKABLE QString startFaustTest(const QString& trackId, const QString& clipId,
                                       const QString& source,
                                       const QVariantMap& preset = {},
                                       bool explicitlyAuthorized = false);
    Q_INVOKABLE QString startReferenceSearch(const QString& referenceClipId,
                                             const QStringList& candidateClipIds);
    Q_INVOKABLE QString startReferenceSearch(const QString& referenceClipId,
                                             const QStringList& candidateClipIds,
                                             const QVariantMap& alignmentOptions);
    Q_INVOKABLE void commitFaustTrial(const QString& jobId);
    Q_INVOKABLE void applyReferenceProposal(const QString& jobId,
                                            const QString& candidateClipId,
                                            const QString& targetTrackId);
    Q_INVOKABLE void cancel(const QString& jobId = {});
    Q_INVOKABLE void recoverRecipe(const QString& trackId, const QString& clipId);
    Q_INVOKABLE void clearResults();

    /// Completion/progress methods are called only on this object's GUI thread.
    void reportProgress(const QString& jobId, const QString& phase,
                        quint64 completed, quint64 total);
    void reportFaustReady(const QString& jobId, const QJsonObject& report);
    void reportReferenceReady(const QString& jobId, const QJsonObject& report);
    void reportFailure(const QString& jobId, const QString& code, const QString& message);
    void reportCancelled(const QString& jobId);
    void reportFaustCommitted(const QString& jobId, const QString& branch,
                              const QString& revisionId, const QString& clipId,
                              const QString& assetId);
    void reportReferenceApplied(const QString& jobId, const QString& branch,
                                const QString& revisionId, const QString& deviceId);
    void reportRecoveredRecipe(quint64 epoch, const QString& projectId,
                               const QString& branch, const QString& head,
                               const QJsonObject& recipe);
    void reportFaustWorkerStarted();

signals:
    void changed();
    void jobStarted(const QString& jobId, const QString& kind);
    void progress(const QString& jobId, const QString& phase,
                  quint64 completed, quint64 total);
    void faustReady(const QString& jobId, const QJsonObject& report);
    void referenceReady(const QString& jobId, const QJsonObject& report);
    void jobFailed(const QString& jobId, const QString& code, const QString& message);
    void jobCancelled(const QString& jobId);
    void trialCommitted(const QString& jobId, const QString& branch,
                        const QString& revisionId, const QString& clipId,
                        const QString& assetId);
    void proposalApplied(const QString& jobId, const QString& branch,
                         const QString& revisionId, const QString& deviceId);

    void faustTestRequested(const QString& jobId, quint64 epoch,
                            const QString& projectId, const QString& branch,
                            const QString& expectedHead, const QString& trackId,
                            const QString& clipId, const QString& source,
                            const QJsonObject& preset, bool explicitlyAuthorized);
    void referenceSearchRequested(const QString& jobId, quint64 epoch,
                                  const QString& projectId, const QString& branch,
                                  const QString& expectedHead,
                                  const QString& referenceClipId,
                                  const QStringList& candidateClipIds,
                                  const QJsonObject& alignmentOptions);
    void commitRequested(const QString& jobId, quint64 epoch,
                         const QString& projectId, const QString& branch,
                         const QString& expectedHead);
    void applyRequested(const QString& jobId, quint64 epoch,
                        const QString& projectId, const QString& branch,
                        const QString& expectedHead, const QString& candidateClipId,
                        const QString& targetTrackId);
    void cancelRequested(const QString& jobId);
    void recipeRequested(quint64 epoch, const QString& projectId,
                         const QString& branch, const QString& trackId,
                         const QString& clipId);

private:
    QString newJob(const QString& kind);
    bool contextAllowsMutation() const noexcept;
    void invalidateCurrent(const QString& reason);

    quint64 projectEpoch_{};
    QString projectId_;
    QString branch_;
    QString head_;
    QString activeJobId_;
    QString activeKind_;
    QString statusText_{QStringLiteral("请选择或创建试验分支；不会自动运行 Faust")};
    QString errorText_;
    QJsonObject faustReport_;
    QJsonObject referenceReport_;
    QJsonObject recoveredRecipe_;
    bool loading_{true};
    bool busy_{false};
    bool committing_{false};
    bool faustVerified_{false};
    quint64 faustWorkerRuns_{};
    bool referenceReady_{false};
};

} // namespace divisi::desktop
