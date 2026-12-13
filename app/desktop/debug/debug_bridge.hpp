#pragma once

#include <QByteArray>
#include <QHash>
#include <QJsonObject>
#include <QJsonValue>
#include <QLocalServer>
#include <QObject>
#include <QPoint>
#include <QPointer>
#include <QString>
#include <QStringList>

#include <functional>

class QLocalSocket;
class QQuickItem;
class QQuickWindow;

namespace divisi::desktop::debug {

/// Optional immutable engine snapshot. Called only on the bridge (GUI) thread.
struct DebugBridgeCallbacks {
    std::function<QJsonObject()> engineStats;
};

/// Development-only, local GUI inspection/input bridge. The protocol is one
/// UTF-8 JSON object per line, with `id`, `op`, and operation-specific fields.
/// It intentionally exposes no property-write, command, script, or service API.
///
/// Typical requests:
///   {"id":1,"op":"tree"}
///   {"id":2,"op":"bounds","objectName":"timeline.arrange"}
///   {"id":3,"op":"read","objectName":"transport.play","properties":["hint"]}
///   {"id":4,"op":"click","objectName":"transport.play"}
///   {"id":5,"op":"waitFrame","timeoutMs":1000}
///   {"id":6,"op":"screenshot","timeoutMs":1000}
///   {"id":7,"op":"stats"}
///   {"id":8,"op":"key","objectName":"textInput.zh","text":"中文"}
///
/// `listen()` is inert unless DIVISI_DEV_BRIDGE is exactly "1". Its explicit
/// absolute socket path must be in a user-owned private directory (0700); the
/// socket itself is set to 0600. Existing paths are never removed or replaced.
class DebugBridge final : public QObject {
public:
    DebugBridge(QQuickWindow *window, QObject *controller,
                DebugBridgeCallbacks callbacks = {}, QObject *parent = nullptr);
    ~DebugBridge() override;

    [[nodiscard]] bool listen(const QString &absoluteSocketPath, QString *error = nullptr);
    void close();
    [[nodiscard]] QString socketPath() const;

private:
    void acceptConnections();
    void readClient(QLocalSocket *client);
    void handleLine(QLocalSocket *client, const QByteArray &line);
    void handleRequest(QLocalSocket *client, const QJsonObject &request);
    void sendResult(QLocalSocket *client, const QJsonValue &id, const QJsonObject &result);
    void sendError(QLocalSocket *client, const QJsonValue &id,
                   const QString &code, const QString &message);

    [[nodiscard]] QQuickItem *findItem(const QString &objectName) const;
    [[nodiscard]] QJsonObject describeItem(const QQuickItem *item) const;
    [[nodiscard]] bool itemPoint(const QJsonObject &spec, QPoint *point,
                                 QString *error) const;
    [[nodiscard]] QJsonObject safeProperties(const QObject *object,
                                             const QStringList &requested,
                                             QString *error = nullptr) const;
    [[nodiscard]] QJsonObject controllerSnapshot() const;
    void waitForFrame(QLocalSocket *client, const QJsonValue &id, int timeoutMs);

    QPointer<QQuickWindow> window_;
    QPointer<QObject> controller_;
    DebugBridgeCallbacks callbacks_;
    QLocalServer server_;
    QString socketPath_;
    QHash<QLocalSocket *, QByteArray> inputBuffers_;
    QHash<QLocalSocket *, Qt::MouseButton> pressedButtons_;
    quint64 frameNumber_{};
};

} // namespace divisi::desktop::debug
