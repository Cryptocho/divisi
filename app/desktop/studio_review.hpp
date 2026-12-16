#pragma once

#include <QByteArray>
#include <QImage>
#include <QJsonObject>
#include <QPointer>
#include <QString>

#include <divisi/gateway.hpp>
#include <divisi/live.hpp>
#include <divisi/session.hpp>

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace divisi::desktop {

class StudioController;

/// Worker-thread state and operations for Studio review jobs, media, and
/// audition leases.
class StudioReview final {
  public:
    using Json = nlohmann::json;

    struct Host {
        divisi::Session* session{};
        divisi::LiveRuntime* live{};
        const divisi::ClientContext* client{};
        std::uint64_t projectEpoch{};
        bool audioAvailable{};
        bool audioRecordingActive{};
        std::function<Json(const QString&, const Json&)> dispatch;
        std::function<QString(const Json&, const QString&)> safeError;
    };

    void setOwner(StudioController* owner) noexcept;
    [[nodiscard]] bool hasAuditionLease() const noexcept;

    void submitJob(const Host& host, const QString& method, const QString& requestId,
                   std::uint64_t epoch, const QJsonObject& input);
    void cancelJob(const Host& host, const QString& method, const QString& requestId,
                   std::uint64_t epoch);
    void pollJobs(const Host& host);
    void cancelJobs(const Host& host);
    void fetchImageSafely(const Host& host, const QString& jobId, const QString& artifactId,
                          std::uint64_t requestEpoch,
                          std::function<void(QImage, QString)> completion);

    void pollAuditionStatus(const Host& host);
    bool startComparisonAudition(const Host& host, const QString& groupId, std::uint64_t epoch,
                                 int memberIndex, qint64 startFrame, bool matching, bool repeat);
    void selectComparisonMember(const Host& host, const QString& groupId, std::uint64_t epoch,
                                int member);
    void setComparisonMatching(const Host& host, const QString& groupId, std::uint64_t epoch,
                               bool enabled);
    void setComparisonRepeating(const Host& host, const QString& groupId, std::uint64_t epoch,
                                bool enabled);
    void stopComparisonAudition(const Host& host, const QString& groupId, std::uint64_t epoch);
    void setAuditionPaused(const Host& host, const QString& groupId, std::uint64_t epoch,
                           bool paused);
    void startAnalysisAudition(const Host& host, const QString& providerJobId,
                               const QString& observationId, std::uint64_t epoch);
    void stopAnalysisAudition(const Host& host, const QString& providerJobId, std::uint64_t epoch);
    bool stopAuditionLease(const Host& host, bool waitForFade);
    void resetAuditionLease() noexcept;
    void postMonitorError(const QString& groupId, std::uint64_t epoch, const QString& error);

  private:
    struct ReviewArtifact {
        QString mimeType;
        QString sha256;
        std::uint64_t byteCount{};
        int width{};
        int height{};
    };
    struct ReviewJob {
        QString requestId;
        QString method;
        QString providerJobId;
        QString observationId;
        QString groupId;
        QString branch;
        QString revision;
        QString projectRoot;
        std::uint64_t epoch{};
        QJsonObject frozenRequest;
        QJsonObject result;
        std::map<std::string, ReviewArtifact, std::less<>> artifacts;
        std::chrono::steady_clock::time_point deadline{};
        std::chrono::steady_clock::time_point nextPoll{};
        std::chrono::steady_clock::time_point artifactExpiry{};
        double lastProgress{-1.0};
        bool completed{};
    };
    struct AudibleMember {
        QString branch;
        QString revision;
        QString baseRevision;
        QString transactionId;
        bool preview{};
    };
    struct AuditionLease {
        QString groupId;
        QString providerJobId;
        QString projectRoot;
        QString kind;
        std::uint64_t epoch{};
        std::shared_ptr<const divisi::AuditionGroup> group;
        std::vector<AudibleMember> members;
        std::uint64_t stopFenceSequence{};
        std::uint64_t startFenceSequence{};
        bool stopRequested{};
    };
    struct ImageCacheEntry {
        QImage image;
        QString projectRoot;
        std::chrono::steady_clock::time_point expires{};
        std::size_t bytes{};
    };

    QPointer<StudioController> owner_;
    std::map<std::string, ReviewJob, std::less<>> jobs_;
    std::optional<AuditionLease> auditionLease_;
    std::map<std::string, ImageCacheEntry, std::less<>> imageCache_;
    std::size_t imageCacheBytes_{};

    void postReviewProgress(const QString& method, const QString& requestId, std::uint64_t epoch,
                            double progress, const QString& status);
    void postReviewResult(const QString& method, const QString& requestId, std::uint64_t epoch,
                          const QJsonObject& result);
    void postReviewError(const QString& method, const QString& requestId, std::uint64_t epoch,
                         const QString& error);
    void postReviewCancelled(const QString& method, const QString& requestId, std::uint64_t epoch);
    void postMonitorReport(const QString& groupId, std::uint64_t epoch, const QJsonObject& report);
    void postMonitorPending(const QString& groupId, std::uint64_t epoch, const QString& kind);
    void postMonitorTerminalUnavailable(const QString& groupId, std::uint64_t epoch,
                                        const QString& reason);
    void postAudibleIdentity(const QString& branch, const QString& revision, std::uint64_t epoch);
    void postReviewImage(std::function<void(QImage, QString)> completion, QImage image,
                         QString error, std::uint64_t expectedEpoch, const QString& expectedRoot);

    void rememberArtifacts(ReviewJob& job, const QJsonObject& result);
    [[nodiscard]] ReviewJob* jobForProviderId(const QString& providerJobId);
    [[nodiscard]] ReviewJob* jobForGroupId(const QString& groupId);
    [[nodiscard]] QJsonObject auditionReportProjection(const divisi::AuditionReport& report) const;
    [[nodiscard]] QJsonObject
    terminalAuditionReportProjection(const divisi::LiveAuditionStatus& status) const;
    void publishMainAudibleIdentity(const Host& host);
    bool readReviewAudioArtifact(const Host& host, ReviewJob& job, const QString& artifactId,
                                 QByteArray& bytes, QString& error);
    static bool decodeAuditionWav(const QByteArray& bytes, std::uint32_t& sampleRate,
                                  std::vector<divisi::Stereo>& samples, QString& error);
    void fetchImage(const Host& host, const QString& jobId, const QString& artifactId,
                    std::uint64_t requestEpoch, std::function<void(QImage, QString)> completion);
    void cancelObservation(const Host& host, const QString& observationId) const;
};

} // namespace divisi::desktop
