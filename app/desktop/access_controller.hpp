#pragma once

#include <divisi/gateway.hpp>

#include <QJsonArray>
#include <QJsonObject>
#include <QElapsedTimer>
#include <QObject>
#include <QTimer>
#include <QString>
#include <QStringList>

#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>
#include <map>
#include <set>
#include <utility>

namespace divisi {
struct GatewayActivityEvent;
}

namespace divisi::desktop {

/// A Studio-owned, trusted adapter for the opt-in local gateway. The caller must
/// re-check expectedEpoch on the Session owner thread before dispatching work.
using AccessHostDispatch = std::function<void(
    nlohmann::json request, divisi::ClientContext client, std::uint64_t expectedEpoch,
    std::stop_token stopToken, divisi::GatewayCompletion completion)>;
using ClientDisconnectCleanupGuard = std::function<bool(
    std::string_view clientId, std::uint64_t epoch, std::uint64_t generation,
    bool reconnectable, const std::function<void()>& cleanup)>;
using TerminalClientCleanupCompleter =
    std::function<void(std::string_view clientId, std::uint64_t epoch)>;

/// Owns the only desktop LocalGateway instance. Bearer tokens are held only in
/// private process memory and a new user-selected 0600 grant file.
class AccessController final : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool running READ running NOTIFY changed)
    Q_PROPERTY(bool busy READ busy NOTIFY changed)
    Q_PROPERTY(QString socketPath READ socketPath NOTIFY changed)
    Q_PROPERTY(QJsonArray grants READ grants NOTIFY changed)
    Q_PROPERTY(QJsonArray activity READ activity NOTIFY changed)
    Q_PROPERTY(QJsonArray presenters READ presenters NOTIFY changed)
    Q_PROPERTY(QJsonObject capabilities READ capabilities NOTIFY changed)
    Q_PROPERTY(bool renderAvailable READ renderAvailable NOTIFY changed)
    Q_PROPERTY(bool scriptAvailable READ scriptAvailable NOTIFY changed)
    Q_PROPERTY(QString anonymousPolicy READ anonymousPolicy NOTIFY changed)
    Q_PROPERTY(QString statusText READ statusText NOTIFY changed)
    Q_PROPERTY(QString errorText READ errorText NOTIFY changed)
    Q_PROPERTY(quint64 epoch READ epoch NOTIFY changed)
    Q_PROPERTY(quint64 authorityEpoch READ authorityEpoch NOTIFY authorityEpochChanged)

public:
    explicit AccessController(QObject* parent = nullptr);
    ~AccessController() override;

    [[nodiscard]] bool running() const noexcept { return running_; }
    [[nodiscard]] bool busy() const noexcept { return busy_; }
    [[nodiscard]] QString socketPath() const { return socketPath_; }
    [[nodiscard]] QJsonArray grants() const { return grants_; }
    [[nodiscard]] QJsonArray activity() const { return activity_; }
    [[nodiscard]] QJsonArray presenters() const { return presenters_; }
    [[nodiscard]] QJsonObject capabilities() const { return capabilities_; }
    [[nodiscard]] QString anonymousPolicy() const { return anonymousPolicy_; }
    [[nodiscard]] bool renderAvailable() const noexcept { return renderAvailable_; }
    [[nodiscard]] bool scriptAvailable() const noexcept { return scriptAvailable_; }
    [[nodiscard]] QString statusText() const { return statusText_; }
    [[nodiscard]] QString errorText() const { return errorText_; }
    [[nodiscard]] quint64 epoch() const noexcept { return epoch_; }
    [[nodiscard]] quint64 authorityEpoch() const noexcept { return authorityEpoch_; }

    /// The dispatcher is installed by Studio and captures the epoch at gateway
    /// ingress. It must reject stale epochs again on the Session owner thread.
    void setDispatcher(AccessHostDispatch dispatch);
    /// `--socket` is an explicit startup opt-in. An empty path means the UI may
    /// later create a private runtime child under XDG_RUNTIME_DIR.
    void configureLaunch(const QString& runtimeDirectory, bool explicitlyEnabled);
    /// Only true provider/host support may be supplied here; defaults fail closed.
    void setHostCapabilities(const divisi::GatewayCapabilities& capabilities,
                             bool observationsAvailable,
                             bool mediaChunkAvailable = false,
                             bool tapAvailable = false,
                             bool compareAvailable = false);
    /// Called synchronously before Session/root replacement. New epoch must be
    /// greater than the current epoch; all grants and sockets are invalidated.
    [[nodiscard]] std::vector<std::pair<QString, bool>> projectAboutToBeReplaced(
        quint64 nextEpoch);
    /// Called after the new Session is installed and its branch IDs are known.
    void projectReplaced(const QString& root, quint64 epoch, const QStringList& branches);

    /// The UI may change this only while stopped. start() defaults to grantsOnly.
    Q_INVOKABLE void setAnonymousPolicy(const QString& policy);
    Q_INVOKABLE void start();
    Q_INVOKABLE void stop();
    Q_INVOKABLE void issue(const QJsonObject& scope, const QString& absoluteFile);
    Q_INVOKABLE void revoke(const QString& id);
    /// Publishes a bounded, read-only Studio snapshot for eligible monitor grants.
    Q_INVOKABLE void publishStudioSnapshot(const QJsonObject& snapshot);
    /// Run transient Session cleanup only if this is still the latest disconnected
    /// generation for the client. The callback runs on the caller's owner thread.
    [[nodiscard]] bool releaseDisconnectedClientIfCurrent(
        std::string_view clientId, std::uint64_t epoch, std::uint64_t generation,
        bool reconnectable,
        const std::function<void()>& cleanup);
    [[nodiscard]] ClientDisconnectCleanupGuard disconnectedClientCleanupGuard() const;
    [[nodiscard]] TerminalClientCleanupCompleter terminalClientCleanupCompleter() const;
    /// Release the admission reservation after a terminal Session cleanup request
    /// has run (or was made stale by a project epoch change).
    void completeTerminalClientCleanup(std::string_view clientId, std::uint64_t epoch);

