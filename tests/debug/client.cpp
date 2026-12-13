#include <QCoreApplication>
#include <QElapsedTimer>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalSocket>
#include <QThread>

#include <cstdio>

namespace {

[[noreturn]] void fail(const QString &message) {
    std::fprintf(stderr, "debug bridge client: %s\n", qPrintable(message));
    std::exit(1);
}

void require(bool condition, const QString &message) {
    if (!condition) fail(message);
}

class Client final {
public:
    explicit Client(const QString &path) {
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < 5000) {
            socket_.connectToServer(path);
            if (socket_.waitForConnected(100)) return;
            socket_.abort();
            QThread::msleep(25);
        }
        fail(QStringLiteral("could not connect to %1: %2").arg(path, socket_.errorString()));
    }

    QJsonObject request(const QString &op, const QJsonObject &arguments = {}) {
        const int id = ++nextId_;
        QJsonObject request = arguments;
        request.insert(QStringLiteral("id"), id);
        request.insert(QStringLiteral("op"), op);
        QByteArray bytes = QJsonDocument(request).toJson(QJsonDocument::Compact);
        bytes.append('\n');
        if (socket_.write(bytes) != bytes.size() || !socket_.waitForBytesWritten(5000))
            fail(QStringLiteral("failed to write %1 request: %2").arg(op, socket_.errorString()));
        QByteArray line;
        while (!socket_.canReadLine()) {
            if (!socket_.waitForReadyRead(5000))
                fail(QStringLiteral("timed out waiting for %1 response: %2").arg(op, socket_.errorString()));
        }
        line = socket_.readLine();
        QJsonParseError parseError{};
        const QJsonDocument response = QJsonDocument::fromJson(line, &parseError);
        if (parseError.error != QJsonParseError::NoError || !response.isObject())
            fail(QStringLiteral("invalid JSON response for %1").arg(op));
        const QJsonObject object = response.object();
        require(object.value(QStringLiteral("id")).toInt(-1) == id,
                QStringLiteral("response id mismatch for %1").arg(op));
        return object;
    }

private:
    QLocalSocket socket_;
    int nextId_{};
};

bool treeHasName(const QJsonObject &node, const QString &name) {
    if (node.value(QStringLiteral("objectName")).toString() == name) return true;
    for (const QJsonValue &child : node.value(QStringLiteral("children")).toArray())
        if (treeHasName(child.toObject(), name)) return true;
    return false;
}

QJsonObject successfulResult(const QJsonObject &response, const QString &operation) {
    if (response.contains(QStringLiteral("error")))
        fail(QStringLiteral("%1 returned error: %2")
                 .arg(operation, response.value(QStringLiteral("error")).toObject()
                                      .value(QStringLiteral("message")).toString()));
    require(response.value(QStringLiteral("result")).isObject(),
            QStringLiteral("%1 response has no result object").arg(operation));
    return response.value(QStringLiteral("result")).toObject();
}

QJsonObject readProperties(Client &client, const QString &objectName,
                           const QJsonArray &properties) {
    return successfulResult(client.request(QStringLiteral("read"),
        {{QStringLiteral("objectName"), objectName},
         {QStringLiteral("properties"), properties}}), QStringLiteral("read"))
        .value(QStringLiteral("values")).toObject();
}

} // namespace

