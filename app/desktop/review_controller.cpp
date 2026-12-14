#include "review_controller.hpp"

#include "studio_controller.hpp"

#include <QJsonDocument>
#include <QJsonValue>
#include <QRandomGenerator>
#include <QSet>
#include <QUuid>
#include <QList>
#include <QStringList>

#include <algorithm>
#include <cmath>
#include <limits>
#include <initializer_list>

namespace divisi::desktop {
namespace {

constexpr qint64 kMaximumReviewFrames = 30LL * 96'000LL;
constexpr int kMinimumReviewRate = 8'000;
constexpr int kMaximumReviewRate = 96'000;
constexpr int kMaximumProbeIds = 16;
constexpr int kMaximumPreviewPoints = 512;


QString firstText(const QJsonObject& object, std::initializer_list<const char*> keys) {
    for (const char* key : keys) {
        const QJsonValue value = object.value(QLatin1String(key));
        if (value.isString() && !value.toString().isEmpty()) return value.toString();
    }
    return {};
}

bool finiteInteger(const QJsonValue& value, qint64 minimum, qint64 maximum,
                   qint64& result) {
    if (!value.isDouble()) return false;
    const double number = value.toDouble();
    if (!std::isfinite(number) || std::floor(number) != number ||
        number < static_cast<double>(minimum) || number > static_cast<double>(maximum)) return false;
    result = static_cast<qint64>(number);
    return true;
}

bool finiteNumber(const QJsonValue& value, double minimum, double maximum,
                  double& result) {
    if (!value.isDouble()) return false;
    result = value.toDouble();
    return std::isfinite(result) && result >= minimum && result <= maximum;
}

bool safeIdentifier(const QString& value, int maximum = 256) {
    if (value.isEmpty() || value.size() > maximum || value.startsWith(QLatin1Char('/')) ||
        value.contains(QLatin1Char('\\')) || value.contains(QChar::Null)) return false;
    for (const QChar ch : value) {
        const ushort code = ch.unicode();
        if (code < 0x20 || (code >= 0x7f && code <= 0x9f)) return false;
    }
    return true;
}

bool validOpaqueKey(const QString& value) {
    if (value.isEmpty() || value == QStringLiteral(".") || value == QStringLiteral("..") ||
        value.size() > 128) return false;
    for (const QChar ch : value) {
        if (!(ch.isLetterOrNumber() || ch == QLatin1Char('-') || ch == QLatin1Char('_') ||
              ch == QLatin1Char('.'))) return false;
    }
    return true;
}
bool terminalMonitorReport(const QJsonObject& report, qint64& sequence,
                           bool& shutdownTermination) {
    shutdownTermination = false;
    const QJsonValue terminal = report.value(QStringLiteral("terminal"));
    const QJsonValue requested = report.value(QStringLiteral("requested"));
    const QJsonValue audible = report.value(QStringLiteral("audible"));
    if (!terminal.isBool() || !terminal.toBool() ||
        !requested.isBool() || requested.toBool() ||
        !audible.isBool() || audible.toBool()) return false;
    const QString reason = report.value(QStringLiteral("terminationReason")).toString();
    if (!reason.isEmpty()) {
        if (reason != QStringLiteral("output_unavailable") &&
            reason != QStringLiteral("host_shutdown")) return false;
        static const QSet<QString> allowedKeys{
            QStringLiteral("terminal"), QStringLiteral("terminationReason"),
            QStringLiteral("requested"), QStringLiteral("audible")};
        for (auto it = report.begin(); it != report.end(); ++it)
            if (!allowedKeys.contains(it.key())) return false;
        shutdownTermination = true;
        sequence = -1;
        return true;
    }
    QJsonValue fadeValue = report.value(QStringLiteral("fadeProgress"));
    if (!fadeValue.isDouble()) fadeValue = report.value(QStringLiteral("fade_progress"));
    double fade{};
    if (!finiteNumber(fadeValue, 1.0, std::numeric_limits<double>::max(), fade)) return false;
    return finiteInteger(report.value(QStringLiteral("reportSequence")), 0,
                         9'007'199'254'740'991LL, sequence);
}


QJsonValue safeProjectionValue(const QJsonValue& value) {
    if (value.isArray()) {
        QJsonArray result;
        const QJsonArray source = value.toArray();
        for (const auto& item : source) result.push_back(safeProjectionValue(item));
        return result;
    }
    if (!value.isObject()) return value;

    QJsonObject result;
    const QJsonObject source = value.toObject();
    for (auto it = source.begin(); it != source.end(); ++it) {
        const QString key = it.key();
        const QString lower = key.toLower();
        if (lower.contains(QStringLiteral("path")) || lower.contains(QStringLiteral("token")) ||
            lower == QStringLiteral("uri") || lower.endsWith(QStringLiteral("_uri")) ||
            lower == QStringLiteral("data_base64") || lower == QStringLiteral("pcm") ||
            lower == QStringLiteral("samples")) continue;
        result.insert(key, safeProjectionValue(it.value()));
    }
    return result;
}

QJsonObject providerPayload(const QJsonObject& response) {
    const QJsonValue nested = response.value(QStringLiteral("result"));
    return nested.isObject() ? nested.toObject() : response;
}
QString providerJobId(const QJsonObject& response) {
    const QString resultJobId = providerPayload(response).value(QStringLiteral("job_id")).toString();
    return resultJobId.isEmpty() ? response.value(QStringLiteral("job_id")).toString()
                                 : resultJobId;
}
bool signalMatches(const QJsonObject& expected, const QJsonValue& value) {
    if (!value.isObject()) return false;
    const QJsonObject actual = value.toObject();
    for (const char* rawKey : {"kind", "track_id", "track_ids", "bus_id", "device_id",
                               "probe_id", "stage", "solo"}) {
        const QString key = QLatin1String(rawKey);
        if (expected.contains(key) && expected.value(key) != actual.value(key)) return false;
    }
    return true;
}


bool projectContainsTrack(const QJsonObject& project, const QString& id,
                          QString* kind = nullptr) {
    for (const auto& value : project.value(QStringLiteral("tracks")).toArray()) {
        const QJsonObject track = value.toObject();
        if (track.value(QStringLiteral("id")).toString() != id) continue;
        if (kind) *kind = track.value(QStringLiteral("kind")).toString();
        return true;
    }
    return false;
}

bool containsImageArtifact(const QJsonValue& value, const QString& artifactId) {
    if (value.isArray()) {
        for (const auto& item : value.toArray())
            if (containsImageArtifact(item, artifactId)) return true;
        return false;
    }
    if (!value.isObject()) return false;
    const QJsonObject object = value.toObject();
    if (object.value(QStringLiteral("artifact_id")).toString() == artifactId &&
        object.value(QStringLiteral("mime_type")).toString() == QStringLiteral("image/png"))
        return true;
    for (auto it = object.begin(); it != object.end(); ++it)
        if (containsImageArtifact(it.value(), artifactId)) return true;
    return false;
}
QJsonObject uniqueMatchCoefficient(const QJsonArray& coefficients, const QString& memberId) {
    if (memberId.isEmpty()) return {};
    QJsonObject coefficient;
    bool found = false;
    for (const auto& value : coefficients) {
        if (!value.isObject()) continue;
        const QJsonObject candidate = value.toObject();
        if (candidate.value(QStringLiteral("member_id")).toString() != memberId) continue;
        if (found) return {};
        coefficient = candidate;
        found = true;
    }
    return found ? coefficient : QJsonObject{};
}

QJsonObject comparisonMetrics(const QJsonObject& member, const QJsonObject& match) {
    QJsonObject metrics = member.value(QStringLiteral("metrics")).toObject();
    double value{};
    if (finiteNumber(metrics.value(QStringLiteral("integrated_lufs")), -200.0, 200.0, value))
        metrics.insert(QStringLiteral("lufs"), value);
    if (finiteNumber(metrics.value(QStringLiteral("true_peak_dbtp")), -200.0, 200.0, value))
        metrics.insert(QStringLiteral("truePeakDbtp"), value);
    qint64 latencyFrames{};
    if (finiteInteger(member.value(QStringLiteral("delay_compensation_frames")), 0,
                      std::numeric_limits<qint32>::max(), latencyFrames))
        metrics.insert(QStringLiteral("latencyFrames"), static_cast<double>(latencyFrames));

    const QJsonObject coefficient = uniqueMatchCoefficient(
        match.value(QStringLiteral("coefficients")).toArray(),
        member.value(QStringLiteral("member_id")).toString());
    double gainDb{};
    if (!coefficient.isEmpty() &&
        finiteNumber(coefficient.value(QStringLiteral("gain_db")), -200.0, 200.0, gainDb)) {
        metrics.insert(QStringLiteral("gainDb"), gainDb);
        double truePeak{};
        double ceiling{};
        if (finiteNumber(member.value(QStringLiteral("metrics")).toObject().value(
                             QStringLiteral("true_peak_dbtp")), -200.0, 200.0, truePeak) &&
            finiteNumber(match.value(QStringLiteral("true_peak_ceiling_dbtp")),
                         -200.0, 200.0, ceiling)) {
            const double remainingHeadroomDb = ceiling - (truePeak + gainDb);
            if (std::isfinite(remainingHeadroomDb))
                metrics.insert(QStringLiteral("remainingHeadroomDb"), remainingHeadroomDb);
        }
    }
    return metrics;
}

QJsonArray sortedSlots(const QJsonArray& items) {
    QList<QJsonObject> values;
    values.reserve(items.size());
    for (const auto& value : items) values.push_back(value.toObject());
    std::sort(values.begin(), values.end(), [](const QJsonObject& left, const QJsonObject& right) {
        return left.value(QStringLiteral("slot")).toInt() <
               right.value(QStringLiteral("slot")).toInt();
    });
    QJsonArray result;
    for (const QJsonObject& value : values) result.push_back(value);
    return result;
}


QJsonObject cleanMember(const QJsonObject& source) {
    return safeProjectionValue(source).toObject();
}
QJsonObject realtimeTapProjection(const QJsonObject& source) {
    QJsonObject result = cleanMember(source);
    QJsonArray samples = source.value(QStringLiteral("sample_preview")).toArray();
    if (samples.isEmpty()) samples = source.value(QStringLiteral("samples")).toArray();
    QJsonArray preview;
    const qsizetype count = std::min<qsizetype>(kMaximumPreviewPoints, samples.size());
    for (qsizetype index = 0; index < count; ++index) {
        const qsizetype sourceIndex = count <= 1 ? 0 :
            static_cast<qsizetype>((static_cast<long double>(index) *
                static_cast<long double>(samples.size() - 1)) /
                static_cast<long double>(count - 1));
        if (!samples.at(sourceIndex).isObject()) continue;
        preview.push_back(cleanMember(samples.at(sourceIndex).toObject()));
    }
    result.remove(QStringLiteral("samples"));
    result.remove(QStringLiteral("sample_preview"));
    if (!preview.isEmpty()) result.insert(QStringLiteral("sample_preview"), preview);
    return result;
}

bool assignSignal(const QJsonObject& signal, const QJsonObject& project,
                  QJsonObject& wire, QString& error) {
    static const QSet<QString> allowedSignalFields{
        QStringLiteral("kind"), QStringLiteral("tap"),
        QStringLiteral("channel"), QStringLiteral("context")};
    for (auto it = signal.begin(); it != signal.end(); ++it) {
        if (!allowedSignalFields.contains(it.key())) {
            error = QStringLiteral("信号选择包含不支持的字段");
            return false;
        }
    }
    for (const QString& key : {QStringLiteral("tap"), QStringLiteral("kind"),
                               QStringLiteral("context"), QStringLiteral("channel")}) {
        if (signal.contains(key) && !signal.value(key).isString()) {
            error = QStringLiteral("信号选择字段类型无效");
            return false;
        }
    }
    const QString selector = signal.value(QStringLiteral("tap")).toString(QStringLiteral("master"));
    const QString context = signal.value(QStringLiteral("context")).toString(QStringLiteral("mix"));
    const QString channel = signal.value(QStringLiteral("channel")).toString(QStringLiteral("stereo"));
    QString signalKind = signal.value(QStringLiteral("kind")).toString();
    if (!safeIdentifier(selector) ||
        (context != QStringLiteral("mix") && context != QStringLiteral("solo") &&
         context != QStringLiteral("reference")) ||
        (channel != QStringLiteral("stereo") && channel != QStringLiteral("left") &&
         channel != QStringLiteral("right") && channel != QStringLiteral("mid") &&
         channel != QStringLiteral("side"))) {
        error = QStringLiteral("信号位置、上下文或声道无效");
        return false;
    }
    if (signalKind.isEmpty()) {
        if (selector == QStringLiteral("master")) signalKind = QStringLiteral("master");
        else if (selector.contains(QStringLiteral("/voice/")) ||
                 selector.contains(QStringLiteral("/osc")) ||
                 selector.contains(QStringLiteral("/filter/")) ||
                 selector.contains(QStringLiteral("/envelope/"))) signalKind = QStringLiteral("probe");
        else if (selector.endsWith(QStringLiteral("/dry")) ||
                 selector.endsWith(QStringLiteral("/pre"))) signalKind = QStringLiteral("track");
        else if (selector.endsWith(QStringLiteral("/in")) ||
                 selector.endsWith(QStringLiteral("/out"))) signalKind = QStringLiteral("device");
        else {
            QString trackKind;
            signalKind = projectContainsTrack(project, selector, &trackKind) &&
                         trackKind == QStringLiteral("bus")
                ? QStringLiteral("bus") : QStringLiteral("track");
        }
    }
    if (signalKind != QStringLiteral("master") && signalKind != QStringLiteral("track") &&
        signalKind != QStringLiteral("bus") && signalKind != QStringLiteral("device") &&
        signalKind != QStringLiteral("probe")) {
        error = QStringLiteral("不支持的信号类型");
        return false;
    }
    QString id = selector;
    QString stage;
    if ((signalKind == QStringLiteral("device") || signalKind == QStringLiteral("track")) &&
        (selector.endsWith(QStringLiteral("/in")) || selector.endsWith(QStringLiteral("/out")) ||
         selector.endsWith(QStringLiteral("/dry")) || selector.endsWith(QStringLiteral("/pre")))) {
        const qsizetype slash = selector.lastIndexOf(QLatin1Char('/'));
        id = selector.left(slash);
        if (signalKind == QStringLiteral("device"))
            stage = selector.endsWith(QStringLiteral("/in"))
                ? QStringLiteral("before") : QStringLiteral("after");
    }

    QJsonObject tagged{{QStringLiteral("kind"), signalKind}};
    if (signalKind == QStringLiteral("track")) {
        tagged.insert(QStringLiteral("track_id"), id);
        tagged.insert(QStringLiteral("solo"), context == QStringLiteral("solo"));
    } else if (signalKind == QStringLiteral("bus")) {
        tagged.insert(QStringLiteral("bus_id"), id);
        tagged.insert(QStringLiteral("solo"), context == QStringLiteral("solo"));
    } else if (signalKind == QStringLiteral("device")) {
        tagged.insert(QStringLiteral("device_id"), id);
        if (!stage.isEmpty()) tagged.insert(QStringLiteral("stage"), stage);
        tagged.insert(QStringLiteral("solo"), context == QStringLiteral("solo"));
    } else if (signalKind == QStringLiteral("probe")) {
        tagged.insert(QStringLiteral("probe_id"), selector);
    }
    wire.insert(QStringLiteral("signal"), tagged);
    wire.insert(QStringLiteral("channel"), channel);
    wire.insert(QStringLiteral("include_reference"), context == QStringLiteral("reference"));
    return true;
}

} // namespace

ReviewController::ReviewController(StudioController* studio)
    : QObject(studio), studio_(studio) {
    if (!studio) return;
    connect(studio, &StudioController::projectAboutToBeReplaced,
            this, [this](quint64 nextEpoch) {
                resetForProject(static_cast<qulonglong>(nextEpoch));
            });
    connect(studio, &StudioController::revisionChanged,
            this, &ReviewController::updateStaleness);
    connect(studio, &StudioController::projectPathChanged,
            this, &ReviewController::updateStaleness);
}

QString ReviewController::newRequestId() const {
    return QUuid::createUuid().toString(QUuid::WithoutBraces);
}

bool ReviewController::validateWindow(const QJsonObject& window, qint64& startFrame,
                                      qint64& endFrame, int& sampleRate) {
    qint64 rate{};
    if (!finiteInteger(window.value(QStringLiteral("startFrame")), 0,
                       std::numeric_limits<qint32>::max(), startFrame) ||
        !finiteInteger(window.value(QStringLiteral("endFrame")), 1,
                       std::numeric_limits<qint32>::max(), endFrame) ||
        !finiteInteger(window.value(QStringLiteral("sampleRate")), kMinimumReviewRate,
                       kMaximumReviewRate, rate)) return false;
    sampleRate = static_cast<int>(rate);
    return endFrame > startFrame &&
           endFrame - startFrame <= static_cast<qint64>(sampleRate) * 30;
}

bool ReviewController::validateAnalysisRequest(QJsonObject& request, QString& error) const {
    static const QSet<QString> allowed{
        QStringLiteral("branch"), QStringLiteral("revision"), QStringLiteral("window"),
        QStringLiteral("signal"), QStringLiteral("render"), QStringLiteral("modalities"),
        QStringLiteral("views"), QStringLiteral("taps"), QStringLiteral("fftSize"),
        QStringLiteral("hopSize"), QStringLiteral("tap_preview_points"),
        QStringLiteral("width"), QStringLiteral("height"), QStringLiteral("seed"),
        QStringLiteral("gainDb")};
    for (auto it = request.begin(); it != request.end(); ++it) {
        if (!allowed.contains(it.key())) {
            error = QStringLiteral("分析请求包含不支持的字段");
            return false;
        }
    }
    if (blind_) {
        error = QStringLiteral("盲听期间不可查看版本身份或分析电平");
        return false;
    }

    if ((request.contains(QStringLiteral("branch")) &&
         !request.value(QStringLiteral("branch")).isString()) ||
        (request.contains(QStringLiteral("revision")) &&
         !request.value(QStringLiteral("revision")).isString()) ||
        (request.contains(QStringLiteral("window")) &&
         !request.value(QStringLiteral("window")).isObject()) ||
        (request.contains(QStringLiteral("render")) &&
         !request.value(QStringLiteral("render")).isObject()) ||
        (request.contains(QStringLiteral("signal")) &&
         !request.value(QStringLiteral("signal")).isObject()) ||
        (request.contains(QStringLiteral("modalities")) &&
         !request.value(QStringLiteral("modalities")).isArray()) ||
        (request.contains(QStringLiteral("views")) &&
         !request.value(QStringLiteral("views")).isArray()) ||
        (request.contains(QStringLiteral("taps")) &&
         !request.value(QStringLiteral("taps")).isArray())) {
        error = QStringLiteral("分析请求字段类型无效");
        return false;
    }
    const QString branch = request.value(QStringLiteral("branch")).toString(
        studio_ ? studio_->branchName() : QString{});
    const QString revision = request.value(QStringLiteral("revision")).toString(
        studio_ ? studio_->revisionId() : QString{});
    if (!safeIdentifier(branch) || !safeIdentifier(revision)) {
        error = QStringLiteral("分析版本无效");
        return false;
    }
    qint64 startFrame{};
    qint64 endFrame{};
    int sampleRate{};
    if (!validateWindow(request.value(QStringLiteral("window")).toObject(),
                        startFrame, endFrame, sampleRate)) {
        error = QStringLiteral("分析时间窗无效或超过 30 秒");
        return false;
    }

    const QJsonObject render = request.value(QStringLiteral("render")).toObject();
    for (auto it = render.begin(); it != render.end(); ++it) {
        if (it.key() != QStringLiteral("mode") || !it.value().isString()) {
            error = QStringLiteral("分析渲染字段无效");
            return false;
        }
    }
    const QString mode = render.value(QStringLiteral("mode")).toString(QStringLiteral("offline"));
    if (mode != QStringLiteral("offline")) {
        error = QStringLiteral("实时采样请使用 requestTap，不可伪装为离线分析");
        return false;
    }
    const QJsonObject signal = request.value(QStringLiteral("signal")).toObject();
    const QString context = signal.value(QStringLiteral("context")).toString(QStringLiteral("mix"));
    if (context != QStringLiteral("mix") && context != QStringLiteral("solo") &&
        context != QStringLiteral("reference")) {
        error = QStringLiteral("分析上下文无效");
        return false;
    }
    const QJsonArray modalities = request.value(QStringLiteral("modalities")).toArray();
    const QSet<QString> supportedOutputs{
        QStringLiteral("audio"), QStringLiteral("metrics"), QStringLiteral("routing"),
        QStringLiteral("envelope"), QStringLiteral("midi"), QStringLiteral("automation")};
    if (modalities.size() > supportedOutputs.size()) {
        error = QStringLiteral("分析输出数量超出限制");
        return false;
    }
    for (const auto& item : modalities) {
        if (!item.isString() || !supportedOutputs.contains(item.toString())) {
            error = QStringLiteral("分析输出不受支持");
            return false;
        }
    }
    const QJsonArray views = request.value(QStringLiteral("views")).toArray();
    const QSet<QString> supportedViews{
        QStringLiteral("waveform"), QStringLiteral("spectrum"), QStringLiteral("spectrogram"),
        QStringLiteral("phase"), QStringLiteral("piano_roll"), QStringLiteral("automation"),
        QStringLiteral("device_chain"), QStringLiteral("mixer")};
    if (views.size() > supportedViews.size()) {
        error = QStringLiteral("分析视图数量超出限制");
        return false;
    }
    for (const auto& item : views) {
        if (!item.isString() || !supportedViews.contains(item.toString())) {
            error = QStringLiteral("未知分析视图，不会自动替换");
            return false;
        }
    }
    const QJsonArray taps = request.value(QStringLiteral("taps")).toArray();
    if (taps.size() > kMaximumProbeIds) {
        error = QStringLiteral("内部观测点数量超出限制");
        return false;
    }
    for (const auto& item : taps) {
        if (!item.isString() || !safeIdentifier(item.toString())) {
            error = QStringLiteral("内部观测点 ID 无效");
            return false;
        }
    }
    qint64 previewPoints{};
    if (!finiteInteger(request.value(QStringLiteral("tap_preview_points")), 0,
                       kMaximumPreviewPoints, previewPoints)) {
        if (request.contains(QStringLiteral("tap_preview_points"))) {
            error = QStringLiteral("采样预览点数量必须在 0 到 512 之间");
            return false;
        }
        previewPoints = 0;
    }
    if (previewPoints > 0 && taps.isEmpty()) {
        error = QStringLiteral("未请求内部观测点，不能生成采样预览");
        return false;
    }
    qint64 fftSize{};
    qint64 hopSize{};
    if (request.contains(QStringLiteral("fftSize")) &&
        !finiteInteger(request.value(QStringLiteral("fftSize")), 16, 65'536, fftSize)) {
        error = QStringLiteral("FFT 长度无效");
        return false;
    }
    if (request.contains(QStringLiteral("hopSize")) &&
        !finiteInteger(request.value(QStringLiteral("hopSize")), 1, 65'536, hopSize)) {
        error = QStringLiteral("FFT 步长无效");
        return false;
    }
    if (hopSize != 0 && fftSize != 0 && hopSize > fftSize) {
        error = QStringLiteral("FFT 步长不得大于 FFT 长度");
        return false;
    }
    qint64 width = 1280;
    qint64 height = 720;
    if (request.contains(QStringLiteral("width")) &&
        !finiteInteger(request.value(QStringLiteral("width")), 64, 4096, width)) {
        error = QStringLiteral("图像宽度无效");
        return false;
    }
    if (request.contains(QStringLiteral("height")) &&
        !finiteInteger(request.value(QStringLiteral("height")), 64, 4096, height)) {
        error = QStringLiteral("图像高度无效");
        return false;
    }
    if (width * height > 16'000'000) {
        error = QStringLiteral("图像尺寸超出限制");
        return false;
    }
    double gainDb{};
    if (request.contains(QStringLiteral("gainDb")) &&
        !finiteNumber(request.value(QStringLiteral("gainDb")), -24.0, 24.0, gainDb)) {
        error = QStringLiteral("分析增益超出允许范围");
        return false;
    }

    QJsonArray wireOutputs = modalities;
    if (wireOutputs.isEmpty()) wireOutputs.push_back(QStringLiteral("metrics"));
    QJsonObject wire{{QStringLiteral("branch"), branch},
                     {QStringLiteral("revision"), revision},
                     {QStringLiteral("start_frame"), static_cast<double>(startFrame)},
                     {QStringLiteral("end_frame"), static_cast<double>(endFrame)},
                     {QStringLiteral("sample_rate"), sampleRate},
                     {QStringLiteral("outputs"), wireOutputs},
                     {QStringLiteral("views"), views},
                     {QStringLiteral("taps"), taps},
                     {QStringLiteral("tap_preview_points"), static_cast<int>(previewPoints)},
                     {QStringLiteral("width"), static_cast<int>(width)},
                     {QStringLiteral("height"), static_cast<int>(height)}};
    if (!assignSignal(signal, studio_ ? studio_->project() : QJsonObject{}, wire, error)) return false;
    if (fftSize != 0 || hopSize != 0) {
        QJsonObject analysis;
        if (fftSize != 0) analysis.insert(QStringLiteral("fft_size"), static_cast<int>(fftSize));
        if (hopSize != 0) analysis.insert(QStringLiteral("fft_hop_size"), static_cast<int>(hopSize));
        wire.insert(QStringLiteral("analysis"), analysis);
    }
    if (request.contains(QStringLiteral("seed"))) {
        qint64 seed{};
        if (!finiteInteger(request.value(QStringLiteral("seed")), 0,
                           std::numeric_limits<qint32>::max(), seed)) {
            error = QStringLiteral("随机种子无效");
            return false;
        }
        wire.insert(QStringLiteral("seed"), static_cast<double>(seed));
    }
    if (request.contains(QStringLiteral("gainDb"))) wire.insert(QStringLiteral("gain_db"), gainDb);
    request = wire;
    return true;
}

bool ReviewController::validateTapRequest(QJsonObject& request, QString& error) const {
    if (blind_) {
        error = QStringLiteral("盲听期间不可请求会显示版本身份的实时采样");
        return false;
    }
    static const QSet<QString> allowedTapFields{
        QStringLiteral("nodeId"), QStringLiteral("durationMs"),
        QStringLiteral("branch"), QStringLiteral("revision")};
    for (auto it = request.begin(); it != request.end(); ++it) {
        if (!allowedTapFields.contains(it.key())) {
            error = QStringLiteral("实时采样包含不支持的字段");
            return false;
        }
    }
    if ((request.contains(QStringLiteral("nodeId")) &&
         !request.value(QStringLiteral("nodeId")).isString()) ||
        (request.contains(QStringLiteral("durationMs")) &&
         !request.value(QStringLiteral("durationMs")).isDouble()) ||
        (request.contains(QStringLiteral("branch")) &&
         !request.value(QStringLiteral("branch")).isString()) ||
        (request.contains(QStringLiteral("revision")) &&
         !request.value(QStringLiteral("revision")).isString())) {
        error = QStringLiteral("实时采样字段类型无效");
        return false;
    }
    const QString nodeId = request.value(QStringLiteral("nodeId")).toString();
    qint64 durationMs{};
    if (!safeIdentifier(nodeId) ||
        !finiteInteger(request.value(QStringLiteral("durationMs")), 1, 1000, durationMs)) {
        error = QStringLiteral("实时采样位置或持续时间无效");
        return false;
    }
    const QString branch = request.value(QStringLiteral("branch")).toString(
        studio_ ? studio_->branchName() : QString{});
    const QString revision = request.value(QStringLiteral("revision")).toString(
        studio_ ? studio_->revisionId() : QString{});
    if (!safeIdentifier(branch) || !safeIdentifier(revision)) {
        error = QStringLiteral("实时采样版本无效");
        return false;
    }
    request = {{QStringLiteral("branch"), branch},
               {QStringLiteral("revision"), revision},
               {QStringLiteral("source_id"), nodeId},
               {QStringLiteral("duration_ms"), static_cast<int>(durationMs)}};
    return true;
}

bool ReviewController::validateComparisonRequest(QJsonObject& request, QString& error,
                                                 PendingRequest& pending,
                                                 bool historicalPair) const {
    static const QSet<QString> allowed{
        QStringLiteral("members"), QStringLiteral("startFrame"),
        QStringLiteral("endFrame"), QStringLiteral("sampleRate"),
        QStringLiteral("signal"), QStringLiteral("modalities"),
        QStringLiteral("views"), QStringLiteral("taps"),
        QStringLiteral("match"), QStringLiteral("difference"),
        QStringLiteral("fftSize"), QStringLiteral("hopSize"),
        QStringLiteral("tap_preview_points"), QStringLiteral("width"),
        QStringLiteral("height"), QStringLiteral("seed")};
    for (auto it = request.begin(); it != request.end(); ++it) {
        if (!allowed.contains(it.key())) {
            error = QStringLiteral("比较请求包含不支持的字段");
            return false;
        }
    }
    qint64 startFrame{};
    if ((request.contains(QStringLiteral("members")) &&
         !request.value(QStringLiteral("members")).isArray()) ||
        (request.contains(QStringLiteral("signal")) &&
         !request.value(QStringLiteral("signal")).isObject()) ||
        (request.contains(QStringLiteral("modalities")) &&
         !request.value(QStringLiteral("modalities")).isArray()) ||
        (request.contains(QStringLiteral("views")) &&
         !request.value(QStringLiteral("views")).isArray()) ||
        (request.contains(QStringLiteral("taps")) &&
         !request.value(QStringLiteral("taps")).isArray()) ||
        (request.contains(QStringLiteral("match")) &&
         !request.value(QStringLiteral("match")).isObject()) ||
        (request.contains(QStringLiteral("difference")) &&
         !request.value(QStringLiteral("difference")).isObject())) {
        error = QStringLiteral("比较请求字段类型无效");
        return false;
    }
    qint64 endFrame{};
    int sampleRate{};
    const QJsonObject window{{QStringLiteral("startFrame"), request.value(QStringLiteral("startFrame"))},
                             {QStringLiteral("endFrame"), request.value(QStringLiteral("endFrame"))},
                             {QStringLiteral("sampleRate"), request.value(QStringLiteral("sampleRate"))}};
    if (!validateWindow(window, startFrame, endFrame, sampleRate)) {
        error = QStringLiteral("比较时间窗无效或超过 30 秒");
        return false;
    }
    const QJsonArray members = request.value(QStringLiteral("members")).toArray();
    if (members.size() < 2 || members.size() > 3) {
        error = QStringLiteral("比较需要原版及一到两个候选");
        return false;
    }
    if (historicalPair &&
        (!studio_ || blind_ || members.size() != 2 ||
         pending.historyEpoch != projectEpoch_ ||
         pending.historyBranch != studio_->branchName() ||
         pending.historyProjectPath != studio_->projectPath())) {
        error = QStringLiteral("历史比较只能使用当前工程与分支中显示的版本记录");
        return false;
    }
    QJsonArray wireMembers;
    for (qsizetype index = 0; index < members.size(); ++index) {
        if (!members.at(index).isObject()) {
            error = QStringLiteral("比较版本引用无效");
            return false;
        }
        const QJsonObject member = members.at(index).toObject();
        const QString branch = member.value(QStringLiteral("branch")).toString();
        const QString revision = member.value(QStringLiteral("revision")).toString();
        const QString baseRevision = member.value(QStringLiteral("base_revision")).toString();
        const QString transactionId = member.value(QStringLiteral("transaction_id")).toString();
        const bool committed = !revision.isEmpty() && baseRevision.isEmpty() && transactionId.isEmpty();
        const bool staged = revision.isEmpty() && !baseRevision.isEmpty() && !transactionId.isEmpty();
        if (!safeIdentifier(branch) || (committed == staged)) {
            error = QStringLiteral("比较成员必须是已提交版本或准确的暂存提案");
            return false;
        }
        if (historicalPair &&
            (!committed || branch != pending.historyBranch ||
             revision != (index == 0 ? pending.historyBeforeRevision
                                     : pending.historyAfterRevision))) {
            error = QStringLiteral("历史比较只接受精确的已提交前后版本");
            return false;
        }
        if (committed) {
            if (index == 0 && !historicalPair && studio_ &&
                (branch != studio_->branchName() || revision != studio_->revisionId())) {
                error = QStringLiteral("原版必须是当前宿主分支与版本");
                return false;
            }
            wireMembers.push_back(QJsonObject{{QStringLiteral("branch"), branch},
                                               {QStringLiteral("revision"), revision}});
            continue;
        }
        if (index == 0 || !safeIdentifier(baseRevision) || !safeIdentifier(transactionId)) {
            error = QStringLiteral("原版必须是已提交版本，暂存成员引用无效");
            return false;
        }
        bool exactPreview = false;
        for (const auto& trustedValue : previewsPrivate_) {
            const QJsonObject trusted = trustedValue.toObject();
            if (trusted.value(QStringLiteral("branch")).toString() == branch &&
                trusted.value(QStringLiteral("base_revision")).toString() == baseRevision &&
                trusted.value(QStringLiteral("transaction_id")).toString() == transactionId) {
                exactPreview = true;
                break;
            }
        }
        if (!exactPreview) {
            error = QStringLiteral("暂存提案已过期或不是宿主确认的准确事务");
            return false;
        }
        wireMembers.push_back(QJsonObject{{QStringLiteral("branch"), branch},
                                           {QStringLiteral("base_revision"), baseRevision},
                                           {QStringLiteral("transaction_id"), transactionId}});
    }

    QJsonObject wire{{QStringLiteral("members"), wireMembers},
                     {QStringLiteral("start_frame"), static_cast<double>(startFrame)},
                     {QStringLiteral("end_frame"), static_cast<double>(endFrame)},
                     {QStringLiteral("sample_rate"), sampleRate}};
    const QJsonObject signal = request.value(QStringLiteral("signal")).toObject();
    if (!assignSignal(signal, studio_ ? studio_->project() : QJsonObject{}, wire, error)) return false;
    const QJsonArray modalities = request.value(QStringLiteral("modalities")).toArray();
    const QSet<QString> supportedOutputs{
        QStringLiteral("audio"), QStringLiteral("metrics"), QStringLiteral("routing"),
        QStringLiteral("envelope"), QStringLiteral("midi"), QStringLiteral("automation")};
    for (const auto& output : modalities) {
        if (!output.isString() || !supportedOutputs.contains(output.toString())) {
            error = QStringLiteral("比较输出不受支持");
            return false;
        }
    }
    QJsonArray wireOutputs = modalities;
    if (wireOutputs.isEmpty()) wireOutputs.push_back(QStringLiteral("metrics"));
    wire.insert(QStringLiteral("outputs"), wireOutputs);
    const QJsonArray views = request.value(QStringLiteral("views")).toArray();
    const QSet<QString> supportedViews{
        QStringLiteral("waveform"), QStringLiteral("spectrum"), QStringLiteral("spectrogram"),
        QStringLiteral("phase"), QStringLiteral("piano_roll"), QStringLiteral("automation"),
        QStringLiteral("device_chain"), QStringLiteral("mixer")};
    for (const auto& view : views) {
        if (!view.isString() || !supportedViews.contains(view.toString())) {
            error = QStringLiteral("比较视图不受支持");
            return false;
        }
    }
    wire.insert(QStringLiteral("views"), views);
    const QJsonArray taps = request.value(QStringLiteral("taps")).toArray();
    if (taps.size() > kMaximumProbeIds) {
        error = QStringLiteral("比较内部观测点数量超出限制");
        return false;
    }
    for (const auto& tap : taps) {
        if (!tap.isString() || !safeIdentifier(tap.toString())) {
            error = QStringLiteral("比较内部观测点 ID 无效");
            return false;
        }
    }
    wire.insert(QStringLiteral("taps"), taps);
    qint64 previewPoints{};
    if (request.contains(QStringLiteral("tap_preview_points"))) {
        if (!finiteInteger(request.value(QStringLiteral("tap_preview_points")), 0,
                           kMaximumPreviewPoints, previewPoints) ||
            (previewPoints > 0 && taps.isEmpty())) {
            error = QStringLiteral("比较采样预览点数量无效");
            return false;
        }
        wire.insert(QStringLiteral("tap_preview_points"), static_cast<int>(previewPoints));
    }
    const QJsonObject match = request.value(QStringLiteral("match")).toObject();
    static const QSet<QString> allowedMatchFields{
        QStringLiteral("enabled"), QStringLiteral("true_peak_ceiling_dbtp"),
        QStringLiteral("silence_gate_lufs"), QStringLiteral("minimum_window_ms")};
    for (auto it = match.begin(); it != match.end(); ++it) {
        if (!allowedMatchFields.contains(it.key())) {
            error = QStringLiteral("响度匹配字段不受支持");
            return false;
        }
    }
    QJsonObject wireMatch;
    if (match.contains(QStringLiteral("enabled")) &&
        !match.value(QStringLiteral("enabled")).isBool()) {
        error = QStringLiteral("响度匹配开关必须是布尔值");
        return false;
    }
    wireMatch.insert(QStringLiteral("enabled"),
                     match.value(QStringLiteral("enabled")).toBool(true));
    double ceiling = -1.0;
    double gate = -70.0;
    double minimumWindow = 400.0;
    if (match.contains(QStringLiteral("true_peak_ceiling_dbtp")) &&
        !finiteNumber(match.value(QStringLiteral("true_peak_ceiling_dbtp")), -12.0, 0.0, ceiling)) {
        error = QStringLiteral("响度匹配峰值上限无效");
        return false;
    }
    if (match.contains(QStringLiteral("silence_gate_lufs")) &&
        !finiteNumber(match.value(QStringLiteral("silence_gate_lufs")), -120.0, -40.0, gate)) {
        error = QStringLiteral("响度匹配静音门限无效");
        return false;
    }
    if (match.contains(QStringLiteral("minimum_window_ms")) &&
        !finiteNumber(match.value(QStringLiteral("minimum_window_ms")), 100.0, 5000.0, minimumWindow)) {
        error = QStringLiteral("响度匹配最短窗口无效");
        return false;
    }
    wireMatch.insert(QStringLiteral("true_peak_ceiling_dbtp"), ceiling);
    wireMatch.insert(QStringLiteral("silence_gate_lufs"), gate);
    wireMatch.insert(QStringLiteral("minimum_window_ms"), minimumWindow);
    wire.insert(QStringLiteral("match"), wireMatch);
    if (request.contains(QStringLiteral("difference"))) {
        const QJsonObject difference = request.value(QStringLiteral("difference")).toObject();
        static const QSet<QString> allowedDifferenceFields{
            QStringLiteral("reference_index"), QStringLiteral("candidate_index"),
            QStringLiteral("reference_start_frame"), QStringLiteral("candidate_start_frame"),
            QStringLiteral("frame_count"), QStringLiteral("candidate_gain"), QStringLiteral("sign")};
        for (auto it = difference.begin(); it != difference.end(); ++it) {
            if (!allowedDifferenceFields.contains(it.key())) {
                error = QStringLiteral("差异对齐字段不受支持");
                return false;
            }
        }
        qint64 reference{};
        qint64 candidate{};
        qint64 referenceStart{};
        qint64 candidateStart{};
        qint64 frameCount{};
        double candidateGain{};
        const QString sign = difference.value(QStringLiteral("sign")).toString();
        if (!finiteInteger(difference.value(QStringLiteral("reference_index")), 0,
                           members.size() - 1, reference) ||
            !finiteInteger(difference.value(QStringLiteral("candidate_index")), 0,
                           members.size() - 1, candidate) ||
            reference == candidate ||
            !finiteInteger(difference.value(QStringLiteral("reference_start_frame")), 0,
                           std::numeric_limits<qint32>::max(), referenceStart) ||
            !finiteInteger(difference.value(QStringLiteral("candidate_start_frame")), 0,
                           std::numeric_limits<qint32>::max(), candidateStart) ||
            !finiteInteger(difference.value(QStringLiteral("frame_count")), 1,
                           kMaximumReviewFrames, frameCount) ||
            referenceStart < startFrame || candidateStart < startFrame ||
            referenceStart + frameCount > endFrame || candidateStart + frameCount > endFrame ||
            !finiteNumber(difference.value(QStringLiteral("candidate_gain")), 0.01, 10.0,
                          candidateGain) ||
            (sign != QStringLiteral("reference_minus_candidate") &&
             sign != QStringLiteral("candidate_minus_reference"))) {
            error = QStringLiteral("差异对齐参数无效");
            return false;
        }
        wire.insert(QStringLiteral("difference"), QJsonObject{
            {QStringLiteral("reference_index"), static_cast<int>(reference)},
            {QStringLiteral("candidate_index"), static_cast<int>(candidate)},
            {QStringLiteral("reference_start_frame"), static_cast<double>(referenceStart)},
            {QStringLiteral("candidate_start_frame"), static_cast<double>(candidateStart)},
            {QStringLiteral("frame_count"), static_cast<double>(frameCount)},
            {QStringLiteral("candidate_gain"), candidateGain},
            {QStringLiteral("sign"), sign}});
    }
    if (request.contains(QStringLiteral("fftSize")) || request.contains(QStringLiteral("hopSize"))) {
        qint64 fftSize{};
        qint64 hopSize{};
        if (!finiteInteger(request.value(QStringLiteral("fftSize")), 16, 65'536, fftSize) ||
            !finiteInteger(request.value(QStringLiteral("hopSize")), 1, 65'536, hopSize) ||
            hopSize > fftSize) {
            error = QStringLiteral("比较 FFT 设置无效");
            return false;
        }
        wire.insert(QStringLiteral("analysis"), QJsonObject{
            {QStringLiteral("fft_size"), static_cast<int>(fftSize)},
            {QStringLiteral("fft_hop_size"), static_cast<int>(hopSize)}});
    }
    qint64 width = 1280;
    qint64 height = 720;
    if (request.contains(QStringLiteral("width")) &&
        !finiteInteger(request.value(QStringLiteral("width")), 64, 4096, width)) {
        error = QStringLiteral("比较图像宽度无效");
        return false;
    }
    if (request.contains(QStringLiteral("height")) &&
        !finiteInteger(request.value(QStringLiteral("height")), 64, 4096, height)) {
        error = QStringLiteral("比较图像高度无效");
        return false;
    }
    if (width * height > 16'000'000) {
        error = QStringLiteral("比较图像尺寸超出限制");
        return false;
    }
    wire.insert(QStringLiteral("width"), static_cast<int>(width));
    wire.insert(QStringLiteral("height"), static_cast<int>(height));
    if (request.contains(QStringLiteral("seed"))) {
        qint64 seed{};
        if (!finiteInteger(request.value(QStringLiteral("seed")), 0,
                           std::numeric_limits<qint32>::max(), seed)) {
            error = QStringLiteral("比较随机种子无效");
            return false;
        }
        wire.insert(QStringLiteral("seed"), static_cast<double>(seed));
    }
    pending.startFrame = startFrame;
    pending.endFrame = endFrame;
    pending.sampleRate = sampleRate;
    pending.memberCount = members.size();
    pending.requestContext = signal;
    pending.expectedMembers = wireMembers;
    pending.expectedSignal = wire.value(QStringLiteral("signal")).toObject();
    pending.expectedChannel = wire.value(QStringLiteral("channel")).toString();
    if (blind_) {
        // Comparison details and member identity remain in this controller only.
    }
    request = wire;
    return true;
}

QJsonObject ReviewController::projectProvenance(const QJsonObject& result) {
    static const QStringList keys{
        QStringLiteral("observation_id"), QStringLiteral("project_id"),
        QStringLiteral("branch"), QStringLiteral("revision"),
        QStringLiteral("sample_rate"), QStringLiteral("frame_start"),
        QStringLiteral("frame_end"), QStringLiteral("frame_count"),
        QStringLiteral("signal_point"), QStringLiteral("channel"),
        QStringLiteral("render_mode"), QStringLiteral("pre_roll_frames"),
        QStringLiteral("delay_compensation_frames"), QStringLiteral("gain_db"),
        QStringLiteral("seed")};
    QJsonObject projection;
    for (const QString& key : keys) {
        if (result.contains(key)) projection.insert(key, safeProjectionValue(result.value(key)));
    }
    return projection;
}

QJsonObject ReviewController::publicAnalysisProjection(qulonglong epoch,
                                                       const QJsonObject& response) {
    const QJsonObject result = providerPayload(response);
    const QString jobId = providerJobId(response);
    QJsonObject projection = cleanMember(result);
    projection.remove(QStringLiteral("job_id"));
    projection.remove(QStringLiteral("idempotency_key"));
    projection.remove(QStringLiteral("request_id"));
    if (validOpaqueKey(jobId)) projection.insert(QStringLiteral("jobId"), jobId);
    else projection.remove(QStringLiteral("jobId"));
    projection.insert(QStringLiteral("projectEpoch"), static_cast<double>(epoch));
    projection.insert(QStringLiteral("state"), QStringLiteral("completed"));
    projection.insert(QStringLiteral("progress"), 1.0);
    projection.insert(QStringLiteral("stale"), false);
    return projection;
}

QJsonObject ReviewController::publicComparisonProjection(qulonglong epoch,
                                                          const QJsonObject& response) const {
    const QJsonObject result = providerPayload(response);
    QJsonObject projection;
    const QString jobId = providerJobId(response);
    if (!blind_ && validOpaqueKey(jobId)) projection.insert(QStringLiteral("jobId"), jobId);
    if (!blind_) {
        const QString groupId = result.value(QStringLiteral("group_id")).toString();
        if (safeIdentifier(groupId)) {
            projection.insert(QStringLiteral("group_id"), groupId);
            projection.insert(QStringLiteral("groupId"), groupId);
        }
    }
    if (!blind_ && comparisonHistory_) {
        projection.insert(QStringLiteral("historyPair"), QJsonObject{
            {QStringLiteral("branch"), comparisonHistoryBranch_},
            {QStringLiteral("beforeRevision"), comparisonHistoryBeforeRevision_},
            {QStringLiteral("afterRevision"), comparisonHistoryAfterRevision_}});
    }
    projection.insert(QStringLiteral("projectEpoch"), static_cast<double>(epoch));
    projection.insert(QStringLiteral("state"), QStringLiteral("completed"));
    projection.insert(QStringLiteral("progress"), 1.0);
    projection.insert(QStringLiteral("stale"), false);
    if (!blind_ && result.contains(QStringLiteral("observation_id")))
        projection.insert(QStringLiteral("observation_id"), result.value(QStringLiteral("observation_id")));
    if (result.contains(QStringLiteral("modality_activity")))
        projection.insert(QStringLiteral("modality_activity"), safeProjectionValue(result.value(QStringLiteral("modality_activity"))));
    if (result.contains(QStringLiteral("heard"))) projection.insert(QStringLiteral("heard"), result.value(QStringLiteral("heard")));
    if (result.contains(QStringLiteral("difference")) && !blind_)
        projection.insert(QStringLiteral("difference"), safeProjectionValue(result.value(QStringLiteral("difference"))));

    QJsonObject window;
    const QJsonArray members = result.value(QStringLiteral("members")).toArray();
    if (!members.isEmpty()) {
        const QJsonObject first = members.at(0).toObject();
        window.insert(QStringLiteral("startFrame"), first.value(QStringLiteral("frame_start")));
        window.insert(QStringLiteral("endFrame"), first.value(QStringLiteral("frame_end")));
        window.insert(QStringLiteral("frameCount"), first.value(QStringLiteral("frame_count")));
        window.insert(QStringLiteral("sampleRate"), first.value(QStringLiteral("sample_rate")));
    }
    projection.insert(QStringLiteral("window"), window);
    const QJsonObject match = result.value(QStringLiteral("match")).toObject();

    QJsonArray observationIds;
    QJsonArray slotModels;
    for (qsizetype index = 0; index < members.size(); ++index) {
        const QJsonObject member = members.at(index).toObject();
        const int neutralSlot = neutralSlotForActual(static_cast<int>(index));
        QJsonObject slot{{QStringLiteral("slot"), neutralSlot},
                         {QStringLiteral("label"), blind_
                              ? QStringLiteral("试听位 %1").arg(neutralSlot + 1)
                              : firstText(member, {"label", "branch"})},
                         {QStringLiteral("available"), true}};
        const QString observationId = member.value(QStringLiteral("observation_id")).toString();
        if (!observationId.isEmpty()) observationIds.push_back(observationId);
        if (!blind_) {
            slot.insert(QStringLiteral("memberIndex"), static_cast<int>(index));
            for (const QString& key : {QStringLiteral("branch"), QStringLiteral("revision"),
                                       QStringLiteral("base_revision"), QStringLiteral("transaction_id"),
                                       QStringLiteral("preview"), QStringLiteral("committed"),
                                       QStringLiteral("member_id"), QStringLiteral("observation_id"),
                                       QStringLiteral("sample_rate"), QStringLiteral("frame_start"),
                                       QStringLiteral("frame_end"), QStringLiteral("frame_count"),
                                       QStringLiteral("signal_point"), QStringLiteral("channel"),
                                       QStringLiteral("tempo_map"), QStringLiteral("time_signature_map"),
                                       QStringLiteral("clock"), QStringLiteral("clock_snapshot")}) {
                if (member.contains(key)) slot.insert(key, safeProjectionValue(member.value(key)));
            }
            const QJsonObject projectedMetrics = comparisonMetrics(member, match);
            if (!projectedMetrics.isEmpty())
                slot.insert(QStringLiteral("metrics"), safeProjectionValue(projectedMetrics));
            for (const QString& key : {QStringLiteral("outputs"), QStringLiteral("views"),
                                       QStringLiteral("taps"), QStringLiteral("artifacts")}) {
                if (member.contains(key)) slot.insert(key, safeProjectionValue(member.value(key)));
            }
        }
        slotModels.push_back(slot);
    }
    projection.insert(QStringLiteral("slots"), sortedSlots(slotModels));
    if (!blind_) projection.insert(QStringLiteral("observationIds"), observationIds);

    const bool matchingAvailable = match.value(QStringLiteral("enabled")).toBool(false);
    projection.insert(QStringLiteral("matchingAvailable"), matchingAvailable);
    if (matchingEnabled_) projection.insert(QStringLiteral("matchingEnabled"), matchingEnabled_);
    if (match.contains(QStringLiteral("disable_reason")) || match.contains(QStringLiteral("reason"))) {
        QString reason = firstText(match, {"disable_reason"});
        if (reason.isEmpty() || reason == QStringLiteral("none"))
            reason = firstText(match, {"reason"});
        projection.insert(QStringLiteral("matchingReason"), blind_
            ? QStringLiteral("当前片段不适合自动响度匹配") : reason);
    } else {
        projection.insert(QStringLiteral("matchingReason"), QString{});
    }
    if (!blind_ && !match.isEmpty()) projection.insert(QStringLiteral("match"), safeProjectionValue(match));
    if (result.contains(QStringLiteral("difference")) && blind_)
        projection.remove(QStringLiteral("difference"));
    return projection;
}

QJsonObject ReviewController::redactedComparison(QJsonObject model) {
    model.remove(QStringLiteral("group_id"));
    model.remove(QStringLiteral("groupId"));
    model.remove(QStringLiteral("members"));
    model.remove(QStringLiteral("match"));
    model.remove(QStringLiteral("difference"));
    model.remove(QStringLiteral("jobId"));
    model.remove(QStringLiteral("observation_id"));
    model.remove(QStringLiteral("observationIds"));
    QJsonArray slotModels;
    const QJsonArray existing = model.value(QStringLiteral("slots")).toArray();
    for (const auto& value : existing) {
        const QJsonObject source = value.toObject();
        const int index = source.value(QStringLiteral("slot")).toInt();
        slotModels.push_back(QJsonObject{{QStringLiteral("slot"), index},
                                    {QStringLiteral("label"), QStringLiteral("试听位 %1").arg(index + 1)},
                                    {QStringLiteral("available"), source.value(QStringLiteral("available")).toBool()}});
    }
    model.insert(QStringLiteral("slots"), slotModels);
    return model;
}

void ReviewController::regeneratePermutation(int memberCount) {
    slotToMember_.clear();
    memberToSlot_.clear();
    if (memberCount <= 0 || memberCount > 3) return;
    slotToMember_.reserve(static_cast<std::size_t>(memberCount));
    for (int index = 0; index < memberCount; ++index) slotToMember_.push_back(index);
    if (blind_ && memberCount > 1) {
        for (int index = memberCount - 1; index > 0; --index) {
            const int other = static_cast<int>(QRandomGenerator::system()->bounded(
                static_cast<quint32>(index + 1)));
            std::swap(slotToMember_[static_cast<std::size_t>(index)],
                      slotToMember_[static_cast<std::size_t>(other)]);
        }
    }
    memberToSlot_.resize(static_cast<std::size_t>(memberCount));
    for (int slot = 0; slot < memberCount; ++slot)
        memberToSlot_[static_cast<std::size_t>(slotToMember_[static_cast<std::size_t>(slot)])] = slot;
}

void ReviewController::rebuildComparisonVisibility() {
    if (comparisonPrivate_.isEmpty()) {
        comparison_ = {};
        compareProvenance_ = {};
        return;
    }
    comparison_ = publicComparisonProjection(projectEpoch_, comparisonPrivate_);
    if (blind_) compareProvenance_ = {};
    else {
        const QJsonObject result = providerPayload(comparisonPrivate_);
        compareProvenance_ = QJsonObject{
            {QStringLiteral("members"), safeProjectionValue(result.value(QStringLiteral("members")))}};
    }
    comparison_.insert(QStringLiteral("stale"), compareStale_);
    if (compareStale_) comparison_.insert(QStringLiteral("stale"), true);
}


void ReviewController::updateStaleness() {
    if (!studio_) return;
    const QString currentPath = studio_->projectPath();
    const bool projectAvailable = !currentPath.isEmpty();
    const QString currentBranch = studio_->branchName();
    const QString currentRevision = studio_->revisionId();
    if (pendingComparison_ && pendingComparison_->historicalComparison &&
        (!projectAvailable || pendingComparison_->historyEpoch != projectEpoch_ ||
         pendingComparison_->historyBranch != currentBranch ||
         pendingComparison_->historyProjectPath != currentPath)) {
        const QString staleRequestId = comparisonRequestId_;
        comparisonRequestId_.clear();
        pendingComparison_.reset();
        compareBusy_ = false;
        compareProgress_ = 0.0;
        comparisonGroupReady_ = !comparisonGroupId_.isEmpty();
        if (!staleRequestId.isEmpty() && hostCallbacks_.cancelComparison)
            hostCallbacks_.cancelComparison(staleRequestId, projectEpoch_);
        setCompareError(QStringLiteral("历史比较所属的工程或分支已变化，准备结果已作废。"));
    }
    if (!projectAvailable) {
        if (comparisonHistory_) {
            comparisonHistoryInvalidated_ = true;
            compareStale_ = true;
            if (monitorKind_ == QStringLiteral("comparison") &&
                monitorGroupId_ == comparisonGroupId_ && (monitorActive_ || monitorStartPending_))
                stopMonitor();
            if (!comparisonPrivate_.isEmpty()) rebuildComparisonVisibility();
            emit comparisonChanged();
        }
        return;
    }
    analysisStale_ = !analysisProvenancePrivate_.isEmpty() &&
        (analysisProvenancePrivate_.value(QStringLiteral("branch")).toString() != currentBranch ||
         analysisProvenancePrivate_.value(QStringLiteral("revision")).toString() != currentRevision);
    const QJsonObject result = providerPayload(comparisonPrivate_);
    const QJsonArray members = result.value(QStringLiteral("members")).toArray();
    if (comparisonHistory_) {
        const bool historyContextMatches = comparisonHistoryEpoch_ == projectEpoch_ &&
            comparisonHistoryBranch_ == currentBranch &&
            comparisonHistoryProjectPath_ == studio_->projectPath();
        if (!historyContextMatches) comparisonHistoryInvalidated_ = true;
        compareStale_ = comparisonHistoryInvalidated_ || !historyContextMatches;
        if (compareStale_ && monitorKind_ == QStringLiteral("comparison") &&
            monitorGroupId_ == comparisonGroupId_ && (monitorActive_ || monitorStartPending_))
            stopMonitor();
    } else {
        compareStale_ = !members.isEmpty();
        if (!members.isEmpty()) {
            const QJsonObject original = members.at(0).toObject();
            compareStale_ = original.value(QStringLiteral("branch")).toString() != currentBranch ||
                            original.value(QStringLiteral("revision")).toString() != currentRevision;
        }
    }
    if (!members.isEmpty()) {
        for (const auto& value : members) {
            const QJsonObject member = value.toObject();
            if (!member.value(QStringLiteral("preview")).toBool(false)) continue;
            bool stillTrusted = false;
            for (const auto& trustedValue : previewsPrivate_) {
                const QJsonObject trusted = trustedValue.toObject();
                if (trusted.value(QStringLiteral("branch")).toString() == member.value(QStringLiteral("branch")).toString() &&
                    trusted.value(QStringLiteral("base_revision")).toString() == member.value(QStringLiteral("base_revision")).toString() &&
                    trusted.value(QStringLiteral("transaction_id")).toString() == member.value(QStringLiteral("transaction_id")).toString()) {
                    stillTrusted = true;
                    break;
                }
            }
            if (!stillTrusted) compareStale_ = true;
        }
    }
    if (!analysis_.isEmpty()) analysis_.insert(QStringLiteral("stale"), analysisStale_);
    if (!comparisonPrivate_.isEmpty()) rebuildComparisonVisibility();
    emit analysisChanged();
    emit comparisonChanged();
}

void ReviewController::setAnalysisError(QString error) {
    analysisErrorPrivate_ = std::move(error);
    analysisError_ = blind_ && !analysisErrorPrivate_.isEmpty()
        ? QStringLiteral("分析不可用") : analysisErrorPrivate_;
    emit analysisChanged();
}

void ReviewController::setCompareError(QString error) {
    compareErrorPrivate_ = std::move(error);
    compareError_ = blind_ && !compareErrorPrivate_.isEmpty()
        ? QStringLiteral("比较不可用") : compareErrorPrivate_;
    emit comparisonChanged();
}


int ReviewController::actualMemberForSlot(int slot) const noexcept {
    if (slot < 0 || static_cast<std::size_t>(slot) >= slotToMember_.size()) return -1;
    return slotToMember_[static_cast<std::size_t>(slot)];
}

int ReviewController::neutralSlotForActual(int member) const noexcept {
    if (member < 0 || static_cast<std::size_t>(member) >= memberToSlot_.size()) return -1;
    return memberToSlot_[static_cast<std::size_t>(member)];
}

QString ReviewController::requestAnalysis(const QJsonObject& input) {
    if (analysisBusy_) cancelAnalysis();
    QJsonObject request = input;
    QString error;
    if (!validateAnalysisRequest(request, error)) {
        setAnalysisError(std::move(error));
        return {};
    }
    if (!hostCallbacks_.submitAnalysis) {
        setAnalysisError(QStringLiteral("Studio 审听服务不可用"));
        return {};
    }
    const QString requestId = newRequestId();
    request.insert(QStringLiteral("idempotency_key"), newRequestId());
    const QJsonObject window = input.value(QStringLiteral("window")).toObject();
    qint64 startFrame{};
    qint64 endFrame{};
    int sampleRate{};
    (void)validateWindow(window, startFrame, endFrame, sampleRate);
    PendingRequest pending;
    pending.id = requestId;
    pending.branch = request.value(QStringLiteral("branch")).toString();
    pending.revision = request.value(QStringLiteral("revision")).toString();
    pending.startFrame = startFrame;
    pending.endFrame = endFrame;
    pending.sampleRate = sampleRate;
    pending.requestContext = input.value(QStringLiteral("signal")).toObject();
    pending.expectedSignal = request.value(QStringLiteral("signal")).toObject();
    pending.expectedChannel = request.value(QStringLiteral("channel")).toString();
    pendingAnalysis_ = pending;
    analysisRequestId_ = requestId;
    analysisBusy_ = true;
    analysisProgress_ = 0.0;
    analysisError_.clear();
    analysisErrorPrivate_.clear();
    analysisAuditionError_.clear();
    emit analysisChanged();
    hostCallbacks_.submitAnalysis(requestId, projectEpoch_, request);
    return requestId;
}

void ReviewController::cancelAnalysis() {
    if (analysisRequestId_.isEmpty()) return;
    if (hostCallbacks_.cancelAnalysis) hostCallbacks_.cancelAnalysis(analysisRequestId_, projectEpoch_);
    analysisRequestId_.clear();
    pendingAnalysis_.reset();
    analysisBusy_ = false;
    analysisProgress_ = 0.0;
    setAnalysisError(QStringLiteral("分析任务已取消"));
}

QString ReviewController::requestTap(const QJsonObject& input) {
    if (tapBusy_) cancelTap();
    QJsonObject request = input;
    QString error;
    if (!validateTapRequest(request, error)) {
        tapError_ = blind_ ? QStringLiteral("实时采样不可用") : error;
        emit tapChanged();
        return {};
    }
    if (!hostCallbacks_.submitTap) {
        tapError_ = QStringLiteral("Studio 实时采样服务不可用");
        emit tapChanged();
        return {};
    }
    const QString requestId = newRequestId();
    PendingRequest pending;
    pending.id = requestId;
    pending.branch = request.value(QStringLiteral("branch")).toString();
    pending.revision = request.value(QStringLiteral("revision")).toString();
    pendingTap_ = std::move(pending);
    tapRequestId_ = requestId;
    tapBusy_ = true;
    tapError_.clear();
    emit tapChanged();
    hostCallbacks_.submitTap(requestId, projectEpoch_, request);
    return requestId;
}

void ReviewController::cancelTap() {
    if (tapRequestId_.isEmpty()) return;
    if (hostCallbacks_.cancelTap) hostCallbacks_.cancelTap(tapRequestId_, projectEpoch_);
    tapRequestId_.clear();
    pendingTap_.reset();
    tapBusy_ = false;
    tapError_ = QStringLiteral("实时采样已取消");
    emit tapChanged();
}

QString ReviewController::requestComparison(const QJsonObject& input) {
    return submitComparisonRequest(input, PendingRequest{}, false);
}

QString ReviewController::requestHistoricalComparison(const QJsonObject& options,
                                                       const QString& branch,
                                                       const QString& beforeRevision,
                                                       const QString& afterRevision,
                                                       const QString& projectPath,
                                                       qulonglong displayedEpoch) {
    if (blind_) {
        setCompareError(QStringLiteral("盲听期间不可准备历史版本比较"));
        return {};
    }
    if (!studio_ || !safeIdentifier(branch) || !safeIdentifier(beforeRevision) ||
        !safeIdentifier(afterRevision) || beforeRevision == afterRevision ||
        projectPath.isEmpty() || projectPath != studio_->projectPath() ||
        displayedEpoch != projectEpoch_ || branch != studio_->branchName()) {
        setCompareError(QStringLiteral("历史比较所依据的工程或分支已变化，请从当前历史记录重新选择。"));
        return {};
    }
    if (options.contains(QStringLiteral("members"))) {
        setCompareError(QStringLiteral("历史比较成员必须由 Studio 历史记录确定"));
        return {};
    }

    int beforeCount = 0;
    int afterCount = 0;
    QJsonObject afterRecord;
    for (const auto& value : studio_->history()) {
        const QJsonObject record = value.toObject();
        const QString revision = record.value(QStringLiteral("revision")).toString();
        if (revision == beforeRevision) ++beforeCount;
        if (revision == afterRevision) {
            ++afterCount;
            afterRecord = record;
        }
    }
    const QJsonArray parents = afterRecord.value(QStringLiteral("parents")).toArray();
    if (beforeCount != 1 || afterCount != 1 || parents.isEmpty() ||
        parents.at(0).toString() != beforeRevision) {
        setCompareError(QStringLiteral("历史比较仅接受当前显示历史中的已提交事务及其第一父版本"));
        return {};
    }

    QJsonObject request = options;
    request.insert(QStringLiteral("members"), QJsonArray{
        QJsonObject{{QStringLiteral("branch"), branch},
                    {QStringLiteral("revision"), beforeRevision}},
        QJsonObject{{QStringLiteral("branch"), branch},
                    {QStringLiteral("revision"), afterRevision}}});
    PendingRequest pending;
    pending.historicalComparison = true;
    pending.historyBranch = branch;
    pending.historyBeforeRevision = beforeRevision;
    pending.historyAfterRevision = afterRevision;
    pending.historyProjectPath = projectPath;
    pending.historyEpoch = displayedEpoch;
    return submitComparisonRequest(request, std::move(pending), true);
}

QString ReviewController::submitComparisonRequest(const QJsonObject& input,
                                                   PendingRequest pending,
                                                   bool historicalPair) {
    if (monitorActive_ || monitorStartPending_) {
        setCompareError(QStringLiteral("请先停止当前试听再更换比较组"));
        return {};
    }
    if (compareBusy_) cancelComparison();
    QJsonObject request = input;
    QString error;
    if (!validateComparisonRequest(request, error, pending, historicalPair)) {
        setCompareError(std::move(error));
        return {};
    }
    if (!hostCallbacks_.submitComparison) {
        setCompareError(QStringLiteral("Studio 比较服务不可用"));
        return {};
    }
    const QString requestId = newRequestId();
    request.insert(QStringLiteral("idempotency_key"), newRequestId());
    pending.id = requestId;
    pending.branch = studio_ ? studio_->branchName() : QString{};
    pending.revision = studio_ ? studio_->revisionId() : QString{};
    pendingComparison_ = pending;
    comparisonRequestId_ = requestId;
    comparisonGroupReady_ = false;
    compareBusy_ = true;
    compareProgress_ = 0.0;
    compareError_.clear();
    compareErrorPrivate_.clear();
    monitorStatus_.clear();
    emit comparisonChanged();
    hostCallbacks_.submitComparison(requestId, projectEpoch_, request);
    return requestId;
}

void ReviewController::cancelComparison() {
    if (comparisonRequestId_.isEmpty()) return;
    if (hostCallbacks_.cancelComparison)
        hostCallbacks_.cancelComparison(comparisonRequestId_, projectEpoch_);
    comparisonRequestId_.clear();
    pendingComparison_.reset();
    compareBusy_ = false;
    comparisonGroupReady_ = !comparisonGroupId_.isEmpty();
    compareProgress_ = 0.0;
    setCompareError(QStringLiteral("比较任务已取消"));
}

void ReviewController::setBlind(bool enabled) {
    if (!enabled) {
        reveal();
        return;
    }
    if (blind_) return;
    blind_ = true;
    clearAudibleIdentity();

    const QString analysisCancelId = analysisRequestId_;
    const QString tapCancelId = tapRequestId_;
    const bool cancelHistoryComparison = pendingComparison_ &&
        pendingComparison_->historicalComparison;
    const QString comparisonCancelId = cancelHistoryComparison ? comparisonRequestId_ : QString{};
    if (cancelHistoryComparison) {
        comparisonRequestId_.clear();
        pendingComparison_.reset();
        compareBusy_ = false;
        compareProgress_ = 0.0;
        comparisonGroupReady_ = !comparisonGroupId_.isEmpty();
        compareErrorPrivate_ = QStringLiteral("历史比较因进入盲听而取消");
    }
    analysisRequestId_.clear();
    tapRequestId_.clear();
    pendingAnalysis_.reset();
    pendingTap_.reset();
    analysisBusy_ = false;
    tapBusy_ = false;
    analysisProgress_ = 0.0;
    if (!analysisCancelId.isEmpty()) {
        analysisErrorPrivate_ = QStringLiteral("分析任务因进入盲听而取消");
        analysisError_ = QStringLiteral("分析不可用");
    }
    if (!tapCancelId.isEmpty()) {
        tapErrorPrivate_ = QStringLiteral("实时采样因进入盲听而取消");
        tapError_ = QStringLiteral("实时采样不可用");
    }

    const bool stopNonComparison = monitorKind_ == QStringLiteral("analysis") &&
        (!analysisAuditionJobId_.isEmpty() || !monitorAnalysisJobId_.isEmpty() ||
         monitorActive_ || monitorStartPending_);
    const QString oldGroupId = monitorGroupId_;
    const QString analysisJobId = !monitorAnalysisJobId_.isEmpty()
        ? monitorAnalysisJobId_ : analysisAuditionJobId_;
    const qulonglong oldMonitorEpoch = monitorGroupEpoch_ != 0
        ? monitorGroupEpoch_ : projectEpoch_;
    regeneratePermutation(comparisonMemberCount_);
    analysis_ = {};
    analysisProvenance_ = {};
    analysisError_ = analysisErrorPrivate_.isEmpty() ? QString{} : QStringLiteral("分析不可用");
    tap_ = {};
    tapError_ = tapErrorPrivate_.isEmpty() ? QString{} : QStringLiteral("实时采样不可用");
    previews_ = {};
    if (comparisonPrivate_.isEmpty()) comparison_ = {};
    else comparison_ = redactedComparison(publicComparisonProjection(
        projectEpoch_, comparisonPrivate_));
    compareProvenance_ = {};
    compareError_ = compareErrorPrivate_.isEmpty() ? QString{} : QStringLiteral("比较不可用");
    if (!monitorMeasurementPrivate_.isEmpty()) {
        const QJsonObject report = monitorMeasurementPrivate_;
        monitorMeasurement_ = {{QStringLiteral("kind"), monitorKind_},
                               {QStringLiteral("cursor"), report.value(QStringLiteral("cursor"))},
                               {QStringLiteral("sampleRate"), report.value(QStringLiteral("sampleRate"))},
                               {QStringLiteral("fadeProgress"), report.value(QStringLiteral("fadeProgress"))},
                               {QStringLiteral("paused"), monitorPaused_},
                               {QStringLiteral("repeating"), report.value(QStringLiteral("repeating"))},
                               {QStringLiteral("matchingEnabled"), report.value(QStringLiteral("matchingEnabled"))}};
    }
    const double monitorFade = monitorMeasurementPrivate_.value(QStringLiteral("fadeProgress")).toDouble(
        monitorMeasurementPrivate_.value(QStringLiteral("fade_progress")).toDouble(1.0));
    audibleSlot_ = monitorKind_ == QStringLiteral("comparison") && !monitorPaused_ &&
                   monitorMeasurementPrivate_.value(QStringLiteral("audible")).toBool(false) &&
                   monitorFade >= 1.0
        ? neutralSlotForActual(monitorMeasurementPrivate_.value(QStringLiteral("selectedMember")).toInt(
              monitorMeasurementPrivate_.value(QStringLiteral("selected_member")).toInt(-1))) : -1;
    requestedSlot_ = monitorKind_ == QStringLiteral("comparison")
        ? neutralSlotForActual(requestedActualMember_) : -1;

    if (!analysisCancelId.isEmpty() && hostCallbacks_.cancelAnalysis)
        hostCallbacks_.cancelAnalysis(analysisCancelId, projectEpoch_);
    if (!tapCancelId.isEmpty() && hostCallbacks_.cancelTap)
        hostCallbacks_.cancelTap(tapCancelId, projectEpoch_);
    if (!comparisonCancelId.isEmpty() && hostCallbacks_.cancelComparison)
        hostCallbacks_.cancelComparison(comparisonCancelId, projectEpoch_);
    if (stopNonComparison) {
        if (!monitorStopRequested_) {
            monitorStatus_ = QStringLiteral("正在停止分析试听");
            if (!oldGroupId.isEmpty() && hostCallbacks_.stopAudition) {
                monitorStopRequested_ = true;
                monitorGroupStopSent_ = true;
                hostCallbacks_.stopAudition(oldGroupId, oldMonitorEpoch);
            } else if (!analysisJobId.isEmpty() && hostCallbacks_.stopAnalysisAudition) {
                monitorStopRequested_ = true;
                monitorGroupStopSent_ = false;
                hostCallbacks_.stopAnalysisAudition(analysisJobId, oldMonitorEpoch);
            }
        } else {
            monitorStatus_ = QStringLiteral("正在停止试听");
        }
    } else if (monitorStopRequested_)
        monitorStatus_ = QStringLiteral("正在停止旧工程试听");
    else if (monitorPaused_) monitorStatus_ = QStringLiteral("试听已暂停");
    else if (monitorActive_ || monitorStartPending_) monitorStatus_ = QStringLiteral("试听中");
    else monitorStatus_.clear();
    emit blindChanged();
    emit analysisChanged();
    emit tapChanged();
    emit previewsChanged();
    emit comparisonChanged();
    emit monitorChanged();
}

void ReviewController::reveal() {
    if (!blind_) return;
    blind_ = false;
    emit blindChanged();
    analysis_ = analysisPrivate_;
    analysisProvenance_ = analysisProvenancePrivate_;
    analysisError_ = analysisErrorPrivate_;
    tap_ = tapPrivate_;
    tapError_ = tapErrorPrivate_;
    previews_ = previewsPrivate_;
    if (comparisonPrivate_.isEmpty()) comparison_ = {};
    else comparison_ = publicComparisonProjection(projectEpoch_, comparisonPrivate_);
    compareProvenance_ = comparisonPrivate_.isEmpty() ? QJsonObject{} : QJsonObject{
        {QStringLiteral("members"), safeProjectionValue(providerPayload(comparisonPrivate_).value(QStringLiteral("members")))}};
    compareError_ = compareErrorPrivate_;
    monitorMeasurement_ = monitorMeasurementPrivate_;
    monitorMeasurement_.remove(QStringLiteral("group_id"));
    monitorMeasurement_.remove(QStringLiteral("selectedMember"));
    monitorMeasurement_.remove(QStringLiteral("selected_member"));
    if (monitorKind_ == QStringLiteral("comparison"))
        monitorMeasurement_.insert(QStringLiteral("audibleSlot"), audibleSlot_);
    const double monitorFade = monitorMeasurementPrivate_.value(QStringLiteral("fadeProgress")).toDouble(
        monitorMeasurementPrivate_.value(QStringLiteral("fade_progress")).toDouble(1.0));
    audibleSlot_ = monitorKind_ == QStringLiteral("comparison") && !monitorPaused_ &&
                   monitorMeasurementPrivate_.value(QStringLiteral("audible")).toBool(false) &&
                   monitorFade >= 1.0
        ? neutralSlotForActual(monitorMeasurementPrivate_.value(QStringLiteral("selectedMember")).toInt(
              monitorMeasurementPrivate_.value(QStringLiteral("selected_member")).toInt(-1))) : -1;
    requestedSlot_ = monitorKind_ == QStringLiteral("comparison")
        ? neutralSlotForActual(requestedActualMember_) : -1;
    emit analysisChanged();
    emit previewsChanged();
    emit comparisonChanged();
    emit monitorChanged();
}

void ReviewController::auditionSlot(int neutralSlot) {
    if (compareBusy_) {
        monitorStatus_ = QStringLiteral("比较任务仍在处理中");
        emit monitorChanged();
        return;
    }
    if (!comparisonGroupReady_ || comparisonGroupId_.isEmpty()) {
        monitorStatus_ = QStringLiteral("请先准备完整的比较试听组");
        emit monitorChanged();
        return;
    }
    if (comparisonHistory_ && compareStale_) {
        monitorStatus_ = QStringLiteral("历史比较所属的工程或分支已变化，无法继续试听");
        emit monitorChanged();
        return;
    }
    const int actual = actualMemberForSlot(neutralSlot);
    if (actual < 0) return;
    const bool existingLease = monitorActive_ || monitorStartPending_;
    if (existingLease && monitorStopRequested_) {
        monitorStatus_ = QStringLiteral("正在停止试听");
        emit monitorChanged();
        return;
    }
    if (existingLease &&
        (monitorGroupId_ != comparisonGroupId_ || monitorGroupEpoch_ != projectEpoch_)) {
        monitorStatus_ = QStringLiteral("请先停止当前试听");
        emit monitorChanged();
        return;
    }
    requestedSlot_ = neutralSlot;
    requestedActualMember_ = actual;
    monitorKind_ = QStringLiteral("comparison");
    monitorStatus_ = QStringLiteral("正在切换比较试听");
    if (!existingLease) {
        monitorGroupId_ = comparisonGroupId_;
        monitorGroupEpoch_ = projectEpoch_;
        monitorReportSequence_ = -1;
        monitorReportEpoch_ = 0;
        monitorStopRequested_ = false;
        monitorGroupStopSent_ = false;
        monitorAnalysisJobId_.clear();
        monitorAnalysisObservationId_.clear();
        monitorStartPending_ = true;
        monitorMeasurementPrivate_ = {};
        monitorMeasurement_ = {{QStringLiteral("kind"), QStringLiteral("comparison")},
                               {QStringLiteral("pending"), true}};
    }
    bool submitted = false;
    if (existingLease) {
        if (hostCallbacks_.selectComparisonMember) {
            hostCallbacks_.selectComparisonMember(comparisonGroupId_, projectEpoch_, actual);
            submitted = true;
        }
    } else if (hostCallbacks_.startComparisonAudition) {
        hostCallbacks_.startComparisonAudition(comparisonGroupId_, projectEpoch_, actual,
                                               0, matchingEnabled_, repeatEnabled_);
        submitted = true;
    }
    if (!submitted) {
        if (!existingLease) {
            monitorStartPending_ = false;
            monitorGroupId_.clear();
            monitorGroupEpoch_ = 0;
            monitorReportSequence_ = -1;
            monitorMeasurement_ = {};
            monitorMeasurementPrivate_ = {};
            monitorStopRequested_ = false;
            monitorGroupStopSent_ = false;
            monitorAnalysisJobId_.clear();
            monitorAnalysisObservationId_.clear();
            monitorKind_.clear();
            requestedSlot_ = -1;
            requestedActualMember_ = -1;
        }
        monitorStatus_ = QStringLiteral("Studio 试听服务不可用");
    }
    emit monitorChanged();
}

void ReviewController::auditionAnalysis() {
    if (blind_) return;
    if (monitorKind_ == QStringLiteral("analysis") &&
        (monitorActive_ || monitorStartPending_)) {
        stopMonitor();
        return;
    }
    if (analysisAuditionJobId_.isEmpty() || analysisAuditionObservationId_.isEmpty()) {
        monitorStatus_ = QStringLiteral("此分析结果没有可用的试听音频");
        analysisAuditionError_ = QStringLiteral("此分析结果没有可用的试听音频，请重新分析并选择包含音频的输出。");
        emit analysisChanged();
        emit monitorChanged();
        return;
    }
    if (monitorActive_ || monitorStartPending_) {
        monitorStatus_ = QStringLiteral("请先停止当前试听");
        analysisAuditionError_ = QStringLiteral("请先停止当前试听，再试听分析结果。");
        emit analysisChanged();
        emit monitorChanged();
        return;
    }
    monitorKind_ = QStringLiteral("analysis");
    monitorGroupId_.clear();
    monitorAnalysisJobId_ = analysisAuditionJobId_;
    monitorAnalysisObservationId_ = analysisAuditionObservationId_;
    monitorGroupEpoch_ = projectEpoch_;
    monitorReportSequence_ = -1;
    monitorReportEpoch_ = 0;
    monitorStopRequested_ = false;
    monitorGroupStopSent_ = false;
    monitorStartPending_ = true;
    monitorMeasurementPrivate_ = {};
    monitorMeasurement_ = {{QStringLiteral("kind"), QStringLiteral("analysis")},
                           {QStringLiteral("pending"), true}};
    requestedActualMember_ = -1;
    requestedSlot_ = -1;
    monitorStatus_ = QStringLiteral("正在准备分析试听");
    analysisAuditionError_.clear();
    emit analysisChanged();
    if (!hostCallbacks_.auditionAnalysis) {
        monitorStartPending_ = false;
        monitorGroupEpoch_ = 0;
        monitorStopRequested_ = false;
        monitorGroupStopSent_ = false;
        monitorAnalysisJobId_.clear();
        monitorAnalysisObservationId_.clear();
        monitorKind_.clear();
        monitorMeasurement_ = {};
        monitorMeasurementPrivate_ = {};
        monitorStatus_ = QStringLiteral("Studio 分析试听服务不可用");
        analysisAuditionError_ = QStringLiteral("分析试听服务不可用，请检查服务后重试。");
        emit analysisChanged();
        emit monitorChanged();
        return;
    }
    hostCallbacks_.auditionAnalysis(monitorAnalysisJobId_,
                                    monitorAnalysisObservationId_, monitorGroupEpoch_);
    emit monitorChanged();
}

void ReviewController::inspectRevealedBranch(int neutralSlot) {
    if (blind_) return;
    for (const auto& value : comparison_.value(QStringLiteral("slots")).toArray()) {
        const QJsonObject slot = value.toObject();
        if (slot.value(QStringLiteral("slot")).toInt(-1) != neutralSlot ||
            slot.value(QStringLiteral("preview")).toBool(false)) continue;
        const QString branch = slot.value(QStringLiteral("branch")).toString();
        const QString revision = slot.value(QStringLiteral("revision")).toString();
        if (safeIdentifier(branch) && safeIdentifier(revision))
            emit inspectBranch(branch, revision);
        return;
    }
}

void ReviewController::setMatching(bool enabled) {
    if (!comparisonGroupReady_ || comparisonGroupId_.isEmpty() ||
        (monitorGroupEpoch_ != 0 && monitorGroupEpoch_ != projectEpoch_)) return;
    if (enabled && !comparison_.value(QStringLiteral("matchingAvailable")).toBool(false)) {
        monitorStatus_ = QStringLiteral("当前试听组无法可靠匹配");
        emit monitorChanged();
        return;
    }
    if (matchingEnabled_ == enabled) return;
    if (monitorKind_ == QStringLiteral("comparison") && monitorGroupId_ == comparisonGroupId_ &&
        !hostCallbacks_.setComparisonMatching) {
        monitorStatus_ = QStringLiteral("Studio 监听控制不可用");
        emit monitorChanged();
        return;
    }
    matchingEnabled_ = enabled;
    if (monitorKind_ == QStringLiteral("comparison") && monitorGroupId_ == comparisonGroupId_)
        hostCallbacks_.setComparisonMatching(comparisonGroupId_, projectEpoch_, enabled);
    emit monitorChanged();
}

void ReviewController::setRepeating(bool enabled) {
    if (!comparisonGroupReady_ || comparisonGroupId_.isEmpty() ||
        (monitorGroupEpoch_ != 0 && monitorGroupEpoch_ != projectEpoch_)) return;
    if (repeatEnabled_ == enabled) return;
    if (monitorKind_ == QStringLiteral("comparison") && monitorGroupId_ == comparisonGroupId_ &&
        !hostCallbacks_.setComparisonRepeating) {
        monitorStatus_ = QStringLiteral("Studio 监听控制不可用");
        emit monitorChanged();
        return;
    }
    repeatEnabled_ = enabled;
    if (monitorKind_ == QStringLiteral("comparison") && monitorGroupId_ == comparisonGroupId_)
        hostCallbacks_.setComparisonRepeating(comparisonGroupId_, projectEpoch_, enabled);
    emit monitorChanged();
}

void ReviewController::stopMonitor() {
    if ((!monitorActive_ && !monitorStartPending_) || monitorStopRequested_) return;
    const qulonglong leaseEpoch = monitorGroupEpoch_ != 0 ? monitorGroupEpoch_ : projectEpoch_;
    if (!monitorGroupId_.isEmpty()) {
        if (!hostCallbacks_.stopAudition) {
            monitorStatus_ = QStringLiteral("Studio 试听服务不可用");
            emit monitorChanged();
            return;
        }
        monitorStatus_ = QStringLiteral("正在淡出试听");
        monitorStopRequested_ = true;
        monitorGroupStopSent_ = true;
        hostCallbacks_.stopAudition(monitorGroupId_, leaseEpoch);
    } else if (monitorKind_ == QStringLiteral("analysis") &&
               !monitorAnalysisJobId_.isEmpty()) {
        if (!hostCallbacks_.stopAnalysisAudition) {
            monitorStatus_ = QStringLiteral("Studio 试听服务不可用");
            emit monitorChanged();
            return;
        }
        monitorStatus_ = QStringLiteral("正在取消分析试听");
        monitorStopRequested_ = true;
        monitorGroupStopSent_ = false;
        hostCallbacks_.stopAnalysisAudition(monitorAnalysisJobId_, leaseEpoch);
    } else {
        return;
    }
    emit monitorChanged();
}
void ReviewController::pauseMonitor(bool paused) {
    if (monitorGroupId_.isEmpty() || !monitorActive_ ||
        monitorGroupEpoch_ != projectEpoch_) return;
    if (!hostCallbacks_.setAuditionPaused) {
        monitorStatus_ = QStringLiteral("Studio 监听控制不可用");
        emit monitorChanged();
        return;
    }
    hostCallbacks_.setAuditionPaused(monitorGroupId_, monitorGroupEpoch_, paused);
    monitorStatus_ = paused ? QStringLiteral("正在暂停试听") : QStringLiteral("正在恢复试听");
    emit monitorChanged();
}

void ReviewController::setMonitorVisible(bool visible) {
    monitorVisible_ = visible;
}

QUrl ReviewController::imageUri(const QString& jobId, const QString& artifactId) const {
    if (blind_ || !validOpaqueKey(jobId) || !validOpaqueKey(artifactId)) return {};
    const bool fromAnalysis = analysisPrivate_.value(QStringLiteral("jobId")).toString() == jobId &&
        containsImageArtifact(analysisPrivate_, artifactId);
    const QString compareJobId = providerJobId(comparisonPrivate_);
    const bool fromCompare = validOpaqueKey(compareJobId) && compareJobId == jobId &&
        containsImageArtifact(comparisonPrivate_, artifactId);
    if (!fromAnalysis && !fromCompare) return {};
    const QString encodedJob = QString::fromLatin1(QUrl::toPercentEncoding(jobId));
    const QString encodedArtifact = QString::fromLatin1(QUrl::toPercentEncoding(artifactId));
    return QUrl(QStringLiteral("image://divisi-review/%1/%2").arg(encodedJob, encodedArtifact));
}

void ReviewController::setReviewRange(qint64 startFrame, qint64 endFrame, int sampleRate) {
    if (startFrame < 0 || endFrame <= startFrame ||
        sampleRate < kMinimumReviewRate || sampleRate > kMaximumReviewRate ||
        endFrame - startFrame > static_cast<qint64>(sampleRate) * 30) return;
    emit rangeSelected(startFrame, endFrame, sampleRate);
}

void ReviewController::deliverAnalysisProgress(const QString& requestId, qulonglong epoch,
                                               double progress, const QString& status) {
    if (requestId != analysisRequestId_ || epoch != projectEpoch_) return;
    analysisProgress_ = std::clamp(std::isfinite(progress) ? progress : 0.0, 0.0, 1.0);
    Q_UNUSED(status);
    emit analysisChanged();
}

void ReviewController::deliverAnalysisResult(const QString& requestId, qulonglong epoch,
                                             const QJsonObject& response) {
    if (requestId != analysisRequestId_ || epoch != projectEpoch_) return;
    analysisBusy_ = false;
    analysisProgress_ = 1.0;
    analysisRequestId_.clear();
    const QJsonObject result = providerPayload(response);
    const QString state = result.value(QStringLiteral("state")).toString();
    if (state == QStringLiteral("failed") || state == QStringLiteral("cancelled") ||
        result.contains(QStringLiteral("error"))) {
        const QJsonObject error = result.value(QStringLiteral("error")).toObject();
        setAnalysisError(firstText(error, {"message"}) .isEmpty()
            ? result.value(QStringLiteral("error")).toString(QStringLiteral("分析任务失败"))
            : firstText(error, {"message"}));
        pendingAnalysis_.reset();
        return;
    }
    qint64 responseStart{};
    qint64 responseEnd{};
    qint64 responseCount{};
    qint64 responseRate{};
    const bool matchesPending = pendingAnalysis_ &&
        safeIdentifier(result.value(QStringLiteral("observation_id")).toString()) &&
        result.value(QStringLiteral("branch")).toString() == pendingAnalysis_->branch &&
        result.value(QStringLiteral("revision")).toString() == pendingAnalysis_->revision &&
        finiteInteger(result.value(QStringLiteral("frame_start")), 0,
                      std::numeric_limits<qint32>::max(), responseStart) &&
        finiteInteger(result.value(QStringLiteral("frame_end")), 1,
                      std::numeric_limits<qint32>::max(), responseEnd) &&
        finiteInteger(result.value(QStringLiteral("frame_count")), 1,
                      kMaximumReviewFrames, responseCount) &&
        finiteInteger(result.value(QStringLiteral("sample_rate")), kMinimumReviewRate,
                      kMaximumReviewRate, responseRate) &&
        responseStart == pendingAnalysis_->startFrame &&
        responseEnd == pendingAnalysis_->endFrame &&
        responseCount == responseEnd - responseStart &&
        responseRate == pendingAnalysis_->sampleRate &&
        signalMatches(pendingAnalysis_->expectedSignal, result.value(QStringLiteral("signal"))) &&
        result.value(QStringLiteral("channel")).toString() == pendingAnalysis_->expectedChannel;
    if (!matchesPending) {
        pendingAnalysis_.reset();
        setAnalysisError(QStringLiteral("分析结果与提交的版本或时间窗不一致，未发布"));
        return;
    }
    analysisPrivate_ = publicAnalysisProjection(epoch, response);
    analysisProvenancePrivate_ = projectProvenance(result);
    if (pendingAnalysis_) {
        analysisProvenancePrivate_.insert(QStringLiteral("requestedContext"),
            safeProjectionValue(pendingAnalysis_->requestContext));
        analysisPrivate_.insert(QStringLiteral("requestedContext"),
            safeProjectionValue(pendingAnalysis_->requestContext));
    }
    analysisAuditionJobId_ = providerJobId(response);
    if (!validOpaqueKey(analysisAuditionJobId_)) analysisAuditionJobId_.clear();
    analysisAuditionObservationId_ = result.value(QStringLiteral("observation_id")).toString();
    analysisStale_ = false;
    analysisErrorPrivate_.clear();
    analysisError_.clear();
    analysisAuditionError_.clear();
    analysis_ = blind_ ? QJsonObject{} : analysisPrivate_;
    analysisProvenance_ = blind_ ? QJsonObject{} : analysisProvenancePrivate_;
    const QJsonArray artifacts = result.value(QStringLiteral("artifacts")).toArray();
    bool audioAvailable = false;
    for (const auto& artifactValue : artifacts) {
        const QJsonObject artifact = artifactValue.toObject();
        if (artifact.value(QStringLiteral("mime_type")).toString().startsWith(QStringLiteral("audio/")))
            audioAvailable = true;
    }
    if (!audioAvailable) {
        analysisAuditionJobId_.clear();
        analysisAuditionObservationId_.clear();
    }
    pendingAnalysis_.reset();
    emit analysisChanged();
    updateStaleness();
}

void ReviewController::deliverAnalysisError(const QString& requestId, qulonglong epoch,
                                            const QString& error) {
    if (requestId != analysisRequestId_ || epoch != projectEpoch_) return;
    analysisRequestId_.clear();
    pendingAnalysis_.reset();
    analysisBusy_ = false;
    analysisProgress_ = 0.0;
    setAnalysisError(error.isEmpty() ? QStringLiteral("分析任务失败") : error);
}

void ReviewController::deliverAnalysisCancelled(const QString& requestId, qulonglong epoch) {
    if (requestId != analysisRequestId_ || epoch != projectEpoch_) return;
    analysisRequestId_.clear();
    pendingAnalysis_.reset();
    analysisBusy_ = false;
    analysisProgress_ = 0.0;
    setAnalysisError(QStringLiteral("分析任务已取消"));
}

void ReviewController::deliverTapProgress(const QString& requestId, qulonglong epoch,
                                          double progress, const QString& status) {
    if (requestId != tapRequestId_ || epoch != projectEpoch_) return;
    Q_UNUSED(progress);
    Q_UNUSED(status);
    emit tapChanged();
}

void ReviewController::deliverTapResult(const QString& requestId, qulonglong epoch,
                                        const QJsonObject& response) {
    if (requestId != tapRequestId_ || epoch != projectEpoch_) return;
    tapBusy_ = false;
    tapRequestId_.clear();
    pendingTap_.reset();
    tapPrivate_ = realtimeTapProjection(providerPayload(response));
    tapErrorPrivate_.clear();
    tapError_ = blind_ ? QStringLiteral("实时采样不可用") : QString{};
    tap_ = blind_ ? QJsonObject{} : tapPrivate_;
    emit tapChanged();
}

void ReviewController::deliverTapError(const QString& requestId, qulonglong epoch,
                                       const QString& error) {
    if (requestId != tapRequestId_ || epoch != projectEpoch_) return;
    tapRequestId_.clear();
    pendingTap_.reset();
    tapBusy_ = false;
    tapErrorPrivate_ = error.isEmpty() ? QStringLiteral("实时采样失败") : error;
    tapError_ = blind_ ? QStringLiteral("实时采样不可用") : tapErrorPrivate_;
    emit tapChanged();
}

void ReviewController::deliverTapCancelled(const QString& requestId, qulonglong epoch) {
    if (requestId != tapRequestId_ || epoch != projectEpoch_) return;
    tapRequestId_.clear();
    pendingTap_.reset();
    tapBusy_ = false;
    tapErrorPrivate_ = QStringLiteral("实时采样已取消");
    tapError_ = blind_ ? QStringLiteral("实时采样不可用") : tapErrorPrivate_;
    emit tapChanged();
}

void ReviewController::deliverComparisonProgress(const QString& requestId, qulonglong epoch,
                                                double progress, const QString& status) {
    if (requestId != comparisonRequestId_ || epoch != projectEpoch_) return;
    compareProgress_ = std::clamp(std::isfinite(progress) ? progress : 0.0, 0.0, 1.0);
    Q_UNUSED(status);
    emit comparisonChanged();
}

void ReviewController::deliverComparisonResult(const QString& requestId, qulonglong epoch,
                                               const QJsonObject& response) {
    if (requestId != comparisonRequestId_ || epoch != projectEpoch_) return;
    if (pendingComparison_ && pendingComparison_->historicalComparison &&
        (blind_ || !studio_ || pendingComparison_->historyEpoch != projectEpoch_ ||
         pendingComparison_->historyBranch != studio_->branchName() ||
         pendingComparison_->historyProjectPath != studio_->projectPath())) {
        comparisonRequestId_.clear();
        pendingComparison_.reset();
        compareBusy_ = false;
        compareProgress_ = 0.0;
        comparisonGroupReady_ = !comparisonGroupId_.isEmpty();
        setCompareError(QStringLiteral("历史比较所属的工程、分支或模式已变化，结果已作废。"));
        return;
    }
    compareBusy_ = false;
    compareProgress_ = 1.0;
    comparisonRequestId_.clear();
    const QJsonObject result = providerPayload(response);
    const QString state = result.value(QStringLiteral("state")).toString();
    if (state == QStringLiteral("failed") || state == QStringLiteral("cancelled") ||
        result.contains(QStringLiteral("error"))) {
        const QJsonObject error = result.value(QStringLiteral("error")).toObject();
        setCompareError(firstText(error, {"message"}).isEmpty()
            ? result.value(QStringLiteral("error")).toString(QStringLiteral("比较任务失败"))
            : firstText(error, {"message"}));
        pendingComparison_.reset();
        comparisonGroupReady_ = !comparisonGroupId_.isEmpty();
        emit comparisonChanged();
        return;
    }

    const QJsonArray members = result.value(QStringLiteral("members")).toArray();
    const int expectedCount = pendingComparison_ ? pendingComparison_->memberCount : 0;
    const QJsonArray expectedMembers = pendingComparison_
        ? pendingComparison_->expectedMembers : QJsonArray{};
    bool complete = pendingComparison_ && members.size() == expectedCount &&
                    expectedMembers.size() == members.size() &&
                    members.size() >= 2 && members.size() <= 3;
    QSet<QString> memberIds;
    QSet<QString> observationIds;
    for (qsizetype index = 0; complete && index < members.size(); ++index) {
        const QJsonObject member = members.at(index).toObject();
        const QJsonObject expected = expectedMembers.at(index).toObject();
        const QString branch = member.value(QStringLiteral("branch")).toString();
        const QString revision = member.value(QStringLiteral("revision")).toString();
        const QString memberId = member.value(QStringLiteral("member_id")).toString();
        const QString observationId = member.value(QStringLiteral("observation_id")).toString();
        qint64 start{};
        qint64 end{};
        qint64 count{};
        qint64 rate{};
        const bool validWindow =
            finiteInteger(member.value(QStringLiteral("frame_start")), 0,
                          std::numeric_limits<qint32>::max(), start) &&
            finiteInteger(member.value(QStringLiteral("frame_end")), 1,
                          std::numeric_limits<qint32>::max(), end) &&
            finiteInteger(member.value(QStringLiteral("frame_count")), 1,
                          kMaximumReviewFrames, count) &&
            finiteInteger(member.value(QStringLiteral("sample_rate")), kMinimumReviewRate,
                          kMaximumReviewRate, rate);
        const QJsonValue previewValue = member.value(QStringLiteral("preview"));
        const QJsonValue committedValue = member.value(QStringLiteral("committed"));
        const QString expectedRevision = expected.value(QStringLiteral("revision")).toString();
        const QString expectedBase = expected.value(QStringLiteral("base_revision")).toString();
        const QString expectedTransaction = expected.value(QStringLiteral("transaction_id")).toString();
        const bool committedMember = !expectedRevision.isEmpty() &&
            branch == expected.value(QStringLiteral("branch")).toString() &&
            revision == expectedRevision && previewValue.isBool() && !previewValue.toBool() &&
            committedValue.isBool() && committedValue.toBool() &&
            !member.contains(QStringLiteral("base_revision")) &&
            !member.contains(QStringLiteral("transaction_id"));
        const bool stagedMember = expectedRevision.isEmpty() &&
            safeIdentifier(expectedBase) && safeIdentifier(expectedTransaction) &&
            branch == expected.value(QStringLiteral("branch")).toString() &&
            revision == expectedBase &&
            member.value(QStringLiteral("base_revision")).toString() == expectedBase &&
            member.value(QStringLiteral("transaction_id")).toString() == expectedTransaction &&
            previewValue.isBool() && previewValue.toBool() &&
            committedValue.isBool() && !committedValue.toBool();
        complete = safeIdentifier(branch) && safeIdentifier(revision) &&
            safeIdentifier(memberId) && safeIdentifier(observationId) &&
            !memberIds.contains(memberId) && !observationIds.contains(observationId) &&
            pendingComparison_ && validWindow && (committedMember || stagedMember) &&
            start == pendingComparison_->startFrame && end == pendingComparison_->endFrame &&
            count == end - start && rate == pendingComparison_->sampleRate &&
            member.value(QStringLiteral("channel")).toString() == pendingComparison_->expectedChannel;
        memberIds.insert(memberId);
        observationIds.insert(observationId);
    }
    if (!complete) {
        setCompareError(QStringLiteral("比较结果成员、版本或公共时间窗不一致，未发布试听组"));
        pendingComparison_.reset();
        comparisonGroupReady_ = !comparisonGroupId_.isEmpty();
        emit comparisonChanged();
        return;
    }

    const QString newGroupId = result.value(QStringLiteral("group_id")).toString();
    if (!safeIdentifier(newGroupId)) {
        setCompareError(QStringLiteral("宿主未返回可信试听组"));
        pendingComparison_.reset();
        comparisonGroupReady_ = !comparisonGroupId_.isEmpty();
        emit comparisonChanged();
        return;
    }
    comparisonHistory_ = pendingComparison_->historicalComparison;
    comparisonHistoryInvalidated_ = false;
    if (comparisonHistory_) {
        comparisonHistoryBranch_ = pendingComparison_->historyBranch;
        comparisonHistoryProjectPath_ = pendingComparison_->historyProjectPath;
        comparisonHistoryBeforeRevision_ = pendingComparison_->historyBeforeRevision;
        comparisonHistoryAfterRevision_ = pendingComparison_->historyAfterRevision;
        comparisonHistoryEpoch_ = pendingComparison_->historyEpoch;
    } else {
        comparisonHistoryBranch_.clear();
        comparisonHistoryProjectPath_.clear();
        comparisonHistoryBeforeRevision_.clear();
        comparisonHistoryAfterRevision_.clear();
        comparisonHistoryEpoch_ = 0;
    }
    comparisonPrivate_ = cleanMember(result);
    const QString providerJob = providerJobId(response);
    if (validOpaqueKey(providerJob))
        comparisonPrivate_.insert(QStringLiteral("job_id"), providerJob);
    else
        comparisonPrivate_.remove(QStringLiteral("job_id"));
    comparisonGroupId_ = newGroupId;
    comparisonMemberCount_ = members.size();
    regeneratePermutation(comparisonMemberCount_);
    requestedActualMember_ = -1;
    requestedSlot_ = -1;
    audibleSlot_ = -1;
    comparisonGroupReady_ = true;
    compareErrorPrivate_.clear();
    compareError_.clear();
    compareStale_ = false;
    monitorStatus_.clear();
    // Matching availability is a per-render result, not the user's persistent monitor option.
    comparison_ = publicComparisonProjection(epoch, comparisonPrivate_);
    if (blind_) comparison_ = redactedComparison(std::move(comparison_));
    const QJsonObject first = members.at(0).toObject();
    compareProvenance_ = blind_ ? QJsonObject{} : QJsonObject{
        {QStringLiteral("members"), safeProjectionValue(members)},
        {QStringLiteral("start_frame"), first.value(QStringLiteral("frame_start"))},
        {QStringLiteral("end_frame"), first.value(QStringLiteral("frame_end"))},
        {QStringLiteral("sample_rate"), first.value(QStringLiteral("sample_rate"))}};
    pendingComparison_.reset();
    emit comparisonChanged();
    updateStaleness();
}

void ReviewController::deliverComparisonError(const QString& requestId, qulonglong epoch,
                                              const QString& error) {
    if (requestId != comparisonRequestId_ || epoch != projectEpoch_) return;
    comparisonRequestId_.clear();
    pendingComparison_.reset();
    compareBusy_ = false;
    compareProgress_ = 0.0;
    comparisonGroupReady_ = !comparisonGroupId_.isEmpty();
    setCompareError(error.isEmpty() ? QStringLiteral("比较任务失败") : error);
}

void ReviewController::deliverComparisonCancelled(const QString& requestId, qulonglong epoch) {
    if (requestId != comparisonRequestId_ || epoch != projectEpoch_) return;
    comparisonRequestId_.clear();
    pendingComparison_.reset();
    compareBusy_ = false;
    compareProgress_ = 0.0;
    comparisonGroupReady_ = !comparisonGroupId_.isEmpty();
    setCompareError(QStringLiteral("比较任务已取消"));
}

void ReviewController::deliverMonitorPending(const QString& groupId, qulonglong epoch,
                                             const QString& kind) {
    if (!safeIdentifier(groupId) || epoch == 0 || !monitorStartPending_ ||
        epoch != monitorGroupEpoch_ || kind != monitorKind_ ||
        (kind != QStringLiteral("analysis") && kind != QStringLiteral("comparison")) ||
        (!monitorGroupId_.isEmpty() && groupId != monitorGroupId_)) return;
    monitorGroupId_ = groupId;
    if (kind == QStringLiteral("analysis")) {
        monitorAnalysisJobId_.clear();
        monitorAnalysisObservationId_.clear();
    }
    monitorMeasurementPrivate_ = {};
    monitorMeasurement_ = {{QStringLiteral("kind"), kind},
                           {QStringLiteral("pending"), true}};
    if (epoch == projectEpoch_ && !monitorStopRequested_)
        monitorStatus_ = QStringLiteral("试听已接受，等待音频边界");
    if (monitorStopRequested_ && !monitorGroupStopSent_ && hostCallbacks_.stopAudition) {
        monitorGroupStopSent_ = true;
        hostCallbacks_.stopAudition(groupId, epoch);
    }
    emit monitorChanged();
}

void ReviewController::deliverMonitorReport(const QString& groupId, qulonglong epoch,
                                            const QJsonObject& report) {
    if (!safeIdentifier(groupId) || epoch == 0 || monitorGroupId_.isEmpty() ||
        groupId != monitorGroupId_ || monitorGroupEpoch_ == 0 ||
        epoch != monitorGroupEpoch_ ||
        (monitorKind_ != QStringLiteral("analysis") &&
         monitorKind_ != QStringLiteral("comparison")) ||
        (!monitorActive_ && !monitorStartPending_)) return;

    const bool oldEpoch = epoch != projectEpoch_;
    const QJsonValue terminalValue = report.value(QStringLiteral("terminal"));
    if (report.contains(QStringLiteral("terminal")) && !terminalValue.isBool()) return;
    if (terminalValue.isBool() && terminalValue.toBool()) {
        qint64 sequence{};
        bool shutdownTermination{};
        if (!terminalMonitorReport(report, sequence, shutdownTermination) ||
            (!shutdownTermination && sequence <= monitorReportSequence_)) return;
        monitorActive_ = false;
        monitorStopRequested_ = false;
        monitorGroupStopSent_ = false;
        monitorStartPending_ = false;
        monitorPaused_ = false;
        requestedActualMember_ = -1;
        requestedSlot_ = -1;
        audibleSlot_ = -1;
        monitorGroupId_.clear();
        monitorAnalysisJobId_.clear();
        monitorAnalysisObservationId_.clear();
        monitorGroupEpoch_ = 0;
        monitorReportSequence_ = -1;
        monitorReportEpoch_ = 0;
        monitorMeasurement_ = {};
        monitorMeasurementPrivate_ = {};
        monitorKind_.clear();
        monitorStatus_ = QStringLiteral("试听已停止");
        clearAudibleIdentity();
        emit monitorChanged();
        return;
    }

    // Retired leases may only deliver their explicit terminal event. Never let
    // stale reports update the new project's measurements, status, or options.
    if (oldEpoch || report.contains(QStringLiteral("terminationReason"))) return;

    const QJsonValue requestedValue = report.value(QStringLiteral("requested"));
    const QJsonValue audibleValue = report.value(QStringLiteral("audible"));
    if (!requestedValue.isBool() || !audibleValue.isBool()) return;
    const bool requested = requestedValue.toBool();
    const bool audible = audibleValue.toBool();
    QJsonValue fadeValue = report.value(QStringLiteral("fadeProgress"));
    if (!fadeValue.isDouble()) fadeValue = report.value(QStringLiteral("fade_progress"));
    double fade = 1.0;
    if (!fadeValue.isUndefined() && !finiteNumber(fadeValue, 0.0, 1.0, fade)) return;
    const bool transportPlaying =
        report.value(QStringLiteral("transportPlaying")).isBool()
            ? report.value(QStringLiteral("transportPlaying")).toBool()
            : report.value(QStringLiteral("transport_playing")).toBool(false);
    const bool active = requested || audible || fade < 1.0;
    if (!active) return; // Nonterminal silent reports can be pre-start/stale.

    if (report.contains(QStringLiteral("reportSequence"))) {
        qint64 sequence{};
        if (!finiteInteger(report.value(QStringLiteral("reportSequence")), 0,
                           9'007'199'254'740'991LL, sequence) ||
            sequence <= monitorReportSequence_) return;
        monitorReportSequence_ = sequence;
    }
    monitorReportEpoch_ = epoch;
    monitorMeasurementPrivate_ = cleanMember(report);
    monitorMeasurementPrivate_.remove(QStringLiteral("group_id"));
    monitorMeasurementPrivate_.remove(QStringLiteral("groupId"));
    monitorStartPending_ = false;
    monitorActive_ = true;
    monitorPaused_ = requested && !transportPlaying && !audible && fade >= 1.0;
    const int actual = report.value(QStringLiteral("selectedMember")).toInt(
        report.value(QStringLiteral("selected_member")).toInt(-1));
    audibleSlot_ = monitorKind_ == QStringLiteral("comparison") && audible && fade >= 1.0
        ? neutralSlotForActual(actual) : -1;
    matchingEnabled_ = report.value(QStringLiteral("matchingEnabled")).toBool(
        report.value(QStringLiteral("matching_enabled")).toBool(matchingEnabled_));
    repeatEnabled_ = report.value(QStringLiteral("repeating")).toBool(
        report.value(QStringLiteral("repeat_enabled")).toBool(repeatEnabled_));
    if (monitorStopRequested_) {
        monitorStatus_ = QStringLiteral("正在淡出试听");
    } else if (monitorPaused_) {
        audibleSlot_ = -1;
        monitorStatus_ = QStringLiteral("试听已暂停");
    } else {
        monitorStatus_ = requested && !audible ? QStringLiteral("试听已请求，等待音频边界")
            : fade < 1.0 ? QStringLiteral("试听切换中")
            : audible ? QStringLiteral("试听中") : QStringLiteral("试听淡出中");
    }
    if (blind_) {
        monitorMeasurement_ = {{QStringLiteral("kind"), monitorKind_},
                               {QStringLiteral("cursor"), report.value(QStringLiteral("cursor"))},
                               {QStringLiteral("sampleRate"), report.value(QStringLiteral("sampleRate"))},
                               {QStringLiteral("fadeProgress"), fade},
                               {QStringLiteral("transportPlaying"), transportPlaying},
                               {QStringLiteral("paused"), monitorPaused_},
                               {QStringLiteral("repeating"), repeatEnabled_},
                               {QStringLiteral("matchingEnabled"), matchingEnabled_}};
    } else {
        monitorMeasurement_ = monitorMeasurementPrivate_;
        monitorMeasurement_.insert(QStringLiteral("kind"), monitorKind_);
        monitorMeasurement_.insert(QStringLiteral("paused"), monitorPaused_);
        monitorMeasurement_.remove(QStringLiteral("selected_member"));
        monitorMeasurement_.remove(QStringLiteral("selectedMember"));
    }
    const bool reviewAudible = monitorKind_ == QStringLiteral("comparison")
        ? audibleSlot_ >= 0
        : monitorKind_ == QStringLiteral("analysis") && audible && fade >= 1.0;
    if (blind_ || !reviewAudible) clearAudibleIdentity();
    emit monitorChanged();
}
void ReviewController::clearAudibleIdentity() {
    audibleBranchName_.clear();
    audibleRevisionId_.clear();
}

void ReviewController::deliverAudibleIdentity(const QString& branch,
                                               const QString& revision,
                                               qulonglong epoch) {
    if (epoch != projectEpoch_) return;
    const bool projectAvailable = studio_ && !studio_->projectPath().isEmpty();
    bool actualAudible = false;
    if (monitorKind_ == QStringLiteral("comparison")) {
        actualAudible = monitorReportEpoch_ == epoch && monitorActive_ && audibleSlot_ >= 0;
    } else if (monitorKind_ == QStringLiteral("analysis")) {
        const double fade = monitorMeasurementPrivate_.value(QStringLiteral("fadeProgress")).toDouble(
            monitorMeasurementPrivate_.value(QStringLiteral("fade_progress")).toDouble(1.0));
        actualAudible = monitorReportEpoch_ == epoch && monitorActive_ &&
            monitorMeasurementPrivate_.value(QStringLiteral("audible")).toBool(false) && fade >= 1.0;
    } else if (monitorKind_.isEmpty() && studio_) {
        actualAudible = studio_->playing();
    }
    if (blind_ || !projectAvailable || !actualAudible ||
        !safeIdentifier(branch) || !safeIdentifier(revision)) {
        const bool changed = !audibleBranchName_.isEmpty() || !audibleRevisionId_.isEmpty();
        clearAudibleIdentity();
        if (changed) emit monitorChanged();
        return;
    }
    if (audibleBranchName_ == branch && audibleRevisionId_ == revision) return;
    audibleBranchName_ = branch;
    audibleRevisionId_ = revision;
    emit monitorChanged();
}

void ReviewController::deliverMonitorError(const QString& groupId, qulonglong epoch,
                                           const QString& error) {
    if (epoch != projectEpoch_ || epoch != monitorGroupEpoch_ ||
        (!monitorActive_ && !monitorStartPending_) ||
        (monitorKind_ != QStringLiteral("analysis") &&
         monitorKind_ != QStringLiteral("comparison"))) return;
    // Studio uses providerJobId as the error ID only before an analysis lease
    // is bound; accept that failure only for the request-time pinned identity.
    const bool pendingAnalysisFailure =
        monitorKind_ == QStringLiteral("analysis") && monitorStartPending_ &&
        monitorGroupId_.isEmpty() && !monitorAnalysisJobId_.isEmpty() &&
        groupId == monitorAnalysisJobId_;
    const bool boundGroupFailure = !monitorGroupId_.isEmpty() && groupId == monitorGroupId_;
    if (!pendingAnalysisFailure && !boundGroupFailure) return;
    const bool analysisMonitorFailure = monitorKind_ == QStringLiteral("analysis");
    monitorActive_ = false;
    monitorStopRequested_ = false;
    monitorGroupStopSent_ = false;
    monitorStartPending_ = false;
    monitorPaused_ = false;
    requestedActualMember_ = -1;
    requestedSlot_ = -1;
    audibleSlot_ = -1;
    monitorGroupId_.clear();
    monitorAnalysisJobId_.clear();
    monitorAnalysisObservationId_.clear();
    monitorGroupEpoch_ = 0;
    monitorReportSequence_ = -1;
    monitorReportEpoch_ = 0;
    monitorMeasurement_ = {};
    monitorMeasurementPrivate_ = {};
    if (analysisMonitorFailure) {
        const bool pipeWireUnavailable =
            error == QStringLiteral("PipeWire输出当前不可用");
        if (blind_) {
            analysisAuditionError_ = QStringLiteral("试听不可用");
        } else if (pipeWireUnavailable) {
            analysisAuditionError_ = QStringLiteral(
                "音频输出未启用或未连接。请启用音频并连接 PipeWire 后再试听；当前分析结果仍可查看。");
        } else if (pendingAnalysisFailure) {
            analysisAuditionError_ = QStringLiteral(
                "试听启动失败，音频可能已过期或不可用，请重新分析后重试。");
        } else {
            analysisAuditionError_ = QStringLiteral("分析试听已停止，请检查音频输出后重试。");
        }
        monitorStatus_ = analysisAuditionError_;
    } else {
        monitorStatus_ = blind_ ? QStringLiteral("试听不可用")
                                : (error.isEmpty() ? QStringLiteral("试听不可用") : error);
    }
    monitorKind_.clear();
    clearAudibleIdentity();
    if (analysisMonitorFailure) emit analysisChanged();
    emit monitorChanged();
}


void ReviewController::setTrustedPreviews(const QJsonArray& incoming) {
    QJsonArray safe;
    for (const auto& value : incoming) {
        if (!value.isObject()) continue;
        const QJsonObject item = value.toObject();
        const QString branch = item.value(QStringLiteral("branch")).toString();
        const QString baseRevision = item.value(QStringLiteral("base_revision")).toString();
        const QString transactionId = item.value(QStringLiteral("transaction_id")).toString();
        const QString label = item.value(QStringLiteral("label")).toString();
        if (!safeIdentifier(branch) || !safeIdentifier(baseRevision) ||
            !safeIdentifier(transactionId) || label.size() > 128 ||
            label.contains(QChar::Null) || label.contains(QLatin1Char('/')) ||
            label.contains(QLatin1Char('\\'))) continue;
        safe.push_back(QJsonObject{{QStringLiteral("branch"), branch},
                                   {QStringLiteral("base_revision"), baseRevision},
                                   {QStringLiteral("transaction_id"), transactionId},
                                   {QStringLiteral("label"), label}});
        if (safe.size() == 32) break;
    }
    previewsPrivate_ = safe;
    previews_ = blind_ ? QJsonArray{} : previewsPrivate_;
    emit previewsChanged();
    updateStaleness();
}

void ReviewController::resetForProject() {
    const qulonglong nextEpoch = projectEpoch_ + 1 == 0 ? 1 : projectEpoch_ + 1;
    resetForProject(nextEpoch);
}

void ReviewController::resetForProject(qulonglong nextEpoch) {
    const qulonglong oldEpoch = projectEpoch_;
    const qulonglong oldMonitorEpoch = monitorGroupEpoch_ != 0 ? monitorGroupEpoch_ : oldEpoch;
    const bool oldMonitorNeedsStop = monitorActive_ || monitorStartPending_;
    const bool oldMonitorStopAlreadyRequested = monitorStopRequested_;
    const QString oldAnalysisRequest = analysisRequestId_;
    const QString oldTapRequest = tapRequestId_;
    const QString oldComparisonRequest = comparisonRequestId_;
    const QString oldAuditionGroup = monitorGroupId_;
    const QString oldAnalysisAudition = !monitorAnalysisJobId_.isEmpty()
        ? monitorAnalysisJobId_ : analysisAuditionJobId_;
    const bool oldAnalysisAuditionPending =
        monitorKind_ == QStringLiteral("analysis") && oldMonitorNeedsStop;

    projectEpoch_ = nextEpoch;
    if (projectEpoch_ == 0 || projectEpoch_ == oldEpoch) {
        projectEpoch_ = oldEpoch + 1;
        if (projectEpoch_ == 0) projectEpoch_ = 1;
    }
    clearAudibleIdentity();
    monitorReportEpoch_ = 0;
    analysisRequestId_.clear();
    tapRequestId_.clear();
    comparisonRequestId_.clear();
    pendingAnalysis_.reset();
    pendingTap_.reset();
    pendingComparison_.reset();
    analysisBusy_ = false;
    tapBusy_ = false;
    compareBusy_ = false;
    analysisProgress_ = 0.0;
    compareProgress_ = 0.0;
    analysis_ = {};
    analysisPrivate_ = {};
    analysisProvenance_ = {};
    analysisProvenancePrivate_ = {};
    analysisError_.clear();
    analysisErrorPrivate_.clear();
    analysisAuditionError_.clear();
    tap_ = {};
    tapPrivate_ = {};
    tapError_.clear();
    tapErrorPrivate_.clear();
    comparison_ = {};
    comparisonPrivate_ = {};
    compareProvenance_ = {};
    comparisonHistory_ = false;
    comparisonHistoryInvalidated_ = false;
    comparisonHistoryBranch_.clear();
    comparisonHistoryProjectPath_.clear();
    comparisonHistoryBeforeRevision_.clear();
    comparisonHistoryAfterRevision_.clear();
    comparisonHistoryEpoch_ = 0;
    compareError_.clear();
    compareErrorPrivate_.clear();
    previews_ = {};
    previewsPrivate_ = {};
    comparisonGroupId_.clear();
    comparisonGroupReady_ = false;
    comparisonMemberCount_ = 0;
    slotToMember_.clear();
    memberToSlot_.clear();
    analysisAuditionJobId_.clear();
    analysisAuditionObservationId_.clear();
    blind_ = false;
    requestedActualMember_ = -1;
    requestedSlot_ = -1;
    audibleSlot_ = -1;
    monitorMeasurementPrivate_ = {};
    monitorMeasurement_ = {};
    matchingEnabled_ = true;
    repeatEnabled_ = true;
    if (monitorActive_ || !monitorGroupId_.isEmpty()) {
        monitorStatus_ = QStringLiteral("正在停止旧工程试听");
        monitorPaused_ = false;
    } else {
        // No group lease was accepted; invalidate a pending analysis start
        // instead of leaving a stale, unfinishable monitor across epochs.
        monitorStatus_.clear();
        monitorActive_ = false;
        monitorStartPending_ = false;
        monitorKind_.clear();
        monitorPaused_ = false;
        monitorGroupId_.clear();
        monitorGroupEpoch_ = 0;
        monitorReportSequence_ = -1;
        monitorStopRequested_ = false;
        monitorGroupStopSent_ = false;
        monitorAnalysisJobId_.clear();
        monitorAnalysisObservationId_.clear();
    }

    // Invalidate all state/IDs before any callback can synchronously deliver a
    // late result; epoch checks then make every old job a no-op.
    if (!oldAnalysisRequest.isEmpty() && hostCallbacks_.cancelAnalysis)
        hostCallbacks_.cancelAnalysis(oldAnalysisRequest, oldEpoch);
    if (!oldTapRequest.isEmpty() && hostCallbacks_.cancelTap)
        hostCallbacks_.cancelTap(oldTapRequest, oldEpoch);
    if (!oldComparisonRequest.isEmpty() && hostCallbacks_.cancelComparison)
        hostCallbacks_.cancelComparison(oldComparisonRequest, oldEpoch);
    if (oldMonitorNeedsStop && !oldMonitorStopAlreadyRequested) {
        if (!oldAuditionGroup.isEmpty() && hostCallbacks_.stopAudition) {
            monitorStopRequested_ = true;
            monitorGroupStopSent_ = true;
            hostCallbacks_.stopAudition(oldAuditionGroup, oldMonitorEpoch);
        } else if (oldAnalysisAuditionPending && !oldAnalysisAudition.isEmpty() &&
                   hostCallbacks_.stopAnalysisAudition) {
            if (monitorActive_ || monitorStartPending_) {
                monitorStopRequested_ = true;
                monitorGroupStopSent_ = false;
            }
            hostCallbacks_.stopAnalysisAudition(oldAnalysisAudition, oldMonitorEpoch);
        }
    }

    emit projectEpochChanged();
    emit blindChanged();
    emit analysisChanged();
    emit tapChanged();
    emit comparisonChanged();
    emit previewsChanged();
    emit monitorChanged();
}

} // namespace divisi::desktop
