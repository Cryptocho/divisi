#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QStringList>

#include <atomic>
#include <functional>
#include <memory>

namespace divisi::desktop {

class StudioController;

/// Trusted desktop delivery adapter. Work is performed away from the GUI thread;
/// export snapshots remain pinned to the Studio revision captured at submission.
class DeliveryController final : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool busy READ busy NOTIFY changed)
    Q_PROPERTY(bool cancellable READ cancellable NOTIFY changed)
    Q_PROPERTY(double progress READ progress NOTIFY changed)
    Q_PROPERTY(QString statusText READ statusText NOTIFY changed)
    Q_PROPERTY(QString errorText READ errorText NOTIFY changed)
    Q_PROPERTY(QString pinnedRevision READ pinnedRevision NOTIFY changed)
    Q_PROPERTY(QJsonObject result READ result NOTIFY changed)
    Q_PROPERTY(QJsonObject externalSourceReadiness READ externalSourceReadiness NOTIFY changed)
    Q_PROPERTY(QJsonObject pluginStateStatuses READ pluginStateStatuses NOTIFY changed)
    Q_PROPERTY(bool packAssetsBusy READ packAssetsBusy NOTIFY changed)
    Q_PROPERTY(QString packAssetsError READ packAssetsError NOTIFY changed)
    Q_PROPERTY(QString packAssetsScope READ packAssetsScope NOTIFY changed)
    Q_PROPERTY(QString packAssetsRevision READ packAssetsRevision NOTIFY changed)
    Q_PROPERTY(QJsonArray packAssets READ packAssets NOTIFY changed)
    Q_PROPERTY(QJsonArray packAssetsBranches READ packAssetsBranches NOTIFY changed)

public:
    explicit DeliveryController(StudioController* studio);
    ~DeliveryController() override;

    [[nodiscard]] bool busy() const noexcept { return busy_; }
    [[nodiscard]] bool cancellable() const noexcept { return cancellable_; }
    [[nodiscard]] double progress() const noexcept { return progress_; }
    [[nodiscard]] QString statusText() const { return statusText_; }
    [[nodiscard]] QString errorText() const { return errorText_; }
    [[nodiscard]] QString pinnedRevision() const { return pinnedRevision_; }
    [[nodiscard]] QJsonObject result() const { return result_; }
    [[nodiscard]] QJsonObject externalSourceReadiness() const { return externalSourceReadiness_; }
    [[nodiscard]] QJsonObject pluginStateStatuses() const { return pluginStateStatuses_; }
    [[nodiscard]] bool packAssetsBusy() const noexcept { return packAssetsBusy_; }
    [[nodiscard]] QString packAssetsError() const { return packAssetsError_; }
    [[nodiscard]] QString packAssetsScope() const { return packAssetsScope_; }
    [[nodiscard]] QString packAssetsRevision() const { return packAssetsRevision_; }
    [[nodiscard]] QJsonArray packAssets() const { return packAssets_; }
    [[nodiscard]] QJsonArray packAssetsBranches() const { return packAssetsBranches_; }

    Q_INVOKABLE void inspectExternalFrozenSources(const QString& exclusiveEndFrame,
                                                  int sampleRate,
                                                  bool forceOriginalSources,
                                                  bool force = false);
    Q_INVOKABLE void inspectPluginState(const QString& sha256);
    Q_INVOKABLE void startExport(const QJsonObject& options);
    Q_INVOKABLE void createPack(const QString& destination,
                                bool includeHistory,
                                bool allowMissingAssets);
    Q_INVOKABLE void restorePack(const QString& archive,
                                 const QString& destination,
                                 bool allowMissingAssets);
    Q_INVOKABLE QString frameAtQuarterNotes(double quarterNotes, int sampleRate) const;
    Q_INVOKABLE void previewPackAssets(const QString& scope);
    Q_INVOKABLE void createPackScoped(const QString& destination,
                                      const QString& scope,
                                      bool distribution,
                                      const QStringList& includedAssetHashes,
                                      const QStringList& excludedAssetHashes,
                                      bool allowMissingAssets,
                                      bool confirmed);
    Q_INVOKABLE void cancel();
    Q_INVOKABLE QString suggestedEndFrame(int sampleRate) const;
    Q_INVOKABLE QJsonObject rangeInfo(const QString& startFrame,
                                      const QString& endFrame,
                                      int sampleRate) const;

signals:
    void changed();

private:
    struct SharedState;
    struct Pin;
    [[nodiscard]] Pin pinCurrentProject() const;
    [[nodiscard]] bool beginJob(const Pin& pin, bool canCancel, quint64& generation);
    [[nodiscard]] bool accepts(quint64 generation, const QString& root) const;
    void projectRootChanged();
    void projectRevisionChanged();
    void finishPackPreview(quint64 generation, const QString& root,
                           const QString& revision, const QString& scope,
                           QJsonArray branches, QJsonArray assets, QString error);
    void finishJob(quint64 generation, const QString& root,
                   QString status, QString error, QJsonObject result);
    void updateProgress(quint64 generation, const QString& root,
                        double progress, QString status);
    static void enqueue(const std::weak_ptr<SharedState>& state,
                        quint64 generation, const QString& root,
                        std::function<void(DeliveryController*)> callback);

    QPointer<StudioController> studio_;
    std::shared_ptr<SharedState> shared_;
    bool busy_{};
    bool cancellable_{};
    double progress_{};
    QString statusText_;
    QString errorText_;
    QString pinnedRevision_;
    QJsonObject result_;
    bool packAssetsBusy_{};
    QString packAssetsError_;
    QString packAssetsScope_;
    QString packAssetsRevision_;
    QJsonArray packAssets_;
    QJsonArray packAssetsBranches_;
    void completeExternalSourceReadiness(quint64 requestId, const Pin& pin,
                                         QJsonObject result);
    QJsonObject externalSourceReadiness_;
    QJsonObject pluginStateStatuses_;
    quint64 externalReadinessRequestId_{};
};

} // namespace divisi::desktop
