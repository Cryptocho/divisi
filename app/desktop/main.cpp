#include "studio_controller.hpp"
#include "timeline/timeline_qml.hpp"

#ifdef DIVISI_DEV_BRIDGE
#include "debug/debug_bridge.hpp"
#endif

// QML receives only an opaque image:// URI. The host resolves it through a
// short-lived Session-authorized artifact and never exposes paths or bytes.
#include <QQuickAsyncImageProvider>
#include <QQuickImageResponse>
#include <QQuickTextureFactory>
#include <QPointer>
#include <QImage>
#include <QMetaObject>
#include <QSize>
#include <QStringList>

#include <atomic>

#include <QCommandLineOption>
#include <QCommandLineParser>
#include <QDebug>
#include <QFileInfo>
#include <QGuiApplication>
#include <QIcon>
#include <QQmlApplicationEngine>
#include <QQuickWindow>
#include <QUrl>
#include <QThread>
#include <QVariant>

#include <cstdlib>
#include <memory>
#include <utility>
namespace divisi::desktop {
class ReviewImageRelay final : public QObject {
    Q_OBJECT
public:
    using QObject::QObject;
    void deliver(QImage image, QString error) {
        emit completed(std::move(image), std::move(error));
    }
signals:
    void completed(QImage image, QString error);
};
}

namespace {

class ReviewImageResponse final : public QQuickImageResponse {
public:
    explicit ReviewImageResponse(std::shared_ptr<divisi::desktop::ReviewImageRelay> relay)
        : relay_(std::move(relay)) {}

    QQuickTextureFactory* textureFactory() const override {
        return cancelled_.load(std::memory_order_acquire) || image_.isNull()
            ? nullptr : QQuickTextureFactory::textureFactoryForImage(image_);
    }
    QString errorString() const override {
        return cancelled_.load(std::memory_order_acquire) ? QString{} : error_;
    }
    void cancel() override {
        cancelled_.store(true, std::memory_order_release);
        if (QThread::currentThread() == thread()) {
            complete({}, {});
        } else {
            QMetaObject::invokeMethod(this, [this] { complete({}, {}); },
                                      Qt::QueuedConnection);
        }
    }

public:
    void complete(QImage image, QString error) {
        if (completed_.exchange(true, std::memory_order_acq_rel)) return;
        if (cancelled_.load(std::memory_order_acquire)) {
            image_ = {};
            error_.clear();
        } else {
            image_ = std::move(image);
            error_ = std::move(error);
        }
        emit finished();
    }

private:
    std::shared_ptr<divisi::desktop::ReviewImageRelay> relay_;
    QImage image_;
    QString error_;
    std::atomic_bool cancelled_{false};
    std::atomic_bool completed_{false};
};

class ReviewImageProvider final : public QQuickAsyncImageProvider {
public:
    explicit ReviewImageProvider(divisi::desktop::StudioController* controller)
        : controller_(controller) {}

    QQuickImageResponse* requestImageResponse(const QString& id,
                                               const QSize&) override {
        auto relay = std::shared_ptr<divisi::desktop::ReviewImageRelay>(
            new divisi::desktop::ReviewImageRelay,
            [](divisi::desktop::ReviewImageRelay* object) {
                if (QThread::currentThread() == object->thread()) delete object;
                else object->deleteLater();
            });
        auto* response = new ReviewImageResponse(relay);
        QObject::connect(relay.get(), &divisi::desktop::ReviewImageRelay::completed,
                         response, &ReviewImageResponse::complete, Qt::QueuedConnection);
        const QStringList parts = id.split(QLatin1Char('/'), Qt::SkipEmptyParts);
        if (parts.size() != 2 || !controller_) {
            relay->deliver({}, QStringLiteral("图像请求无效"));
            return response;
        }
        const QString jobId = QUrl::fromPercentEncoding(parts.at(0).toUtf8());
        const QString artifactId = QUrl::fromPercentEncoding(parts.at(1).toUtf8());
        if (jobId.isEmpty() || artifactId.isEmpty() ||
            jobId.contains(QLatin1Char('/')) || artifactId.contains(QLatin1Char('/'))) {
            relay->deliver({}, QStringLiteral("图像请求无效"));
            return response;
        }
        controller_->requestReviewImage(jobId, artifactId,
            [relay = std::move(relay)](QImage image, QString error) mutable {
                relay->deliver(std::move(image), std::move(error));
            });
        return response;
    }

private:
    QPointer<divisi::desktop::StudioController> controller_;
};

} // namespace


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
    const QString debugSocketPath = options.debugSocketPath;

    divisi::desktop::registerTimelineTypes();
    divisi::desktop::StudioController controller(std::move(options));
    QQmlApplicationEngine engine;
    engine.addImageProvider(QStringLiteral("divisi-review"),
                            new ReviewImageProvider(&controller));
    engine.setInitialProperties({{QStringLiteral("studio"), QVariant::fromValue(&controller)}});
    engine.load(QUrl(QStringLiteral("qrc:/app/desktop/qml/Main.qml")));
    if (engine.rootObjects().isEmpty()) {
        qCritical().noquote() << QStringLiteral("无法加载 Divisi 桌面界面资源");
        return EXIT_FAILURE;
    }
    controller.start();
#ifdef DIVISI_DEV_BRIDGE
    auto* controllerPtr = &controller;
    std::unique_ptr<divisi::desktop::debug::DebugBridge> debugBridge;
#endif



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
    return result;
}
#include "main.moc"