int main(int argc, char *argv[]) {
    QCoreApplication app(argc, argv);
    if (argc != 2) {
        std::fprintf(stderr, "usage: debug_bridge_client SOCKET_PATH\n");
        return 2;
    }
    Client client(QString::fromLocal8Bit(argv[1]));

    const QJsonObject tree = successfulResult(
        client.request(QStringLiteral("tree")), QStringLiteral("tree"));
    const QJsonObject root = tree.value(QStringLiteral("tree")).toObject();
    require(treeHasName(root, QStringLiteral("timelineCanvas")),
            QStringLiteral("tree omitted timelineCanvas"));
    require(treeHasName(root, QStringLiteral("label.zh")),
            QStringLiteral("tree omitted Chinese label object"));

    const QJsonObject item = successfulResult(client.request(QStringLiteral("objectName"),
        {{QStringLiteral("objectName"), QStringLiteral("timelineCanvas")}}),
        QStringLiteral("objectName"));
    require(item.value(QStringLiteral("objectName")).toString() == QStringLiteral("timelineCanvas"),
            QStringLiteral("objectName query returned a different item"));

    const QJsonObject bounds = successfulResult(client.request(QStringLiteral("bounds"),
        {{QStringLiteral("objectName"), QStringLiteral("timelineCanvas")}}),
        QStringLiteral("bounds"));
    require(bounds.value(QStringLiteral("visible")).toBool(), QStringLiteral("fixture item is not visible"));
    require(bounds.value(QStringLiteral("bounds")).toObject().value(QStringLiteral("width")).toDouble() == 300,
            QStringLiteral("unexpected item bounds"));

    const QJsonObject text = readProperties(client, QStringLiteral("label.zh"),
                                             {QStringLiteral("text")});
    require(text.value(QStringLiteral("text")).toString() == QStringLiteral("编曲视图 · 节拍"),
            QStringLiteral("Chinese Q_PROPERTY did not survive UTF-8 JSON transport"));

    QJsonObject click = successfulResult(client.request(QStringLiteral("click"),
        {{QStringLiteral("objectName"), QStringLiteral("timelineCanvas")}}), QStringLiteral("click"));
    require(click.value(QStringLiteral("sent")).toString() == QStringLiteral("click"),
            QStringLiteral("click was not sent"));
    require(readProperties(client, QStringLiteral("timelineCanvas"),
                           {QStringLiteral("clickCount")}).value(QStringLiteral("clickCount")).toInt() == 1,
            QStringLiteral("actual QTest click did not reach the QML MouseArea"));

    successfulResult(client.request(QStringLiteral("doubleClick"),
        {{QStringLiteral("objectName"), QStringLiteral("timelineCanvas")}}), QStringLiteral("doubleClick"));
    require(readProperties(client, QStringLiteral("timelineCanvas"),
                           {QStringLiteral("doubleClickCount")})
                .value(QStringLiteral("doubleClickCount")).toInt() >= 1,
            QStringLiteral("actual QTest double-click did not reach the QML MouseArea"));

    const QJsonObject initialBounds = bounds.value(QStringLiteral("bounds")).toObject();
    successfulResult(client.request(QStringLiteral("drag"),
        {{QStringLiteral("from"), QJsonObject{{QStringLiteral("objectName"), QStringLiteral("timelineCanvas")},
                                              {QStringLiteral("x"), 40}, {QStringLiteral("y"), 40}}},
         {QStringLiteral("to"), QJsonObject{{QStringLiteral("objectName"), QStringLiteral("timelineCanvas")},
                                            {QStringLiteral("x"), 140}, {QStringLiteral("y"), 100}}},
         {QStringLiteral("steps"), 5}}), QStringLiteral("drag"));

    const QJsonObject afterDrag = successfulResult(client.request(QStringLiteral("bounds"),
        {{QStringLiteral("objectName"), QStringLiteral("timelineCanvas")}}), QStringLiteral("bounds"));
    const QJsonObject movedBounds = afterDrag.value(QStringLiteral("bounds")).toObject();
    require(movedBounds.value(QStringLiteral("x")).toDouble() != initialBounds.value(QStringLiteral("x")).toDouble() ||
            movedBounds.value(QStringLiteral("y")).toDouble() != initialBounds.value(QStringLiteral("y")).toDouble(),
            QStringLiteral("QTest drag did not move the QML item"));
    successfulResult(client.request(QStringLiteral("mousePress"),
        {{QStringLiteral("objectName"), QStringLiteral("timelineCanvas")},
         {QStringLiteral("x"), 35}, {QStringLiteral("y"), 35}}), QStringLiteral("mousePress"));
    for (int step = 1; step <= 4; ++step) {
        const double progress = static_cast<double>(step) / 4.0;
        successfulResult(client.request(QStringLiteral("mouseMove"),
            {{QStringLiteral("windowX"), movedBounds.value(QStringLiteral("x")).toDouble() + 35 + 75 * progress},
             {QStringLiteral("windowY"), movedBounds.value(QStringLiteral("y")).toDouble() + 35 + 45 * progress}}),
            QStringLiteral("mouseMove"));
    }
    successfulResult(client.request(QStringLiteral("mouseRelease"),
        {{QStringLiteral("windowX"), movedBounds.value(QStringLiteral("x")).toDouble() + 110},
         {QStringLiteral("windowY"), movedBounds.value(QStringLiteral("y")).toDouble() + 80}}),
        QStringLiteral("mouseRelease"));
    const QJsonObject afterManualMove = successfulResult(client.request(QStringLiteral("bounds"),
        {{QStringLiteral("objectName"), QStringLiteral("timelineCanvas")}}), QStringLiteral("bounds"));
    const QJsonObject manuallyMovedBounds = afterManualMove.value(QStringLiteral("bounds")).toObject();
    require(manuallyMovedBounds.value(QStringLiteral("x")).toDouble() != movedBounds.value(QStringLiteral("x")).toDouble() ||
            manuallyMovedBounds.value(QStringLiteral("y")).toDouble() != movedBounds.value(QStringLiteral("y")).toDouble(),
            QStringLiteral("separate press-move-release QTest sequence did not move the QML item"));

    successfulResult(client.request(QStringLiteral("key"),
        {{QStringLiteral("objectName"), QStringLiteral("timelineCanvas")},
         {QStringLiteral("key"), QStringLiteral("Space")}}), QStringLiteral("key"));
    require(readProperties(client, QStringLiteral("timelineCanvas"),
                           {QStringLiteral("keyCount")}).value(QStringLiteral("keyCount")).toInt() == 1,
            QStringLiteral("actual QTest key input did not reach the focused QML item"));

    const QString chineseInput = QStringLiteral("节拍输入");
    successfulResult(client.request(QStringLiteral("key"),
        {{QStringLiteral("objectName"), QStringLiteral("textInput.zh")},
         {QStringLiteral("text"), chineseInput}}), QStringLiteral("Chinese key text"));
    require(readProperties(client, QStringLiteral("textInput.zh"), {QStringLiteral("text")})
                .value(QStringLiteral("text")).toString() == chineseInput,
            QStringLiteral("QTest UTF-8 text event did not reach the QML TextInput"));
    successfulResult(client.request(QStringLiteral("waitFrame"),
        {{QStringLiteral("timeoutMs"), 3000}}), QStringLiteral("waitFrame"));
    const QJsonObject screenshot = successfulResult(client.request(QStringLiteral("screenshot"),
        {{QStringLiteral("timeoutMs"), 3000}}), QStringLiteral("screenshot"));
    require(screenshot.value(QStringLiteral("encoding")).toString() == QStringLiteral("png-base64") &&
            !screenshot.value(QStringLiteral("image")).toString().isEmpty(),
            QStringLiteral("QQuickWindow screenshot missing PNG data"));

    const QJsonObject stats = successfulResult(client.request(QStringLiteral("stats")), QStringLiteral("stats"));
    require(stats.value(QStringLiteral("controller")).toObject()
                .value(QStringLiteral("transport")).toObject()
                .value(QStringLiteral("playing")).toBool(),
            QStringLiteral("controller transport snapshot was not included"));
    require(stats.value(QStringLiteral("engine")).toObject()
                .value(QStringLiteral("framesPresented")).toDouble() > 0,
            QStringLiteral("engine snapshot callback was not included"));

    const QJsonObject deniedWrite = client.request(QStringLiteral("write"),
        {{QStringLiteral("objectName"), QStringLiteral("timelineCanvas")},
         {QStringLiteral("property"), QStringLiteral("clickCount")},
         {QStringLiteral("value"), 99}});
    require(deniedWrite.value(QStringLiteral("error")).toObject()
                .value(QStringLiteral("code")).toString() == QStringLiteral("unknown_op"),
            QStringLiteral("bridge accepted or mishandled a property write"));

    std::puts("debug bridge Xvfb test passed (UTF-8 Chinese, read-only inspection, QTest input, frame capture)");
    return 0;
}
