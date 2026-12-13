#include "../../app/desktop/debug/debug_bridge.hpp"

#include <QFile>
#include <QElapsedTimer>
#include <QCoreApplication>
#include <QGuiApplication>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSGRendererInterface>
#include <QTest>
#include <QTimer>
#include <QUrl>

#include <atomic>
#include <cstdio>

#ifdef Q_OS_UNIX
#include <sys/stat.h>
#endif

using divisi::desktop::debug::DebugBridge;
using divisi::desktop::debug::DebugBridgeCallbacks;

int main(int argc, char *argv[]) {
    QQuickWindow::setGraphicsApi(QSGRendererInterface::Software);
    QGuiApplication app(argc, argv);
    if (argc != 2) {
        std::fprintf(stderr, "usage: bridge_fixture ABSOLUTE_SOCKET_PATH\n");
        return 2;
    }

    QQmlEngine engine;
    QQmlComponent component(&engine);
    component.setData(R"QML(
import QtQuick
Rectangle {
    id: root
    objectName: "timelineCanvas"
    x: 20
    y: 20
    width: 300
    height: 180
    color: "#20252b"
    focus: true
    property int clickCount: 0
    property int doubleClickCount: 0
    property int keyCount: 0
    property bool playing: true
    property double playheadQuarterNotes: 24
    property bool loopEnabled: false
    property double loopStartQuarterNotes: 0
    property double loopEndQuarterNotes: 16
    property string projectName: "中文示例工程"

    Text {
        objectName: "label.zh"
        x: 12
        y: 12
        text: "编曲视图 · 节拍"
        color: "white"
        font.pixelSize: 18
    }
    TextInput {
        objectName: "textInput.zh"
        x: 12
        y: 68
        width: 240
        height: 32
        color: "white"
        font.pixelSize: 16
    }
    MouseArea {
        objectName: "mouseTarget"
        anchors.fill: parent
        drag.target: root
        onClicked: root.clickCount += 1
        onDoubleClicked: root.doubleClickCount += 1
    }
    Keys.onPressed: event => {
        root.keyCount += 1
        event.accepted = true
    }
}
)QML", QUrl(QStringLiteral("inmemory:debug-bridge.qml")));
    QElapsedTimer loadTimer;
    loadTimer.start();
    while (component.isLoading() && loadTimer.elapsed() < 5000) QTest::qWait(10);
    if (component.status() != QQmlComponent::Ready) {
        for (const QQmlError &error : component.errors())
            std::fprintf(stderr, "%s\n", qPrintable(error.toString()));
        return 1;
    }
    QObject *created = component.create();
    if (!created) {
        for (const QQmlError &error : component.errors())
            std::fprintf(stderr, "%s\n", qPrintable(error.toString()));
        return 1;
    }
    auto *root = qobject_cast<QQuickItem *>(created);
    if (!root) {
        std::fprintf(stderr, "QML fixture root is not a QQuickItem\n");
        delete created;
        return 1;
    }

    QQuickWindow window;
    window.resize(480, 320);
    root->setParent(&window);
    root->setParentItem(window.contentItem());
    window.show();
    if (!QTest::qWaitForWindowExposed(&window, 5000)) {
        std::fprintf(stderr, "test QQuickWindow did not become exposed\n");
        return 1;
    }

    std::atomic<quint64> presentedFrames{};
    QObject::connect(&window, &QQuickWindow::frameSwapped, &window,
                     [&presentedFrames] { ++presentedFrames; });
    DebugBridgeCallbacks callbacks;
    callbacks.engineStats = [&presentedFrames] {
        return QJsonObject{{QStringLiteral("framesPresented"),
                            static_cast<qint64>(presentedFrames.load())}};
    };
    DebugBridge bridge(&window, root, std::move(callbacks));
    QString error;
    if (!bridge.listen(QString::fromLocal8Bit(argv[1]), &error)) {
        std::fprintf(stderr, "could not start debug bridge: %s\n", qPrintable(error));
        return 1;
    }

    // Starting a second bridge at the occupied path must fail without unlinking it.
    DebugBridge collision(&window, root);
    QString collisionError;
    if (collision.listen(bridge.socketPath(), &collisionError)) {
        std::fprintf(stderr, "duplicate socket unexpectedly accepted\n");
        return 1;
    }
    const QByteArray socketName = QFile::encodeName(bridge.socketPath());
    struct stat socketInfo {};
    if (::lstat(socketName.constData(), &socketInfo) != 0 || !S_ISSOCK(socketInfo.st_mode) ||
        (socketInfo.st_mode & 0777) != 0600) {
        std::fprintf(stderr, "duplicate start removed or weakened the first bridge socket\n");
        return 1;
    }

    QTimer::singleShot(10000, &app, &QCoreApplication::quit);
    return app.exec();
}
