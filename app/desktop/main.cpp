#include "studio_controller.hpp"
#include "timeline/timeline_qml.hpp"

#include <divisi/gateway.hpp>

#ifdef DIVISI_DEV_BRIDGE
#include "debug/debug_bridge.hpp"
#endif

#include <QCommandLineOption>
#include <QCommandLineParser>
#include <QDebug>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QIcon>
#include <QQmlApplicationEngine>
#include <QQuickWindow>
#include <QUrl>
#include <QVariant>

#include <cstdlib>
#include <filesystem>
#include <memory>
#include <utility>

int main(int argc, char* argv[]) {
    QGuiApplication app(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("Divisi"));
    QCoreApplication::setOrganizationName(QStringLiteral("Divisi"));
    QCoreApplication::setApplicationVersion(QStringLiteral("0.1.0"));
    QGuiApplication::setWindowIcon(QIcon(QStringLiteral(":/app/desktop/qml/divisi.svg")));

    QCommandLineParser parser;
    parser.setApplicationDescription(QStringLiteral("Divisi 原生音频工作站"));
    parser.addHelpOption();
    parser.addVersionOption();
    const QCommandLineOption demoOption(QStringLiteral("demo"),
                                       QStringLiteral("打开可编辑的 Divisi 示例工程"));
    const QCommandLineOption projectOption({QStringLiteral("p"), QStringLiteral("project")},
                                          QStringLiteral("打开已有工程目录"),
                                          QStringLiteral("path"));
    const QCommandLineOption noAudioOption(QStringLiteral("no-audio"),
                                           QStringLiteral("不连接音频设备（隔离 GUI 模式）"));
    const QCommandLineOption socketOption(QStringLiteral("socket"),
                                          QStringLiteral("启用本地工程网关，指定私有运行时目录"),
                                          QStringLiteral("runtime-directory"));
    parser.addOption(demoOption);
    parser.addOption(projectOption);
    parser.addOption(noAudioOption);
    parser.addOption(socketOption);
#ifdef DIVISI_DEV_BRIDGE
    const QCommandLineOption debugSocketOption(QStringLiteral("debug-socket"),
                                               QStringLiteral("启用开发用只读 Debug Bridge"),
                                               QStringLiteral("absolute-socket-path"));
    parser.addOption(debugSocketOption);
#endif
    parser.process(app);
#ifdef DIVISI_DEV_BRIDGE
    if (parser.isSet(debugSocketOption) && qEnvironmentVariable("DIVISI_DEV_BRIDGE") != QStringLiteral("1")) {
        qCritical().noquote() << QStringLiteral("Debug Bridge 需要 DIVISI_DEV_BRIDGE=1");
        return EXIT_FAILURE;
    }
#endif

    if (parser.isSet(demoOption) && parser.isSet(projectOption)) {
        qCritical().noquote() << QStringLiteral("--demo 与 --project 不能同时使用");
        return EXIT_FAILURE;
    }

    divisi::desktop::LaunchOptions options;
    options.demo = parser.isSet(demoOption);
    options.audio = !parser.isSet(noAudioOption);
    if (parser.isSet(projectOption)) options.projectPath = parser.value(projectOption);
    if (parser.isSet(socketOption)) {
        options.gatewayRuntimeDirectory = QFileInfo(parser.value(socketOption)).absoluteFilePath();
    }
#ifdef DIVISI_DEV_BRIDGE
    if (parser.isSet(debugSocketOption)) {
        options.debugSocketPath = QFileInfo(parser.value(debugSocketOption)).absoluteFilePath();
    }
#endif
    const QString gatewayRuntimeDirectory = options.gatewayRuntimeDirectory;
    const QString debugSocketPath = options.debugSocketPath;

    divisi::desktop::registerTimelineTypes();
    divisi::desktop::StudioController controller(std::move(options));
    QQmlApplicationEngine engine;
    engine.setInitialProperties({{QStringLiteral("studio"), QVariant::fromValue(&controller)}});
    engine.load(QUrl(QStringLiteral("qrc:/app/desktop/qml/Main.qml")));
    if (engine.rootObjects().isEmpty()) {
        qCritical().noquote() << QStringLiteral("无法加载 Divisi 桌面界面资源");
        return EXIT_FAILURE;
    }

    auto gateway = std::make_shared<std::unique_ptr<divisi::LocalGateway>>();
#ifdef DIVISI_DEV_BRIDGE
    std::unique_ptr<divisi::desktop::debug::DebugBridge> debugBridge;
#endif
    auto* controllerPtr = &controller;
    const auto startGateway = [controllerPtr, gateway, gatewayRuntimeDirectory] {
        if (*gateway || gatewayRuntimeDirectory.isEmpty() || controllerPtr->projectPath().isEmpty()) return;
        try {
            const QByteArray runtimeBytes = QFile::encodeName(gatewayRuntimeDirectory);
            divisi::GatewayOptions gatewayOptions;
            gatewayOptions.runtimeDirectory = std::filesystem::path(
                std::string(runtimeBytes.constData(), static_cast<std::size_t>(runtimeBytes.size())));
            gatewayOptions.capabilities = divisi::GatewayCapabilities{true, true, true, true};
            gatewayOptions.observationsAvailable = true;
            *gateway = divisi::LocalGateway::start(std::move(gatewayOptions),
                [controllerPtr](nlohmann::json request, divisi::ClientContext client,
                                std::stop_token stopToken, divisi::GatewayCompletion completion) {
                    controllerPtr->dispatchGatewayRequest(std::move(request), std::move(client),
                                                          std::move(stopToken), std::move(completion));
                });
            qInfo().noquote() << QStringLiteral("本地工程网关：%1")
                .arg(QString::fromStdString((*gateway)->socketPath().string()));
        } catch (const std::exception& error) {
            controllerPtr->reportHostError(QStringLiteral("无法启动本地网关：%1").arg(QString::fromUtf8(error.what())));
        }
    };
    QObject::connect(&controller, &divisi::desktop::StudioController::projectChanged,
                     &app, startGateway);
    controller.start();


#ifdef DIVISI_DEV_BRIDGE
    if (!debugSocketPath.isEmpty()) {
        auto* window = qobject_cast<QQuickWindow*>(engine.rootObjects().constFirst());
        if (!window) {
            controller.reportHostError(QStringLiteral("Debug Bridge 需要可用的 QQuickWindow"));
        } else {
            divisi::desktop::debug::DebugBridgeCallbacks callbacks;
            callbacks.engineStats = [controllerPtr] { return controllerPtr->engineStats(); };
            debugBridge = std::make_unique<divisi::desktop::debug::DebugBridge>(
                window, &controller, std::move(callbacks));
            QString error;
            if (!debugBridge->listen(debugSocketPath, &error)) {
                controller.reportHostError(QStringLiteral("无法启动 Debug Bridge：%1").arg(error));
                debugBridge.reset();
            }
        }
    }
#endif

    const int result = app.exec();
#ifdef DIVISI_DEV_BRIDGE
    if (debugBridge) debugBridge->close();
#endif
    if (*gateway) (*gateway)->stop();
    return result;
}
