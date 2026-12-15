#include <QColor>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFileInfo>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonObject>
#include <QMetaObject>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QQuickItem>
#include <QStringList>
#include <QVariant>
#include <QUrl>

#include <cstdlib>
#include <iostream>
#include <utility>

class MockStudio final : public QObject {
    Q_OBJECT
    Q_PROPERTY(QJsonObject project READ project WRITE setProject NOTIFY projectChanged)
    Q_PROPERTY(QString branchName READ branchName WRITE setBranchName NOTIFY branchNameChanged)
    Q_PROPERTY(QString revisionId READ revisionId WRITE setRevisionId NOTIFY revisionChanged)
    Q_PROPERTY(qulonglong projectEpoch READ projectEpoch WRITE setProjectEpoch NOTIFY projectEpochChanged)
    Q_PROPERTY(QJsonObject deviceCatalog READ deviceCatalog WRITE setDeviceCatalog NOTIFY catalogChanged)
    Q_PROPERTY(QJsonObject modularNodeCatalog READ modularNodeCatalog WRITE setModularNodeCatalog NOTIFY catalogChanged)
    Q_PROPERTY(bool automationWriteArmed READ automationWriteArmed NOTIFY automationWriteChanged)
    Q_PROPERTY(QString automationWriteTarget READ automationWriteTarget NOTIFY automationWriteChanged)
    Q_PROPERTY(QJsonObject parameterReadouts READ parameterReadouts NOTIFY parameterReadoutsChanged)
    Q_PROPERTY(QJsonArray synthModulationSourceCatalog READ synthModulationSourceCatalog
               WRITE setSynthModulationSourceCatalog NOTIFY catalogChanged)

public:
    explicit MockStudio(QObject* parent = nullptr) : QObject(parent) {}

    QJsonObject project() const { return project_; }
    void setProject(QJsonObject value) { project_ = std::move(value); emit projectChanged(); }
    QString branchName() const { return branchName_; }
    void setBranchName(QString value) { branchName_ = std::move(value); emit branchNameChanged(); }
    QString revisionId() const { return revisionId_; }
    void setRevisionId(QString value) { revisionId_ = std::move(value); emit revisionChanged(); }
    qulonglong projectEpoch() const { return projectEpoch_; }
    void setProjectEpoch(qulonglong value) { projectEpoch_ = value; emit projectEpochChanged(); }
    QJsonObject deviceCatalog() const { return deviceCatalog_; }
    void setDeviceCatalog(QJsonObject value) { deviceCatalog_ = std::move(value); emit catalogChanged(); }
    QJsonObject modularNodeCatalog() const { return modularNodeCatalog_; }
    void setModularNodeCatalog(QJsonObject value) {
        modularNodeCatalog_ = std::move(value);
        emit catalogChanged();
    }
    bool automationWriteArmed() const { return false; }
    QString automationWriteTarget() const { return {}; }
    QJsonObject parameterReadouts() const { return {}; }
    QJsonArray synthModulationSourceCatalog() const { return synthModulationSourceCatalog_; }
    void setSynthModulationSourceCatalog(QJsonArray value) {
        synthModulationSourceCatalog_ = std::move(value);
        emit catalogChanged();
    }

    Q_INVOKABLE QString dispatchBatchWithId(const QJsonArray&, const QString&,
                                            const QString&, const QString&) {
        return QStringLiteral("mock-operation-%1").arg(++nextRequestId_);
    }

    void finish(const QString& requestId, bool ok, const QString& error = {}) {
        emit operationFinishedFor(requestId, ok, error);
    }
    void finishLegacy(bool ok, const QString& error = {}) { emit operationFinished(ok, error); }

signals:
    void projectChanged();
    void branchNameChanged();
    void revisionChanged();
    void projectEpochChanged();
    void catalogChanged();
    void automationWriteChanged();
    void parameterReadoutsChanged();
    void operationFinished(bool ok, const QString& error);
    void operationFinishedFor(const QString& requestId, bool ok, const QString& error);

private:
    QJsonObject project_;
    QString branchName_;
    QString revisionId_;
    qulonglong projectEpoch_{};
    QJsonObject deviceCatalog_;
    QJsonObject modularNodeCatalog_;
    QJsonArray synthModulationSourceCatalog_;
    int nextRequestId_{};
};

