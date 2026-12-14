#include <QCoreApplication>
#include <QFile>
#include <QJSEngine>
#include <QJSValue>

#include <cstdlib>
#include <iostream>
#include <string>

namespace {
void require(bool condition, const char* message) {
    if (!condition) {
        std::cerr << message << '\n';
        std::exit(1);
    }
}

QJSValue call(QJSEngine& engine, const char* name, const QJSValueList& arguments) {
    const auto function = engine.globalObject().property(QLatin1String(name));
    require(function.isCallable(), "display profile helper function is missing");
    const auto result = function.call(arguments);
    require(!result.isError(), "display profile helper raised a JavaScript error");
    return result;
}
} // namespace

int main(int argc, char** argv) {
    QCoreApplication application(argc, argv);
    require(argc == 2, "expected DisplayProfiles.js path");
    QFile source(QString::fromLocal8Bit(argv[1]));
    require(source.open(QIODevice::ReadOnly), "could not read DisplayProfiles.js");

    QJSEngine engine;
    const auto evaluated = engine.evaluate(QString::fromUtf8(source.readAll()), source.fileName());
    require(!evaluated.isError(), "DisplayProfiles.js did not evaluate");

    auto store = call(engine, "normalize", {QJSValue(QStringLiteral("not-json"))});
    require(store.property(QStringLiteral("version")).toInt() == 1, "invalid settings did not normalize to v1");
    require(store.property(QStringLiteral("order")).property(QStringLiteral("length")).toInt() == 0,
            "invalid settings did not produce an empty profile list");

    const QString first = QString(32, QLatin1Char('0'));
    store = call(engine, "put", {store, QJSValue(first), QJSValue(2), QJSValue(140)});
    auto profile = call(engine, "get", {store, QJSValue(first)});
    require(profile.property(QStringLiteral("density")).toInt() == 2
                && profile.property(QStringLiteral("percent")).toInt() == 140,
            "stored per-screen values did not round-trip");

    store = call(engine, "put", {store, QJSValue(first), QJSValue(0), QJSValue(85)});
    require(store.property(QStringLiteral("order")).property(QStringLiteral("length")).toInt() == 1,
            "updating an existing screen duplicated its key");
    profile = call(engine, "get", {store, QJSValue(first)});
    require(profile.property(QStringLiteral("density")).toInt() == 0
                && profile.property(QStringLiteral("percent")).toInt() == 85,
            "updating an existing screen did not replace its values");

    const QString invalid = QStringLiteral("not-a-screen-hash");
    store = call(engine, "put", {store, QJSValue(invalid), QJSValue(1), QJSValue(100)});
    require(store.property(QStringLiteral("order")).property(QStringLiteral("length")).toInt() == 1,
            "a non-opaque screen key was persisted");
    store = call(engine, "put", {store, QJSValue(first), QJSValue(3), QJSValue(100)});
    profile = call(engine, "get", {store, QJSValue(first)});
    require(profile.property(QStringLiteral("density")).toInt() == 0,
            "out-of-range density was persisted");

    QString last;
    for (int index = 0; index < 18; ++index) {
        last = QStringLiteral("%1").arg(index + 1, 32, 16, QLatin1Char('0'));
        store = call(engine, "put", {store, QJSValue(last), QJSValue(index % 3), QJSValue(85 + index)});
    }
    const auto order = store.property(QStringLiteral("order"));
    require(order.property(QStringLiteral("length")).toInt() == 16,
            "screen profile store exceeded its bounded capacity");
    require(call(engine, "get", {store, QJSValue(first)}).isNull(),
            "oldest screen profile was not evicted at capacity");
    require(!call(engine, "get", {store, QJSValue(last)}).isNull(),
            "newest screen profile was evicted at capacity");

    std::cout << "display profile store tests passed\n";
    return 0;
}