signals:
    void changed();
    void authorityEpochChanged();
    void grantIssued(const QString& id);
    void draftDiscarded();
    /// Terminal grant/epoch/service cleanup, including anonymous connection scopes.
    /// `reconnectable` selects Session::revokeClient versus anonymous discard.
    /// Studio enqueues cleanup on the owner and re-checks the epoch.
    void releaseClientRequested(const QString& clientId, const QString& reason,
                                quint64 epoch, bool reconnectable);
    /// Ordinary final socket disconnect; Studio selects reconnectable or anonymous
    /// terminal cleanup on the Session owner thread.
    void disconnectClientRequested(const QString& clientId, quint64 epoch,
                                   quint64 generation, bool reconnectable);

private:
    struct GrantRecord;
    struct SharedState;

    void startRuntime();
    void shutdownRuntime(bool clearActivity);
    [[nodiscard]] std::vector<std::pair<QString, bool>> takePendingReleaseClientIds();
    void advanceAuthorityEpoch() noexcept;
    void refreshGrantProjection();
    void setError(QString error);
    void setStatus(QString status);
    [[nodiscard]] QJsonObject makeCapabilitiesProjection() const;
    [[nodiscard]] std::filesystem::path selectedRuntimeDirectory() const;
    void handleGatewayActivity(const divisi::GatewayActivityEvent& event,
                               quint64 runtimeGeneration, quint64 focusGeneration);
    void drainGatewayActivity(quint64 runtimeGeneration);
    void appendActivity(const divisi::GatewayActivityEvent& event);
    void applyFocusEvent(const divisi::GatewayActivityEvent& event);
    void clearStudioSnapshot();
    [[nodiscard]] bool hasSharedMonitorGrantForBranch(const QString& branch) const;
    void configureMonitorSnapshotPublishing();
    void publishCurrentMonitorSnapshot(bool force);

    AccessHostDispatch dispatcher_;
    std::shared_ptr<SharedState> shared_;
    std::unique_ptr<divisi::LocalGateway> gateway_;
    std::vector<GrantRecord> grantRecords_;
    QJsonArray grants_;
    QJsonArray activity_;
    QJsonArray presenters_;
    QJsonObject latestStudioSnapshot_;
    QJsonObject lastPublishedStudioSnapshot_;
    QElapsedTimer monitorSnapshotClock_;
    QTimer monitorSnapshotChangeTimer_;
    QTimer monitorSnapshotHeartbeatTimer_;
    QString referenceTrackCacheProjectId_;
    QString referenceTrackCacheRevision_;
    std::set<std::string, std::less<>> referenceTrackIds_;
    qint64 lastMonitorSnapshotPublishMs_{-1};
    std::map<std::string, quint64, std::less<>> focusSequences_;
    std::map<std::string, QJsonObject, std::less<>> focusRecords_;
    std::map<std::string, std::string, std::less<>> sessionClientIds_;
    std::deque<std::string> focusSequenceOrder_;
    std::set<std::string, std::less<>> activeSessions_;
    std::set<std::string, std::less<>> revokedClientIds_;
    QJsonObject capabilities_;
    QString runtimeDirectoryOverride_;
    QString projectRoot_;
    QStringList branches_;
    QString socketPath_;
    QString statusText_;
    QString anonymousPolicy_{QStringLiteral("grantsOnly")};
    QString errorText_;
    divisi::GatewayCapabilities hostCapabilities_{false, false, true, false};
    quint64 epoch_{};
    quint64 authorityEpoch_{};
    bool observationsAvailable_{};
    bool mediaChunkAvailable_{};
    bool tapAvailable_{};
    bool compareAvailable_{};
    bool renderAvailable_{};
    bool scriptAvailable_{};
    bool explicitlyEnabled_{};
    bool enabledRequested_{};
    bool running_{};
    bool busy_{};
};

} // namespace divisi::desktop
