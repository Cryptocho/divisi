#include "debug_bridge.hpp"

#include <QBuffer>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonValue>
#include <QKeySequence>
#include <QLocalSocket>
#include <QMetaProperty>
#include <QQuickItem>
#include <QQuickWindow>
#include <QThread>
#include <QTimer>
#include <QTest>

#include <cerrno>
#include <cmath>
#include <exception>
#include <memory>
#include <utility>

#ifdef Q_OS_UNIX
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace divisi::desktop::debug {
namespace {

constexpr qsizetype maxLineBytes = 1024 * 1024;
constexpr int maxTreeDepth = 32;
constexpr int maxTreeNodes = 10000;

void setError(QString *destination, const QString &message) {
    if (destination) *destination = message;
}

bool validPrivateDirectory(const QString &path, QString *error) {
#ifdef Q_OS_UNIX
    const QByteArray encoded = QFile::encodeName(path);
    struct stat info {};
    if (::lstat(encoded.constData(), &info) != 0) {
        if (errno != ENOENT) {
            setError(error, QStringLiteral("cannot inspect socket directory: %1").arg(path));
            return false;
        }
        // Create only the final directory component. A recursively-created path
        // could leave intermediate components with ambient umask permissions.
        if (::mkdir(encoded.constData(), S_IRWXU) != 0) {
            setError(error, QStringLiteral("socket directory does not exist and cannot be created privately: %1")
                                 .arg(path));
            return false;
        }
        if (::chmod(encoded.constData(), S_IRWXU) != 0) {
            setError(error, QStringLiteral("cannot set socket directory mode 0700: %1").arg(path));
            return false;
        }
        if (::lstat(encoded.constData(), &info) != 0) {
            setError(error, QStringLiteral("cannot verify created socket directory: %1").arg(path));
            return false;
        }
    }
    if (!S_ISDIR(info.st_mode) || S_ISLNK(info.st_mode)) {
        setError(error, QStringLiteral("socket parent must be a real directory: %1").arg(path));
        return false;
    }
    if (info.st_uid != ::geteuid()) {
        setError(error, QStringLiteral("socket directory is not owned by this user: %1").arg(path));
        return false;
    }
    if ((info.st_mode & (S_IRWXG | S_IRWXO)) != 0 ||
        (info.st_mode & S_IRWXU) != S_IRWXU) {
        setError(error, QStringLiteral("socket directory must have mode 0700: %1").arg(path));
        return false;
    }
    return true;
#else
    Q_UNUSED(path);
    setError(error, QStringLiteral("the development bridge requires Unix local sockets"));
    return false;
#endif
}

bool pathExistsWithoutFollowingLinks(const QString &path, QString *error) {
#ifdef Q_OS_UNIX
    const QByteArray encoded = QFile::encodeName(path);
    struct stat info {};
    if (::lstat(encoded.constData(), &info) == 0) {
        setError(error, QStringLiteral("refusing to replace an existing socket path: %1").arg(path));
        return true;
    }
    if (errno != ENOENT) {
        setError(error, QStringLiteral("cannot inspect socket path: %1").arg(path));
        return true;
    }
    return false;
#else
    if (QFileInfo::exists(path)) {
        setError(error, QStringLiteral("refusing to replace an existing socket path: %1").arg(path));
        return true;
    }
    return false;
#endif
}

QJsonValue jsonScalar(const QVariant &value, bool *supported) {
    *supported = true;
    switch (value.metaType().id()) {
    case QMetaType::Bool: return value.toBool();
    case QMetaType::Int:
    case QMetaType::LongLong: return static_cast<double>(value.toLongLong());
    case QMetaType::UInt:
    case QMetaType::ULongLong: return static_cast<double>(value.toULongLong());
    case QMetaType::Float:
    case QMetaType::Double: {
        const double number = value.toDouble();
        if (!std::isfinite(number)) {
            *supported = false;
            return {};
        }
        return number;
    }
    case QMetaType::QString: return value.toString();
    case QMetaType::QStringList: return QJsonArray::fromStringList(value.toStringList());
    case QMetaType::QJsonValue: return value.value<QJsonValue>();
    case QMetaType::QJsonObject: return value.value<QJsonObject>();
    case QMetaType::QJsonArray: return value.value<QJsonArray>();
    case QMetaType::QVariantList: return QJsonArray::fromVariantList(value.toList());
    case QMetaType::QVariantMap: return QJsonObject::fromVariantMap(value.toMap());
    default:
        *supported = false;
        return {};
    }
}

QString stringField(const QJsonObject &object, const QString &key) {
    const QJsonValue value = object.value(key);
    return value.isString() ? value.toString() : QString{};
}

Qt::MouseButton mouseButton(const QJsonValue &value, bool *ok) {
    *ok = true;
    const QString name = value.toString().toLower();
    if (name == QStringLiteral("left")) return Qt::LeftButton;
    if (name == QStringLiteral("right")) return Qt::RightButton;
    if (name == QStringLiteral("middle")) return Qt::MiddleButton;
    *ok = false;
    return Qt::NoButton;
}

Qt::KeyboardModifiers keyboardModifiers(const QJsonValue &value, bool *ok) {
    *ok = true;
    Qt::KeyboardModifiers modifiers = Qt::NoModifier;
    QJsonArray names;
    if (value.isArray()) {
        names = value.toArray();
    } else if (value.isString()) {
        names.append(value);
    } else if (!value.isUndefined() && !value.isNull()) {
        *ok = false;
        return modifiers;
    }
    for (const auto& nameValue : std::as_const(names)) {
        if (!nameValue.isString()) {
            *ok = false;
            return Qt::NoModifier;
        }
        const QString name = nameValue.toString().toLower();
        if (name == QStringLiteral("shift")) modifiers |= Qt::ShiftModifier;
        else if (name == QStringLiteral("control") || name == QStringLiteral("ctrl"))
            modifiers |= Qt::ControlModifier;
        else if (name == QStringLiteral("alt")) modifiers |= Qt::AltModifier;
        else if (name == QStringLiteral("meta")) modifiers |= Qt::MetaModifier;
        else {
            *ok = false;
            return Qt::NoModifier;
        }
    }
    return modifiers;
}

bool parseKey(const QJsonValue &value, Qt::Key *key, Qt::KeyboardModifiers *modifiers) {
    if (value.isDouble()) {
        const int numeric = value.toInt(-1);
        if (numeric < 0 || numeric > 0xffff) return false;
        *key = static_cast<Qt::Key>(numeric);
        return true;
    }
    if (!value.isString()) return false;
    const QString name = value.toString();
    static const QHash<QString, Qt::Key> namedKeys{
        {QStringLiteral("Space"), Qt::Key_Space},
        {QStringLiteral("Enter"), Qt::Key_Enter},
        {QStringLiteral("Return"), Qt::Key_Return},
        {QStringLiteral("Escape"), Qt::Key_Escape},
        {QStringLiteral("Backspace"), Qt::Key_Backspace},
        {QStringLiteral("Delete"), Qt::Key_Delete},
        {QStringLiteral("Tab"), Qt::Key_Tab},
        {QStringLiteral("Left"), Qt::Key_Left},
        {QStringLiteral("Right"), Qt::Key_Right},
        {QStringLiteral("Up"), Qt::Key_Up},
        {QStringLiteral("Down"), Qt::Key_Down},
        {QStringLiteral("Home"), Qt::Key_Home},
        {QStringLiteral("End"), Qt::Key_End},
        {QStringLiteral("PageUp"), Qt::Key_PageUp},
        {QStringLiteral("PageDown"), Qt::Key_PageDown},
        {QStringLiteral("F1"), Qt::Key_F1}, {QStringLiteral("F2"), Qt::Key_F2},
        {QStringLiteral("F3"), Qt::Key_F3}, {QStringLiteral("F4"), Qt::Key_F4},
        {QStringLiteral("F5"), Qt::Key_F5}, {QStringLiteral("F6"), Qt::Key_F6},
        {QStringLiteral("F7"), Qt::Key_F7}, {QStringLiteral("F8"), Qt::Key_F8},
        {QStringLiteral("F9"), Qt::Key_F9}, {QStringLiteral("F10"), Qt::Key_F10},
        {QStringLiteral("F11"), Qt::Key_F11}, {QStringLiteral("F12"), Qt::Key_F12}
    };
    const auto named = namedKeys.constFind(name);
    if (named != namedKeys.cend()) {
        *key = named.value();
        return true;
    }
    const QKeySequence sequence = QKeySequence::fromString(name, QKeySequence::PortableText);
    if (sequence.count() != 1) return false;
    const QKeyCombination combination = sequence[0];
    *key = combination.key();
    *modifiers |= combination.keyboardModifiers();
    return *key != Qt::Key_unknown;
}

} // namespace

DebugBridge::DebugBridge(QQuickWindow *window, QObject *controller,
                         DebugBridgeCallbacks callbacks, QObject *parent)
    : QObject(parent), window_(window), controller_(controller),
      callbacks_(std::move(callbacks)), server_(this) {
    connect(&server_, &QLocalServer::newConnection, this, [this] { acceptConnections(); });
    if (window_) {
        connect(window_, &QQuickWindow::frameSwapped, this, [this] { ++frameNumber_; });
    }
}

DebugBridge::~DebugBridge() {
    close();
}

bool DebugBridge::listen(const QString &absoluteSocketPath, QString *error) {
    if (server_.isListening()) {
        setError(error, QStringLiteral("debug bridge is already listening"));
        return false;
    }
    if (qEnvironmentVariable("DIVISI_DEV_BRIDGE") != QStringLiteral("1")) {
        setError(error, QStringLiteral("set DIVISI_DEV_BRIDGE=1 to enable the development bridge"));
        return false;
    }
    if (!window_ || window_->thread() != thread() || QThread::currentThread() != thread()) {
        setError(error, QStringLiteral("debug bridge and QQuickWindow must share the current GUI thread"));
        return false;
    }
    if (absoluteSocketPath.isEmpty() || !QFileInfo(absoluteSocketPath).isAbsolute()) {
        setError(error, QStringLiteral("--debug-socket must provide an absolute Unix socket path"));
        return false;
    }

    const QString path = QDir::cleanPath(absoluteSocketPath);
    const QFileInfo socketInfo(path);
    const QString directory = socketInfo.absolutePath();
    if (!validPrivateDirectory(directory, error)) return false;
    if (pathExistsWithoutFollowingLinks(path, error)) return false;

    server_.setSocketOptions(QLocalServer::UserAccessOption);
    if (!server_.listen(path)) {
        setError(error, QStringLiteral("cannot listen on debug socket %1: %2")
                             .arg(path, server_.errorString()));
        return false;
    }
#ifdef Q_OS_UNIX
    const QByteArray encoded = QFile::encodeName(path);
    if (::chmod(encoded.constData(), S_IRUSR | S_IWUSR) != 0) {
        const QString reason = QStringLiteral("cannot set debug socket mode 0600: %1").arg(path);
        server_.close();
        setError(error, reason);
        return false;
    }
    struct stat info {};
    if (::lstat(encoded.constData(), &info) != 0 || !S_ISSOCK(info.st_mode) ||
        info.st_uid != ::geteuid() || (info.st_mode & (S_IRWXG | S_IRWXO)) != 0) {
        server_.close();
        setError(error, QStringLiteral("debug socket failed private ownership/mode verification"));
        return false;
    }
#endif
    socketPath_ = path;
    return true;
}

void DebugBridge::close() {
    for (auto it = inputBuffers_.cbegin(); it != inputBuffers_.cend(); ++it) {
        if (it.key()) it.key()->disconnectFromServer();
    }
    inputBuffers_.clear();
    pressedButtons_.clear();
    if (server_.isListening()) server_.close();
    socketPath_.clear();
}

QString DebugBridge::socketPath() const {
    return socketPath_;
}

void DebugBridge::acceptConnections() {
    while (server_.hasPendingConnections()) {
        QLocalSocket *client = server_.nextPendingConnection();
        if (!client) continue;
        inputBuffers_.insert(client, {});
        connect(client, &QLocalSocket::readyRead, this, [this, client] { readClient(client); });
        connect(client, &QLocalSocket::disconnected, this, [this, client] {
            inputBuffers_.remove(client);
            pressedButtons_.remove(client);
            client->deleteLater();
        });
    }
}

void DebugBridge::readClient(QLocalSocket *client) {
    if (!client || !inputBuffers_.contains(client)) return;
    QByteArray &buffer = inputBuffers_[client];
    buffer.append(client->readAll());
    if (buffer.size() > maxLineBytes && !buffer.contains('\n')) {
        sendError(client, QJsonValue(), QStringLiteral("line_too_large"),
                  QStringLiteral("request line exceeds 1 MiB"));
        client->disconnectFromServer();
        return;
    }
    while (true) {
        const qsizetype newline = buffer.indexOf('\n');
        if (newline < 0) break;
        if (newline > maxLineBytes) {
            sendError(client, QJsonValue(), QStringLiteral("line_too_large"),
                      QStringLiteral("request line exceeds 1 MiB"));
            client->disconnectFromServer();
            return;
        }
        QByteArray line = buffer.left(newline);
        buffer.remove(0, newline + 1);
        if (line.endsWith('\r')) line.chop(1);
        if (!line.trimmed().isEmpty()) handleLine(client, line);
        if (!inputBuffers_.contains(client)) return;
    }
}

void DebugBridge::handleLine(QLocalSocket *client, const QByteArray &line) {
    QJsonParseError parseError{};
    const QJsonDocument document = QJsonDocument::fromJson(line, &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
        sendError(client, QJsonValue(), QStringLiteral("invalid_json"),
                  QStringLiteral("each newline-delimited request must be a JSON object"));
        return;
    }
    handleRequest(client, document.object());
}

void DebugBridge::sendResult(QLocalSocket *client, const QJsonValue &id,
                             const QJsonObject &result) {
    if (!client || client->state() == QLocalSocket::UnconnectedState) return;
    QJsonObject response{{QStringLiteral("id"), id}, {QStringLiteral("result"), result}};
    client->write(QJsonDocument(response).toJson(QJsonDocument::Compact) + '\n');
    client->flush();
}

void DebugBridge::sendError(QLocalSocket *client, const QJsonValue &id,
                            const QString &code, const QString &message) {
    if (!client || client->state() == QLocalSocket::UnconnectedState) return;
    QJsonObject response{{QStringLiteral("id"), id},
                         {QStringLiteral("error"), QJsonObject{{QStringLiteral("code"), code},
                                                               {QStringLiteral("message"), message}}}};
    client->write(QJsonDocument(response).toJson(QJsonDocument::Compact) + '\n');
    client->flush();
}

QQuickItem *DebugBridge::findItem(const QString &objectName) const {
    if (!window_ || objectName.isEmpty()) return nullptr;
    QQuickItem *root = window_->contentItem();
    if (!root) return nullptr;
    QList<QQuickItem *> pending{root};
    while (!pending.isEmpty()) {
        QQuickItem *item = pending.takeLast();
        if (item->objectName() == objectName) return item;
        const QList<QQuickItem *> children = item->childItems();
        for (auto it = children.crbegin(); it != children.crend(); ++it) pending.append(*it);
    }
    return nullptr;
}

QJsonObject DebugBridge::describeItem(const QQuickItem *item) const {
    if (!item) return {};
    const QRectF bounds = item->mapRectToScene(item->boundingRect());
    return {{QStringLiteral("objectName"), item->objectName()},
            {QStringLiteral("type"), QString::fromLatin1(item->metaObject()->className())},
            {QStringLiteral("visible"), item->isVisible()},
            {QStringLiteral("enabled"), item->isEnabled()},
            {QStringLiteral("opacity"), item->opacity()},
            {QStringLiteral("x"), item->x()},
            {QStringLiteral("y"), item->y()},
            {QStringLiteral("width"), item->width()},
            {QStringLiteral("height"), item->height()},
            {QStringLiteral("bounds"), QJsonObject{{QStringLiteral("x"), bounds.x()},
                                                    {QStringLiteral("y"), bounds.y()},
                                                    {QStringLiteral("width"), bounds.width()},
                                                    {QStringLiteral("height"), bounds.height()}}}};
}

bool DebugBridge::itemPoint(const QJsonObject &spec, QPoint *point, QString *error) const {
    const QString name = stringField(spec, QStringLiteral("objectName"));
    qreal x{};
    qreal y{};
    if (name.isEmpty()) {
        const QJsonValue xValue = spec.value(QStringLiteral("windowX"));
        const QJsonValue yValue = spec.value(QStringLiteral("windowY"));
        if (!xValue.isDouble() || !yValue.isDouble()) {
            setError(error, QStringLiteral("provide objectName with local x/y, or windowX/windowY"));
            return false;
        }
        x = xValue.toDouble();
        y = yValue.toDouble();
    } else {
        QQuickItem *item = findItem(name);
        if (!item) {
            setError(error, QStringLiteral("no QQuickItem named '%1'").arg(name));
            return false;
        }
        if (!item->isVisible() || !item->isEnabled()) {
            setError(error, QStringLiteral("target item is not visible and enabled: %1").arg(name));
            return false;
        }
        const QJsonValue xValue = spec.value(QStringLiteral("x"));
        const QJsonValue yValue = spec.value(QStringLiteral("y"));
        if (xValue.isUndefined() != yValue.isUndefined() ||
            (!xValue.isUndefined() && (!xValue.isDouble() || !yValue.isDouble()))) {
            setError(error, QStringLiteral("x and y must both be finite numbers"));
            return false;
        }
        QPointF local = item->boundingRect().center();
        if (!xValue.isUndefined()) local = QPointF(xValue.toDouble(), yValue.toDouble());
        if (!std::isfinite(local.x()) || !std::isfinite(local.y()) ||
            std::abs(local.x()) > 1000000 || std::abs(local.y()) > 1000000) {
            setError(error, QStringLiteral("item point is outside the supported finite range"));
            return false;
        }
        const QPointF scene = item->mapToScene(local);
        x = scene.x();
        y = scene.y();
    }
    if (!std::isfinite(x) || !std::isfinite(y) || std::abs(x) > 1000000 || std::abs(y) > 1000000) {
        setError(error, QStringLiteral("window point is outside the supported finite range"));
        return false;
    }
    *point = QPoint(qRound(x), qRound(y));
    return true;
}

QJsonObject DebugBridge::safeProperties(const QObject *object, const QStringList &requested,
                                        QString *error) const {
    if (!object) {
        setError(error, QStringLiteral("object is no longer available"));
        return {};
    }
    const QMetaObject *meta = object->metaObject();
    QStringList propertyNames = requested;
    if (propertyNames.isEmpty()) {
        propertyNames.reserve(meta->propertyCount());
        for (int index = 0; index < meta->propertyCount(); ++index)
            propertyNames.append(QString::fromLatin1(meta->property(index).name()));
    }

    QJsonObject values;
    for (const QString &name : propertyNames) {
        const QByteArray encodedName = name.toUtf8();
        const int index = meta->indexOfProperty(encodedName.constData());
        if (index < 0) {
            setError(error, QStringLiteral("'%1' is not a declared Q_PROPERTY").arg(name));
            return {};
        }
        const QMetaProperty property = meta->property(index);
        if (!property.isReadable()) {
            setError(error, QStringLiteral("Q_PROPERTY '%1' is not readable").arg(name));
            return {};
        }
        bool supported = false;
        const QJsonValue value = jsonScalar(property.read(object), &supported);
        if (!supported) {
            if (!requested.isEmpty()) {
                setError(error, QStringLiteral("Q_PROPERTY '%1' has a non-JSON value type")
                                     .arg(name));
                return {};
            }
            continue;
        }
        values.insert(name, value);
    }
    return values;
}

QJsonObject DebugBridge::controllerSnapshot() const {
    if (!controller_) return {};
    const QStringList transportNames{
        QStringLiteral("playing"), QStringLiteral("playheadQuarterNotes"),
        QStringLiteral("loopEnabled"), QStringLiteral("loopStartQuarterNotes"),
        QStringLiteral("loopEndQuarterNotes")};
    const QStringList revisionNames{
        QStringLiteral("projectName"), QStringLiteral("branchName"),
        QStringLiteral("revisionId"), QStringLiteral("dirty"), QStringLiteral("loading")};
    const QStringList meterNames{
        QStringLiteral("masterPeakLeft"), QStringLiteral("masterPeakRight"),
        QStringLiteral("trackPeaks"), QStringLiteral("parameterReadouts")};
    QJsonObject result;
    QString ignored;
    const QJsonObject transport = safeProperties(controller_, transportNames, &ignored);
    if (!transport.isEmpty()) result.insert(QStringLiteral("transport"), transport);
    ignored.clear();
    const QJsonObject revision = safeProperties(controller_, revisionNames, &ignored);
    if (!revision.isEmpty()) result.insert(QStringLiteral("project"), revision);
    ignored.clear();
    const QJsonObject meters = safeProperties(controller_, meterNames, &ignored);
    if (!meters.isEmpty()) result.insert(QStringLiteral("meters"), meters);
    ignored.clear();
    const QJsonObject capabilities = safeProperties(controller_, {QStringLiteral("capabilities")}, &ignored);
    if (!capabilities.isEmpty()) result.insert(QStringLiteral("capabilities"),
                                               capabilities.value(QStringLiteral("capabilities")));
    return result;
}

void DebugBridge::waitForFrame(QLocalSocket *client, const QJsonValue &id, int timeoutMs) {
    if (!window_) {
        sendError(client, id, QStringLiteral("window_unavailable"),
                  QStringLiteral("QQuickWindow is no longer available"));
        return;
    }
    const QPointer<QLocalSocket> guardedClient(client);
    const auto completed = std::make_shared<bool>(false);
    const auto connection = std::make_shared<QMetaObject::Connection>();
    *connection = connect(window_, &QQuickWindow::frameSwapped, this,
                          [this, guardedClient, id, completed, connection] {
        if (*completed) return;
        *completed = true;
        disconnect(*connection);
        if (guardedClient)
            sendResult(guardedClient, id,
                       {{QStringLiteral("frame"), static_cast<qint64>(frameNumber_)}});
    });
    QTimer::singleShot(timeoutMs, this, [this, guardedClient, id, completed, connection] {
        if (*completed) return;
        *completed = true;
        disconnect(*connection);
        if (guardedClient)
            sendError(guardedClient, id, QStringLiteral("frame_timeout"),
                      QStringLiteral("no QQuickWindow frame arrived before timeout"));
    });
    window_->requestUpdate();
}

void DebugBridge::handleRequest(QLocalSocket *client, const QJsonObject &request) {
    const QJsonValue id = request.value(QStringLiteral("id"));
    const QString op = stringField(request, QStringLiteral("op"));
    if (op.isEmpty()) {
        sendError(client, id, QStringLiteral("missing_op"), QStringLiteral("request requires string field 'op'"));
        return;
    }

    if (op == QStringLiteral("tree")) {
        QQuickItem *root = window_ ? window_->contentItem() : nullptr;
        const QString rootName = stringField(request, QStringLiteral("root"));
        if (!rootName.isEmpty()) {
            root = findItem(rootName);
            if (!root) {
                sendError(client, id, QStringLiteral("not_found"),
                          QStringLiteral("no QQuickItem named '%1'").arg(rootName));
                return;
            }
        }
        if (!root) {
            sendError(client, id, QStringLiteral("window_unavailable"),
                      QStringLiteral("QQuickWindow has no content item"));
            return;
        }
        const int requestedDepth = request.value(QStringLiteral("maxDepth")).toInt(12);
        const int depthLimit = qBound(1, requestedDepth, maxTreeDepth);
        int nodes = 0;
        bool truncated = false;
        std::function<QJsonObject(const QQuickItem *, int)> build =
            [&](const QQuickItem *item, int depth) -> QJsonObject {
            if (++nodes > maxTreeNodes) {
                truncated = true;
                return {};
            }
            QJsonObject value = describeItem(item);
            if (depth >= depthLimit) {
                if (!item->childItems().isEmpty()) truncated = true;
                return value;
            }
            QJsonArray children;
            for (QQuickItem *child : item->childItems()) {
                if (nodes >= maxTreeNodes) {
                    truncated = true;
                    break;
                }
                children.append(build(child, depth + 1));
            }
            value.insert(QStringLiteral("children"), children);
            return value;
        };
        const QJsonObject tree = build(root, 0);
        sendResult(client, id, {{QStringLiteral("tree"), tree},
                                {QStringLiteral("truncated"), truncated}});
        return;
    }

    if (op == QStringLiteral("objectName") || op == QStringLiteral("bounds")) {
        const QString name = stringField(request, QStringLiteral("objectName"));
        QQuickItem *item = findItem(name);
        if (!item) {
            sendError(client, id, QStringLiteral("not_found"),
                      QStringLiteral("no QQuickItem named '%1'").arg(name));
            return;
        }
        sendResult(client, id, describeItem(item));
        return;
    }

    if (op == QStringLiteral("read")) {
        const QString name = stringField(request, QStringLiteral("objectName"));
        QQuickItem *item = findItem(name);
        if (!item) {
            sendError(client, id, QStringLiteral("not_found"),
                      QStringLiteral("no QQuickItem named '%1'").arg(name));
            return;
        }
        QStringList properties;
        if (request.contains(QStringLiteral("properties"))) {
            const QJsonValue requested = request.value(QStringLiteral("properties"));
            if (!requested.isArray()) {
                sendError(client, id, QStringLiteral("invalid_params"),
                          QStringLiteral("properties must be an array of Q_PROPERTY names"));
                return;
            }
            const auto names = requested.toArray();
            for (const auto& property : names) {
                if (!property.isString()) {
                    sendError(client, id, QStringLiteral("invalid_params"),
                              QStringLiteral("each property name must be a string"));
                    return;
                }
                properties.append(property.toString());
            }
        }
        QString error;
        const QJsonObject values = safeProperties(item, properties, &error);
        if (!error.isEmpty()) {
            sendError(client, id, QStringLiteral("invalid_property"), error);
            return;
        }
        sendResult(client, id, {{QStringLiteral("objectName"), name},
                                {QStringLiteral("values"), values}});
        return;
    }

    if (op == QStringLiteral("stats")) {
        QJsonObject stats{{QStringLiteral("controller"), controllerSnapshot()},
                          {QStringLiteral("frame"), static_cast<qint64>(frameNumber_)}};
        if (request.value(QStringLiteral("audioWorkspace")).toBool(false)) {
            QJsonObject audioWorkspace;
            if (controller_) {
                const QStringList names{QStringLiteral("audioRecording"), QStringLiteral("audioBake"),
                                        QStringLiteral("trackFreeze"), QStringLiteral("liveGraphStatus")};
                for (const QString &name : names) {
                    const int index = controller_->metaObject()->indexOfProperty(name.toUtf8().constData());
                    if (index < 0 ||
                        controller_->metaObject()->property(index).metaType().id() != QMetaType::QJsonObject)
                        continue;
                    QString ignored;
                    const QJsonValue value = safeProperties(controller_, {name}, &ignored).value(name);
                    if (value.isObject()) audioWorkspace.insert(name, value);
                }
            }
            stats.insert(QStringLiteral("audioWorkspace"), audioWorkspace);
        }
        if (callbacks_.engineStats) {
            try {
                stats.insert(QStringLiteral("engine"), callbacks_.engineStats());
            } catch (const std::exception &exception) {
                stats.insert(QStringLiteral("engineError"), QString::fromUtf8(exception.what()));
            } catch (...) {
                stats.insert(QStringLiteral("engineError"), QStringLiteral("engine snapshot failed"));
            }
        }
        sendResult(client, id, stats);
        return;
    }

    if (op == QStringLiteral("waitFrame")) {
        const int timeout = qBound(1, request.value(QStringLiteral("timeoutMs")).toInt(1500), 10000);
        waitForFrame(client, id, timeout);
        return;
    }
    if (op == QStringLiteral("screenshot")) {
        if (!window_) {
            sendError(client, id, QStringLiteral("window_unavailable"),
                      QStringLiteral("QQuickWindow is no longer available"));
            return;
        }
        const QImage image = window_->grabWindow();
        if (image.isNull()) {
            sendError(client, id, QStringLiteral("screenshot_failed"),
                      QStringLiteral("QQuickWindow did not provide a rendered image"));
            return;
        }
        QByteArray png;
        QBuffer buffer(&png);
        if (!buffer.open(QIODevice::WriteOnly) || !image.save(&buffer, "PNG")) {
            sendError(client, id, QStringLiteral("screenshot_failed"),
                      QStringLiteral("could not encode QQuickWindow image as PNG"));
            return;
        }
        sendResult(client, id, {{QStringLiteral("frame"), static_cast<qint64>(frameNumber_)},
                                {QStringLiteral("width"), image.width()},
                                {QStringLiteral("height"), image.height()},
                                {QStringLiteral("encoding"), QStringLiteral("png-base64")},
                                {QStringLiteral("image"), QString::fromLatin1(png.toBase64())}});
        return;
    }

    if (op == QStringLiteral("click") || op == QStringLiteral("doubleClick") ||
        op == QStringLiteral("mousePress") || op == QStringLiteral("mouseMove") ||
        op == QStringLiteral("mouseRelease")) {
        if (!window_) {
            sendError(client, id, QStringLiteral("window_unavailable"),
                      QStringLiteral("QQuickWindow is no longer available"));
            return;
        }
        QPoint point;
        QString pointError;
        if (!itemPoint(request, &point, &pointError)) {
            sendError(client, id, QStringLiteral("invalid_target"), pointError);
            return;
        }
        bool modifiersOk = false;
        const Qt::KeyboardModifiers modifiers = keyboardModifiers(request.value(QStringLiteral("modifiers")),
                                                                   &modifiersOk);
        if (!modifiersOk) {
            sendError(client, id, QStringLiteral("invalid_params"), QStringLiteral("invalid keyboard modifiers"));
            return;
        }
        bool buttonOk = false;
        Qt::MouseButton button = mouseButton(request.value(QStringLiteral("button")), &buttonOk);
        if (!request.contains(QStringLiteral("button")) &&
            op == QStringLiteral("mouseRelease") && pressedButtons_.contains(client)) {
            button = pressedButtons_.value(client);
            buttonOk = true;
        }
        if (!request.contains(QStringLiteral("button")) &&
            (op == QStringLiteral("click") || op == QStringLiteral("doubleClick") ||
             op == QStringLiteral("mousePress"))) {
            button = Qt::LeftButton;
            buttonOk = true;
        }
        if (op != QStringLiteral("mouseMove") && (!buttonOk || button == Qt::NoButton)) {
            sendError(client, id, QStringLiteral("invalid_params"),
                      QStringLiteral("button must be left, right, or middle"));
            return;
        }
        if (op == QStringLiteral("click")) {
            QTest::mouseClick(window_, button, modifiers, point);
        } else if (op == QStringLiteral("doubleClick")) {
            QTest::mouseDClick(window_, button, modifiers, point);
        } else if (op == QStringLiteral("mousePress")) {
            if (pressedButtons_.contains(client)) {
                sendError(client, id, QStringLiteral("button_already_pressed"),
                          QStringLiteral("release the current mouse button before pressing again"));
                return;
            }
            pressedButtons_.insert(client, button);
            QTest::mousePress(window_, button, modifiers, point);
        } else if (op == QStringLiteral("mouseMove")) {
            QTest::mouseMove(window_, point, 0);
        } else {
            if (!pressedButtons_.contains(client) || pressedButtons_.value(client) != button) {
                sendError(client, id, QStringLiteral("no_matching_press"),
                          QStringLiteral("mouseRelease requires a matching mousePress"));
                return;
            }
            QTest::mouseRelease(window_, button, modifiers, point);
            pressedButtons_.remove(client);
        }
        sendResult(client, id, {{QStringLiteral("sent"), op}});
        return;
    }

    if (op == QStringLiteral("drag")) {
        if (!window_) {
            sendError(client, id, QStringLiteral("window_unavailable"),
                      QStringLiteral("QQuickWindow is no longer available"));
            return;
        }
        QPoint from;
        QPoint to;
        QString pointError;
        if (!request.value(QStringLiteral("from")).isObject() ||
            !request.value(QStringLiteral("to")).isObject() ||
            !itemPoint(request.value(QStringLiteral("from")).toObject(), &from, &pointError) ||
            !itemPoint(request.value(QStringLiteral("to")).toObject(), &to, &pointError)) {
            sendError(client, id, QStringLiteral("invalid_target"),
                      pointError.isEmpty() ? QStringLiteral("drag requires from/to item points") : pointError);
            return;
        }
        if (pressedButtons_.contains(client)) {
            sendError(client, id, QStringLiteral("button_already_pressed"),
                      QStringLiteral("release the current mouse button before dragging"));
            return;
        }
        bool modifiersOk = false;
        const Qt::KeyboardModifiers modifiers = keyboardModifiers(request.value(QStringLiteral("modifiers")),
                                                                   &modifiersOk);
        if (!modifiersOk) {
            sendError(client, id, QStringLiteral("invalid_params"), QStringLiteral("invalid keyboard modifiers"));
            return;
        }
        bool buttonOk = false;
        Qt::MouseButton button = request.contains(QStringLiteral("button"))
            ? mouseButton(request.value(QStringLiteral("button")), &buttonOk)
            : Qt::LeftButton;
        if (!request.contains(QStringLiteral("button"))) buttonOk = true;
        if (!buttonOk || button == Qt::NoButton) {
            sendError(client, id, QStringLiteral("invalid_params"),
                      QStringLiteral("button must be left, right, or middle"));
            return;
        }
        const int moveSteps = qBound(1, request.value(QStringLiteral("steps")).toInt(4), 64);
        QTest::mousePress(window_, button, modifiers, from);
        for (int step = 1; step <= moveSteps; ++step) {
            const qreal ratio = static_cast<qreal>(step) / moveSteps;
            const QPoint position(qRound(from.x() + (to.x() - from.x()) * ratio),
                                  qRound(from.y() + (to.y() - from.y()) * ratio));
            QTest::mouseMove(window_, position, 2);
        }
        QTest::mouseRelease(window_, button, modifiers, to);
        sendResult(client, id, {{QStringLiteral("sent"), QStringLiteral("drag")},
                                {QStringLiteral("steps"), moveSteps}});
        return;
    }

    if (op == QStringLiteral("key")) {
        if (!window_) {
            sendError(client, id, QStringLiteral("window_unavailable"),
                      QStringLiteral("QQuickWindow is no longer available"));
            return;
        }
        const QString name = stringField(request, QStringLiteral("objectName"));
        QQuickItem *item = findItem(name);
        if (!item || !item->isVisible() || !item->isEnabled()) {
            sendError(client, id, QStringLiteral("invalid_target"),
                      QStringLiteral("key target must be a visible, enabled QQuickItem"));
            return;
        }
        item->forceActiveFocus(Qt::OtherFocusReason);
        bool modifiersOk = false;
        Qt::KeyboardModifiers modifiers = keyboardModifiers(request.value(QStringLiteral("modifiers")),
                                                            &modifiersOk);
        if (!modifiersOk) {
            sendError(client, id, QStringLiteral("invalid_params"), QStringLiteral("invalid keyboard modifiers"));
            return;
        }
        const QJsonValue textValue = request.value(QStringLiteral("text"));
        if (textValue.isString()) {
            const QString text = textValue.toString();
            if (text.size() > 4096) {
                sendError(client, id, QStringLiteral("invalid_params"),
                          QStringLiteral("text input exceeds 4096 UTF-16 code units"));
                return;
            }
            qsizetype characters = 0;
            for (qsizetype offset = 0; offset < text.size(); ++characters) {
                qsizetype length = 1;
                if (text.at(offset).isHighSurrogate() && offset + 1 < text.size() &&
                    text.at(offset + 1).isLowSurrogate()) length = 2;
                QTest::sendKeyEvent(QTest::Click, window_, Qt::Key_unknown,
                                    text.mid(offset, length), modifiers);
                offset += length;
            }
            sendResult(client, id, {{QStringLiteral("sent"), QStringLiteral("text")},
                                    {QStringLiteral("characters"), static_cast<qint64>(characters)}});
            return;
        }
        if (request.contains(QStringLiteral("text"))) {
            sendError(client, id, QStringLiteral("invalid_params"), QStringLiteral("text must be a string"));
            return;
        }
        Qt::Key key = Qt::Key_unknown;
        if (!parseKey(request.value(QStringLiteral("key")), &key, &modifiers)) {
            sendError(client, id, QStringLiteral("invalid_params"),
                      QStringLiteral("key must be a Qt key name/code or text must be provided"));
            return;
        }
        QTest::keyClick(window_, key, modifiers);
        sendResult(client, id, {{QStringLiteral("sent"), QStringLiteral("key")},
                                {QStringLiteral("key"), static_cast<int>(key)}});
        return;
    }

    sendError(client, id, QStringLiteral("unknown_op"),
              QStringLiteral("unsupported debug bridge operation '%1'").arg(op));
}

} // namespace divisi::desktop::debug
