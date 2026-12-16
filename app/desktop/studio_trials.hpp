#pragma once

#include <divisi/gateway.hpp>

#include <QJsonObject>
#include <QPointer>
#include <QString>
#include <QStringList>
#include <QtGlobal>

#include <functional>
#include <memory>

namespace divisi {
class Session;
}

namespace divisi::desktop {

class StudioController;
class StudioTrials;
struct StudioTrialHost;
using StudioTrialCompletion = std::function<void(const StudioTrialHost&)>;
using StudioTrialDispatcher = std::function<void(StudioTrialCompletion)>;

/// Worker-thread owner of prepared Studio trial jobs and their cancellable preparation.
/// UI-facing requests and reports remain on TrialWorkspace's GUI thread.
struct StudioTrialHost {
    divisi::Session* session{};
    divisi::ClientContext client{divisi::ClientContext::trustedStudio()};
    quint64 projectEpoch{};
    bool readOnlyRecovery{};
    QPointer<StudioController> owner;
    StudioTrialDispatcher dispatchToWorker;
    std::function<void()> publishMutation;
};

class StudioTrials final {
public:
    StudioTrials() = default;
    ~StudioTrials();
    StudioTrials(const StudioTrials&) = delete;
    StudioTrials& operator=(const StudioTrials&) = delete;

    void startFaust(const StudioTrialHost& host, const QString& jobId, quint64 epoch,
                    const QString& projectId, const QString& branch,
                    const QString& expectedHead, const QString& trackId,
                    const QString& clipId, const QString& source,
                    const QJsonObject& preset, bool explicitlyAuthorized);
    void startReference(const StudioTrialHost& host, const QString& jobId, quint64 epoch,
                        const QString& projectId, const QString& branch,
                        const QString& expectedHead, const QString& referenceClipId,
                        const QStringList& candidateClipIds,
                        const QJsonObject& alignmentOptions);
    void commitFaust(const StudioTrialHost& host, const QString& jobId, quint64 epoch,
                     const QString& projectId, const QString& branch,
                     const QString& expectedHead);
    void applyReference(const StudioTrialHost& host, const QString& jobId, quint64 epoch,
                        const QString& projectId, const QString& branch,
                        const QString& expectedHead, const QString& candidateClipId,
                        const QString& targetTrackId);
    void readFaustRecipe(const StudioTrialHost& host, quint64 epoch,
                         const QString& projectId, const QString& branch,
                         const QString& trackId, const QString& clipId);

    void cancel(const QString& jobId);
    void cancelAll();

private:
    struct Job;
    struct TaskResult;

    [[nodiscard]] QString contextError(const StudioTrialHost& host, quint64 epoch,
                                       const QString& projectId, const QString& branch,
                                       const QString& head, bool mutation) const;
    void finishPreparation(const StudioTrialHost& host,
                           const std::shared_ptr<Job>& job,
                           const std::shared_ptr<TaskResult>& outcome);

    std::shared_ptr<Job> active_;
};

} // namespace divisi::desktop