namespace {
[[noreturn]] void fail(const QString& message) {
    std::cerr << message.toStdString() << '\n';
    std::exit(1);
}

void require(bool condition, const char* message) {
    if (!condition) fail(QString::fromUtf8(message));
}

QVariant invokeNoArgs(QObject* target, const char* method) {
    QVariant result;
    if (!QMetaObject::invokeMethod(target, method, Qt::DirectConnection,
            Q_RETURN_ARG(QVariant, result)))
        fail(QStringLiteral("could not invoke QML function: %1").arg(QLatin1String(method)));
    return result;
}

QVariant invokeOne(QObject* target, const char* method, const QVariant& arg) {
    QVariant result;
    if (!QMetaObject::invokeMethod(target, method, Qt::DirectConnection,
            Q_RETURN_ARG(QVariant, result), Q_ARG(QVariant, arg)))
        fail(QStringLiteral("could not invoke QML function: %1").arg(QLatin1String(method)));
    return result;
}

QVariant invokeTwo(QObject* target, const char* method,
                   const QVariant& first, const QVariant& second) {
    QVariant result;
    if (!QMetaObject::invokeMethod(target, method, Qt::DirectConnection,
            Q_RETURN_ARG(QVariant, result), Q_ARG(QVariant, first), Q_ARG(QVariant, second)))
        fail(QStringLiteral("could not invoke QML function: %1").arg(QLatin1String(method)));
    return result;
}

QVariant invokeFour(QObject* target, const char* method,
                    const QVariant& first, const QVariant& second,
                    const QVariant& third, const QVariant& fourth) {
    QVariant result;
    if (!QMetaObject::invokeMethod(target, method, Qt::DirectConnection,
            Q_RETURN_ARG(QVariant, result), Q_ARG(QVariant, first), Q_ARG(QVariant, second),
            Q_ARG(QVariant, third), Q_ARG(QVariant, fourth)))
        fail(QStringLiteral("could not invoke QML function: %1").arg(QLatin1String(method)));
    return result;
}

void invokeVoid(QObject* target, const char* method) {
    if (!QMetaObject::invokeMethod(target, method, Qt::DirectConnection))
        fail(QStringLiteral("could not invoke QML function: %1").arg(QLatin1String(method)));
}

QJsonObject projectFor(const QString& kind) {
    const QJsonObject device{{QStringLiteral("id"), QStringLiteral("qml-test-device")},
                             {QStringLiteral("kind"), kind}};
    return {{QStringLiteral("id"), QStringLiteral("qml-test-project")},
            {QStringLiteral("devices"), QJsonArray{device}}};
}

QJsonObject createDevice(const QString& kind, const QJsonObject& content) {
    QJsonObject device{{QStringLiteral("id"), QStringLiteral("qml-test-device")},
                       {QStringLiteral("kind"), kind}};
    if (kind == QStringLiteral("mastering"))
        device.insert(QStringLiteral("parameters"), content);
    else {
        device.insert(QStringLiteral("parameters"), QJsonObject{{QStringLiteral("level"), 0.7}});
        device.insert(QStringLiteral("modular_patch"), content);
    }
    return device;
}

void prepareStudio(MockStudio& studio, const QString& kind) {
    studio.setProject(projectFor(kind));
    studio.setBranchName(QStringLiteral("main"));
    studio.setRevisionId(QStringLiteral("revision-1"));
    studio.setProjectEpoch(17);
    const QJsonObject masteringWidth{{QStringLiteral("key"), QStringLiteral("width")},
        {QStringLiteral("defaultValue"), 1.0}, {QStringLiteral("min"), 0.0},
        {QStringLiteral("max"), 2.0}, {QStringLiteral("unit"), QStringLiteral("ratio")}};
    const QJsonObject modularLevel{{QStringLiteral("key"), QStringLiteral("level")},
        {QStringLiteral("defaultValue"), 1.0}, {QStringLiteral("min"), 0.0},
        {QStringLiteral("max"), 2.0}, {QStringLiteral("unit"), QStringLiteral("ratio")}};
    studio.setDeviceCatalog({
        {QStringLiteral("mastering"), QJsonArray{masteringWidth}},
        {QStringLiteral("modular"), QJsonArray{modularLevel}}});
    const QJsonObject outputLevel{{QStringLiteral("key"), QStringLiteral("out.level")},
        {QStringLiteral("name"), QStringLiteral("out.level")},
        {QStringLiteral("unit"), QStringLiteral("ratio")},
        {QStringLiteral("defaultValue"), 0.7},
        {QStringLiteral("min"), 0.0}, {QStringLiteral("max"), 2.0}};
    const QJsonObject outputNodeSpec{
        {QStringLiteral("name"), QStringLiteral("Output")},
        {QStringLiteral("inputs"), QJsonArray{}},
        {QStringLiteral("outputs"), QJsonArray{}},
        {QStringLiteral("parameters"), QJsonArray{outputLevel}}};
    studio.setModularNodeCatalog({{QStringLiteral("output"), outputNodeSpec}});
}

QObject* createEditor(QQmlEngine& engine, const QString& file, MockStudio& studio,
                      const QJsonObject& device) {
    QQmlComponent component(&engine, QUrl::fromLocalFile(file));
    if (component.status() != QQmlComponent::Ready) {
        QStringList errors;
        for (const QQmlError& error : component.errors()) errors.append(error.toString());
        fail(QStringLiteral("failed to load %1:\n%2").arg(file, errors.join(QLatin1Char('\n'))));
    }
    QVariantMap initial{
        {QStringLiteral("studio"), QVariant::fromValue(static_cast<QObject*>(&studio))},
        {QStringLiteral("track"), QVariant::fromValue(
            QJsonObject{{QStringLiteral("id"), QStringLiteral("test-track")}})},
        {QStringLiteral("device"), QVariant::fromValue(device)},
        {QStringLiteral("accent"), QColor(QStringLiteral("#d58c46"))},
        {QStringLiteral("densityScale"), 1.0}};
    QObject* object = component.createWithInitialProperties(initial);
    if (!object) {
        QStringList errors;
        for (const QQmlError& error : component.errors()) errors.append(error.toString());
        fail(QStringLiteral("failed to instantiate %1:\n%2").arg(file, errors.join(QLatin1Char('\n'))));
    }
    return object;
}

void waitUntilUnlocked(QObject* editor) {
    QElapsedTimer elapsed;
    elapsed.start();
    while (editor->property("applying").toBool() && elapsed.elapsed() < 1500)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
}

QString beginMasteringApply(QObject* editor, double value) {
    require(invokeTwo(editor, "setDraft", QStringLiteral("width"), value).toBool(),
            "MasteringEditor refused the test draft value");
    invokeVoid(editor, "applyDraft");
    const QString requestId = editor->property("applyRequestId").toString();
    require(editor->property("applying").toBool() && !requestId.isEmpty(),
            "MasteringEditor did not dispatch the actual draft apply");
    return requestId;
}

void testMastering(QQmlEngine& engine, const QString& qmlDir) {
    MockStudio studio;
    prepareStudio(studio, QStringLiteral("mastering"));
    const QJsonObject baseParameters{{QStringLiteral("width"), 1.0}};
    QObject* editor = createEditor(engine, qmlDir + QStringLiteral("/MasteringEditor.qml"), studio,
                                   createDevice(QStringLiteral("mastering"), baseParameters));

    constexpr double expected = 1.4;
    const double quantized = static_cast<double>(static_cast<float>(expected));
    require(invokeTwo(editor, "parameterValuesMatch", expected, quantized).toBool(),
            "MasteringEditor rejected float32-quantized parameter equality");
    require(!invokeTwo(editor, "parameterValuesMatch", expected, 1.6).toBool(),
            "MasteringEditor accepted a materially different parameter value");

    const QString successId = beginMasteringApply(editor, expected);
    studio.finishLegacy(false, QStringLiteral("unrelated legacy completion"));
    require(editor->property("applying").toBool(),
            "MasteringEditor unlocked for a legacy global completion");
    studio.finish(QStringLiteral("foreign-operation"), false, QStringLiteral("unrelated failure"));
    require(editor->property("applying").toBool(),
            "MasteringEditor unlocked for a foreign operation failure");
    require(editor->property("applyRequestId").toString() == successId,
            "MasteringEditor changed its request ID for a foreign completion");

    // The completion may arrive before the project snapshot; it must wait for matching values.
    studio.finish(successId, true);
    require(editor->property("applyAccepted").toBool(),
            "MasteringEditor did not observe its correlated success");
    require(editor->property("applying").toBool(),
            "MasteringEditor completed before the committed snapshot arrived");
    require(invokeNoArgs(editor, "applyIdentityMatches").toBool(),
            "MasteringEditor mock Studio/device identity did not match");
    QJsonObject committed{{QStringLiteral("width"), quantized}};
    editor->setProperty("device", QVariant::fromValue(
        createDevice(QStringLiteral("mastering"), committed)));
    require(!editor->property("applying").toBool(),
            "MasteringEditor did not finish after the float32-quantized snapshot arrived");

    const QString failureId = beginMasteringApply(editor, 1.6);
    const double failedDraftValue = invokeOne(
        editor, "valueFor", QStringLiteral("width")).toDouble();
    studio.finish(QStringLiteral("another-operation"), true);
    require(editor->property("applying").toBool(),
            "MasteringEditor unlocked for a foreign success");
    studio.finish(failureId, false, QStringLiteral("expected test failure"));
    require(!editor->property("applying").toBool(),
            "MasteringEditor did not unlock on its matching failure");
    require(invokeOne(editor, "valueFor", QStringLiteral("width")).toDouble() == failedDraftValue,
            "MasteringEditor discarded its draft on failure");

    QObject* timeout = editor->findChild<QObject*>(QStringLiteral("mastering.applyTimeout"));
    require(timeout, "MasteringEditor timeout object is missing");
    timeout->setProperty("interval", 20);
    const QString timeoutId = beginMasteringApply(editor, 1.7);
    const double timeoutDraftValue = invokeOne(
        editor, "valueFor", QStringLiteral("width")).toDouble();
    require(!invokeOne(editor, "expireApply", QStringLiteral("foreign-timeout")).toBool(),
            "MasteringEditor accepted a foreign timeout");
    require(editor->property("applying").toBool(),
            "MasteringEditor unlocked for a foreign timeout");
    waitUntilUnlocked(editor);
    require(!editor->property("applying").toBool() &&
            invokeOne(editor, "valueFor", QStringLiteral("width")).toDouble() == timeoutDraftValue &&
            editor->property("applyRequestId").toString().isEmpty() &&
            !timeoutId.isEmpty(),
            "MasteringEditor timer did not unlock while preserving its draft");
    delete editor;
}

QJsonObject modularPatch(double level) {
    const QJsonObject outputNode{{QStringLiteral("id"), 7},
        {QStringLiteral("kind"), QStringLiteral("output")},
        {QStringLiteral("parameters"), QJsonObject{{QStringLiteral("out.level"), level}}}};
    return {{QStringLiteral("version"), 1},
            {QStringLiteral("nodes"), QJsonArray{outputNode}},
            {QStringLiteral("connections"), QJsonArray{}}};
}

QString beginModularApply(QObject* editor, const MockStudio& studio, double value) {
    const QJsonObject output = studio.modularNodeCatalog().value(QStringLiteral("output")).toObject();
    const QJsonObject spec = output.value(QStringLiteral("parameters")).toArray().first().toObject();
    require(invokeFour(editor, "setNodeParameter", 7, QStringLiteral("out.level"), value,
                       QVariant::fromValue(spec)).toBool(),
            "ModularEditor refused the test node parameter value");
    invokeVoid(editor, "applyDraft");
    const QString requestId = editor->property("applyRequestId").toString();
    require(editor->property("applying").toBool() && !requestId.isEmpty(),
            "ModularEditor did not dispatch the actual cloned draft apply");
    return requestId;
}

void testModular(QQmlEngine& engine, const QString& qmlDir) {
    MockStudio studio;
    prepareStudio(studio, QStringLiteral("modular"));
    const QJsonObject original = modularPatch(0.7);
    QObject* editor = createEditor(engine, qmlDir + QStringLiteral("/ModularEditor.qml"), studio,
                                   createDevice(QStringLiteral("modular"), original));

    const double expectedLevel = 0.81;
    const double quantizedLevel = static_cast<double>(static_cast<float>(expectedLevel));
    const QString successId = beginModularApply(editor, studio, expectedLevel);
    const QString expectedPatch = invokeNoArgs(editor, "canonicalDraftText").toString();
    studio.finishLegacy(false, QStringLiteral("unrelated legacy completion"));
    require(editor->property("applying").toBool(),
            "ModularEditor unlocked for a legacy global completion");
    studio.finish(QStringLiteral("foreign-operation"), false, QStringLiteral("unrelated failure"));
    require(editor->property("applying").toBool(),
            "ModularEditor unlocked for a foreign operation failure");
    require(invokeNoArgs(editor, "canonicalDraftText").toString() == expectedPatch,
            "ModularEditor changed its cloned draft for a foreign completion");

    // This editor receives the project snapshot first; its own completion then releases the apply.
    editor->setProperty("device", QVariant::fromValue(
        createDevice(QStringLiteral("modular"), modularPatch(quantizedLevel))));
    require(invokeNoArgs(editor, "applyIdentityMatches").toBool(),
            "ModularEditor mock Studio/device identity did not match");
    if (!invokeNoArgs(editor, "applyingPatchMatches").toBool())
        fail(QStringLiteral("ModularEditor rejected float32-quantized patch; canonical pair=%1")
                 .arg(invokeNoArgs(editor, "applyingPatchComparison").toString()));
    require(editor->property("applying").toBool(),
            "ModularEditor completed before receiving its matching operation result");
    studio.finish(successId, true);
    require(!editor->property("applying").toBool(),
            "ModularEditor did not complete after snapshot and correlated success");

    const QString failureId = beginModularApply(editor, studio, 1.3);
    const QString failedDraft = invokeNoArgs(editor, "canonicalDraftText").toString();
    studio.finish(QStringLiteral("another-operation"), true);
    require(editor->property("applying").toBool(),
            "ModularEditor unlocked for a foreign success");
    studio.finish(failureId, false, QStringLiteral("expected test failure"));
    require(!editor->property("applying").toBool(),
            "ModularEditor did not unlock on its matching failure");
    require(invokeNoArgs(editor, "canonicalDraftText").toString() == failedDraft,
            "ModularEditor discarded its draft on failure");

    QObject* timeout = editor->findChild<QObject*>(QStringLiteral("modular.applyTimeout"));
    require(timeout, "ModularEditor timeout object is missing");
    timeout->setProperty("interval", 20);
    const QString timeoutId = beginModularApply(editor, studio, 1.5);
    const QString timeoutDraft = invokeNoArgs(editor, "canonicalDraftText").toString();
    require(!invokeOne(editor, "expireApply", QStringLiteral("foreign-timeout")).toBool(),
            "ModularEditor accepted a foreign timeout");
    require(editor->property("applying").toBool(),
            "ModularEditor unlocked for a foreign timeout");
    waitUntilUnlocked(editor);
    require(!editor->property("applying").toBool() &&
            invokeNoArgs(editor, "canonicalDraftText").toString() == timeoutDraft &&
            editor->property("applyRequestId").toString().isEmpty() &&
            !timeoutId.isEmpty(),
            "ModularEditor timer did not unlock while preserving its draft");
    delete editor;
}
} // namespace

int main(int argc, char** argv) {
    QGuiApplication app(argc, argv);
    if (argc != 2) fail(QStringLiteral("usage: divisi-tests-editor-completion <qml-directory>"));
    QQmlEngine engine;
    const QString qmlDir = QFileInfo(QString::fromLocal8Bit(argv[1])).absoluteFilePath();
    engine.addImportPath(qmlDir);
    testMastering(engine, qmlDir);
    testModular(engine, qmlDir);
    std::cout << "desktop editor completion tests passed\n";
    return 0;
}

#include "desktop_editor_completion.moc"
