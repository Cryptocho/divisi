#include "studio_controller.hpp"

#include <divisi/commands.hpp>
#include <divisi/live.hpp>
#include <divisi/model.hpp>
#include <divisi/session.hpp>
#include <divisi/observation.hpp>

#include <nlohmann/json.hpp>

#include <QByteArray>
#include <QDir>
#include <QJsonDocument>
#include <QJsonParseError>
#include <QMetaObject>
#include <QPointer>
#include <QStandardPaths>
#include <QUuid>
#include <QVariant>
#include <QSet>
#include <QVector>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <optional>
#include <utility>
#include <limits>
#include <numeric>
#include <string_view>

namespace divisi::desktop {
namespace {
using Json = nlohmann::json;

QString uuid() {
    return QUuid::createUuid().toString(QUuid::WithoutBraces);
}

std::filesystem::path fsPath(const QString& text) {
    const QByteArray utf8 = text.toUtf8();
    return std::filesystem::path(std::string(utf8.constData(), static_cast<std::size_t>(utf8.size())));
}

QString qString(const std::string& text) {
    return QString::fromUtf8(text.data(), static_cast<qsizetype>(text.size()));
}

QJsonObject toQJsonObject(const Json& json) {
    const QByteArray bytes = QByteArray::fromStdString(json.dump());
    QJsonParseError error;
    const QJsonDocument document = QJsonDocument::fromJson(bytes, &error);
    return error.error == QJsonParseError::NoError && document.isObject()
        ? document.object() : QJsonObject{};
}

QJsonArray toQJsonArray(const Json& json) {
    const QByteArray bytes = QByteArray::fromStdString(json.dump());
    QJsonParseError error;
    const QJsonDocument document = QJsonDocument::fromJson(bytes, &error);
    return error.error == QJsonParseError::NoError && document.isArray()
        ? document.array() : QJsonArray{};
}

Json fromQJsonObject(const QJsonObject& object) {
    const QByteArray bytes = QJsonDocument(object).toJson(QJsonDocument::Compact);
    return Json::parse(bytes.constData(), bytes.constData() + bytes.size());
}

Json rpcEnvelope(const QString& method, const Json& params, std::uint64_t id) {
    return Json{{"jsonrpc", "2.0"}, {"id", id}, {"method", method.toStdString()}, {"params", params}};
}

QString rpcErrorText(const Json& response) {
    if (!response.is_object() || !response.contains("error")) return {};
    const auto& error = response.at("error");
    QString message = qString(error.value("message", std::string("Session 请求失败")));
    if (error.contains("data") && error.at("data").is_object()) {
        const QString code = qString(error.at("data").value("code", std::string{}));
        if (!code.isEmpty()) message = QStringLiteral("%1：%2").arg(code, message);
    }
    return message;
}

QString pathString(const std::filesystem::path& path) {
    const auto text = path.u8string();
    return QString::fromUtf8(reinterpret_cast<const char*>(text.data()),
                             static_cast<qsizetype>(text.size()));
}

QString projectsDirectory() {
    const QString root = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    const QString projects = QDir(root).filePath(QStringLiteral("Projects"));
    QDir().mkpath(projects);
    return projects;
}

QString newProjectPath() {
    return QDir(projectsDirectory()).filePath(QStringLiteral("Untitled-%1.divisi").arg(uuid()));
}

QString demoProjectPath() {
    return QDir(projectsDirectory()).filePath(QStringLiteral("Example.divisi"));
}

QJsonObject createDeviceCatalog() {
    QJsonObject catalog;
    const Json actual = divisi::deviceCatalog();
    for (const auto& device : actual) {
        const QString kind = qString(device.value("kind", std::string{}));
        QJsonArray parameters;
        for (const auto& parameter : device.value("parameters", Json::array())) {
            Json projection = parameter;
            if (projection.contains("default")) {
                projection["defaultValue"] = projection.at("default");
                projection.erase("default");
            }
            parameters.append(toQJsonObject(projection));
        }
        catalog.insert(kind, parameters);
    }
    return catalog;
}

double quarterNotes(const QJsonValue& value) {
    if (value.isDouble()) return value.toDouble();
    if (!value.isObject()) return 0.0;
    const QJsonObject time = value.toObject();
    const double denominator = time.value(QStringLiteral("denominator")).toDouble(1.0);
    if (denominator == 0.0) return 0.0;
    return time.value(QStringLiteral("numerator")).toDouble() / denominator;
}
Json rationalTime(double qn) {
    if (!std::isfinite(qn)) throw std::invalid_argument("musical position must be finite");
    constexpr std::int64_t denominator = 9600;
    const long double scaled = static_cast<long double>(qn) * denominator;
    if (scaled < static_cast<long double>(std::numeric_limits<std::int64_t>::min()) ||
        scaled > static_cast<long double>(std::numeric_limits<std::int64_t>::max()))
        throw std::out_of_range("musical position is outside the supported range");
    const auto numerator = static_cast<std::int64_t>(std::llround(scaled));
    const auto divisor = std::gcd(numerator < 0 ? -numerator : numerator, denominator);
    return Json{{"numerator", numerator / divisor}, {"denominator", denominator / divisor}};
}

void normalizeTime(Json& object, const char* key, const char* quarterNotesKey) {
    if (!object.is_object()) return;
    if (!object.contains(key) && object.contains(quarterNotesKey)) object[key] = object.at(quarterNotesKey);
    object.erase(quarterNotesKey);
    if (object.contains(key) && object.at(key).is_number()) object[key] = rationalTime(object.at(key).get<double>());
}

void normalizeOperationFields(Json& op) {
    if (!op.is_object()) return;
    const auto alias = [&op](const char* from, const char* to) {
        if (!op.contains(to) && op.contains(from)) op[to] = op.at(from);
        op.erase(from);
    };
    alias("clipId", "clip_id");
    alias("patternId", "pattern_id");
    alias("noteId", "note_id");
    alias("trackId", "track_id");
    alias("targetTrackId", "track_id");
    alias("newPatternId", "new_pattern_id");
    alias("newId", "new_id");
    normalizeTime(op, "start", "startQuarterNotes");
    normalizeTime(op, "length", "lengthQuarterNotes");
    if (op.contains("fields") && op["fields"].is_object()) {
        auto& fields = op["fields"];
        normalizeTime(fields, "start", "startQuarterNotes");
        normalizeTime(fields, "length", "lengthQuarterNotes");
        if (!fields.contains("track_id") && fields.contains("trackId")) fields["track_id"] = fields["trackId"];
        fields.erase("trackId");
    }
    for (const char* bodyKey : {"clip", "note", "pattern"}) {
        if (op.contains(bodyKey) && op[bodyKey].is_object()) {
            auto& body = op[bodyKey];
            if (std::string_view(bodyKey) == "clip") {
                if (!body.contains("track_id") && body.contains("trackId")) body["track_id"] = body["trackId"];
                if (!body.contains("pattern_id") && body.contains("patternId")) body["pattern_id"] = body["patternId"];
            }
            if (std::string_view(bodyKey) == "note") {
                normalizeTime(body, "start", "startQuarterNotes");
                normalizeTime(body, "length", "lengthQuarterNotes");
            }
            body.erase("trackId");
            body.erase("patternId");
        }
    }
}

struct TempoSegment {
    double at{};
    double bpm{120.0};
};

std::vector<TempoSegment> tempoSegments(const QJsonObject& project) {
    std::vector<TempoSegment> segments;
    const QJsonArray tempoMap = project.value(QStringLiteral("tempo_map")).toArray();
    segments.reserve(static_cast<std::size_t>(tempoMap.size()));
    for (const auto& value : tempoMap) {
        const QJsonObject point = value.toObject();
        const double bpm = point.value(QStringLiteral("bpm")).toDouble(120.0);
        if (bpm > 0.0 && std::isfinite(bpm))
            segments.push_back({quarterNotes(point.value(QStringLiteral("at"))), bpm});
    }
    std::sort(segments.begin(), segments.end(), [](const auto& a, const auto& b) { return a.at < b.at; });
    if (segments.empty() || segments.front().at > 0.0) segments.insert(segments.begin(), {0.0, 120.0});
    return segments;
}

std::uint64_t qnToFrame(double qn, const QJsonObject& project) {
    if (!std::isfinite(qn) || qn <= 0.0) return 0;
    const auto segments = tempoSegments(project);
    double frameCount = 0.0;
    double cursor = 0.0;
    double bpm = segments.front().bpm;
    for (const auto& segment : segments) {
        if (segment.at <= 0.0) { bpm = segment.bpm; continue; }
        if (segment.at >= qn) break;
        frameCount += (segment.at - cursor) * 60.0 * project.value(QStringLiteral("sample_rate")).toDouble(48000.0) / bpm;
        cursor = segment.at;
        bpm = segment.bpm;
    }
    frameCount += (qn - cursor) * 60.0 * project.value(QStringLiteral("sample_rate")).toDouble(48000.0) / bpm;
    if (!std::isfinite(frameCount) || frameCount <= 0.0) return 0;
    return static_cast<std::uint64_t>(std::llround(frameCount));
}

double frameToQn(std::uint64_t frames, const QJsonObject& project) {
    const double sampleRate = project.value(QStringLiteral("sample_rate")).toDouble(48000.0);
    if (sampleRate <= 0.0) return 0.0;
    double remaining = static_cast<double>(frames);
    double qn = 0.0;
    const auto segments = tempoSegments(project);
    for (std::size_t i = 0; i < segments.size(); ++i) {
        const double segmentStart = std::max(0.0, segments[i].at);
        const double next = (i + 1 < segments.size()) ? segments[i + 1].at : std::numeric_limits<double>::infinity();
        if (next <= segmentStart) continue;
        const double rate = 60.0 * sampleRate / segments[i].bpm;
        const double span = std::isfinite(next) ? (next - segmentStart) * rate : std::numeric_limits<double>::infinity();
        if (remaining <= span) return segmentStart + remaining / rate;
        remaining -= span;
        qn = next;
    }
    return qn;
}

std::optional<double> automationAt(const QJsonObject& project,
                                   const QString& deviceId,
                                   const QString& key,
                                   double qn) {
    const QJsonArray lanes = project.value(QStringLiteral("automation")).toArray();
    for (const auto& laneValue : lanes) {
        const QJsonObject lane = laneValue.toObject();
        const QJsonObject target = lane.value(QStringLiteral("target")).toObject();
        if (target.value(QStringLiteral("device_id")).toString() != deviceId ||
            target.value(QStringLiteral("key")).toString() != key) continue;
        const QJsonArray points = lane.value(QStringLiteral("points")).toArray();
        if (points.isEmpty()) continue;
        const auto first = points.first().toObject();
        const double firstAt = quarterNotes(first.value(QStringLiteral("at")));
        if (qn <= firstAt) {
            if (qn == firstAt) return first.value(QStringLiteral("value")).toDouble();
            continue;
        }
        for (qsizetype i = 1; i < points.size(); ++i) {
            const auto left = points.at(i - 1).toObject();
            const auto right = points.at(i).toObject();
            const double leftAt = quarterNotes(left.value(QStringLiteral("at")));
            const double rightAt = quarterNotes(right.value(QStringLiteral("at")));
            if (qn > rightAt) continue;
            const double leftValue = left.value(QStringLiteral("value")).toDouble();
            const double rightValue = right.value(QStringLiteral("value")).toDouble();
            if (lane.value(QStringLiteral("interpolation")).toString() == QStringLiteral("step") || rightAt <= leftAt)
                return leftValue;
            const double alpha = (qn - leftAt) / (rightAt - leftAt);
            return leftValue + (rightValue - leftValue) * alpha;
        }
    }
    return std::nullopt;
}

QJsonArray modulationSources(const QJsonObject& project,
                             const QString& deviceId,
                             const QString& key,
                             const std::vector<divisi::LiveModulationSourceSnapshot>& observations) {
    QJsonArray sources;
    const QJsonArray modulations = project.value(QStringLiteral("modulations")).toArray();
    for (const auto& source : observations) {
        const QString sourceId = qString(source.sourceDeviceId);
        QJsonObject entry{{QStringLiteral("source_device_id"), sourceId},
                          {QStringLiteral("value"), source.value}};
        for (const auto& value : modulations) {
            const QJsonObject modulation = value.toObject();
            const QJsonObject target = modulation.value(QStringLiteral("target")).toObject();
            if (target.value(QStringLiteral("device_id")).toString() == deviceId &&
                target.value(QStringLiteral("key")).toString() == key &&
                modulation.value(QStringLiteral("source_device_id")).toString() == sourceId) {
                entry.insert(QStringLiteral("amount"), modulation.value(QStringLiteral("amount")));
                entry.insert(QStringLiteral("bipolar"), modulation.value(QStringLiteral("bipolar")));
                entry.insert(QStringLiteral("mapping"), modulation.value(QStringLiteral("mapping")));
                break;
            }
        }
        sources.append(entry);
    }
    return sources;
}

QString errorMessage(const divisi::SessionResult& result) {
    const QString code = qString(result.code);
    const QString message = qString(result.message);
    return code.isEmpty() ? message : QStringLiteral("%1：%2").arg(code, message);
}

QString generatedId(const QString& prefix) {
    return prefix + QLatin1Char('.') + uuid();
}

} // namespace

struct StudioController::State {
    QString projectName;
    QString projectPath;
    QString statusText;
    QString errorText;
    QString branchName;
    QString revisionId;
    QJsonObject project;
    QString suggestedTrackId;
    QString suggestedClipId;
    bool resetSelection{false};
    bool loading{false};
    bool dirty{false};
    bool playing{false};
    double playheadQuarterNotes{};
    bool loopEnabled{};
    double loopStartQuarterNotes{};
    double loopEndQuarterNotes{};
    double masterPeakLeft{};
    double masterPeakRight{};
    QJsonObject trackPeaks;
    QJsonObject parameterReadouts;
    bool canUndo{};
    bool canRedo{};
    QJsonArray history;
    QJsonArray branches;
    QJsonObject capabilities;
    QJsonObject engineStats;
};

struct StudioController::Worker {
    StudioController* owner{};
    QObject* context{};
    LaunchOptions options;
    std::unique_ptr<divisi::Session> session;
    std::unique_ptr<divisi::LiveRuntime> live;
    std::shared_ptr<divisi::IndependentObservationProvider> observations;
    bool audioAvailable{};
    divisi::LiveStats previousLiveStats{};
    bool havePreviousLiveStats{};
    divisi::ClientContext client{divisi::ClientContext::trustedStudio()};
    divisi::SubscriptionId subscription{};
    std::uint64_t rpcId{1};
    QString lastError;
    QJsonObject cachedProject;
    QJsonArray cachedHistory;
    QJsonArray cachedBranches;
    QString cachedBranch;
    QString cachedRevision;
    bool cachedCanUndo{};
    bool cachedCanRedo{};
    QString editScope{QStringLiteral("shared")};
    QString gestureKind;
    QJsonObject gestureTarget;
    QJsonObject gestureInitial;
    QJsonObject gestureValues;
    std::string parameterGestureToken;
    divisi::ParameterAddress parameterGestureAddress;
    bool parameterGestureActive{};
    QString parameterGestureTrackName;
    QString parameterGestureDisplayName;
    QString parameterGestureUnit;
    double parameterGestureValue{};
    bool demoTransportRequestSent{};
    bool demoSeekReissued{};
    bool demoSelectionPending{};
    bool demoTransportPending{};

    void postState(State state) {
        auto* target = owner;
        QMetaObject::invokeMethod(target, [target, state = std::move(state)]() mutable {
            target->applyState(std::move(state));
        }, Qt::QueuedConnection);
    }

    void postResult(bool ok, QString error) {
        auto* target = owner;
        QMetaObject::invokeMethod(target, [target, ok, error = std::move(error)] {
            emit target->operationFinished(ok, error);
        }, Qt::QueuedConnection);
    }

    void postServiceResult(const QString& method, const Json& result) {
        const QJsonObject projected = toQJsonObject(result);
        auto* target = owner;
        QMetaObject::invokeMethod(target, [target, method, projected] {
            emit target->serviceResult(method, projected);
        }, Qt::QueuedConnection);
    }

    void postServiceError(const QString& method, const QString& error) {
        auto* target = owner;
        QMetaObject::invokeMethod(target, [target, method, error] {
            emit target->serviceError(method, error);
        }, Qt::QueuedConnection);
    }

    void fail(const QString& message, const QString& method = {}) {
        lastError = message;
        if (!method.isEmpty()) postServiceError(method, message);
        postResult(false, message);
        publishState(false);
    }

    void succeed(const QString& status, const QString& method = {}, const Json& result = Json::object()) {
        lastError.clear();
        if (!method.isEmpty()) postServiceResult(method, result);
        postResult(true, {});
        State state = captureState(false);
        if (!state.loading) state.statusText = status;
        state.errorText.clear();
        postState(std::move(state));
    }

    Json rpc(const QString& method, const Json& params) {
        if (!session) throw std::runtime_error("工程服务尚未就绪");
        return session->dispatch(rpcEnvelope(method, params, rpcId++), client);
    }

    std::pair<bool, Json> rpcResult(const QString& method, const Json& params, QString* error = nullptr) {
        const Json response = rpc(method, params);
        const QString message = rpcErrorText(response);
        if (!message.isEmpty()) {
            if (error) *error = message;
            return {false, response};
        }
        return {true, response.value("result", Json::object())};
    }

    QJsonObject currentProject() const {
        if (!session) return {};
        const auto text = session->snapshotJson(client);
        QJsonParseError error;
        const QJsonDocument document = QJsonDocument::fromJson(QByteArray::fromStdString(text), &error);
        if (error.error != QJsonParseError::NoError || !document.isObject())
            throw std::runtime_error("Session 返回的工程快照不是有效 JSON 对象");
        return document.object();
    }

    std::pair<QString, QString> defaultSelection(const QJsonObject& project) const {
        const QJsonArray devices = project.value(QStringLiteral("devices")).toArray();
        QSet<QString> filters;
        for (const auto& value : devices) {
            const QJsonObject device = value.toObject();
            if (device.value(QStringLiteral("kind")).toString() == QStringLiteral("filter"))
                filters.insert(device.value(QStringLiteral("id")).toString());
        }
        QSet<QString> modulationTargets;
        for (const auto& value : project.value(QStringLiteral("modulations")).toArray()) {
            const QJsonObject target = value.toObject().value(QStringLiteral("target")).toObject();
            const QString deviceId = target.value(QStringLiteral("device_id")).toString();
            if (target.value(QStringLiteral("key")).toString() == QStringLiteral("cutoff") &&
                filters.contains(deviceId))
                modulationTargets.insert(deviceId);
        }
        QVector<QJsonObject> tracks;
        for (const auto& value : project.value(QStringLiteral("tracks")).toArray())
            tracks.push_back(value.toObject());
        std::sort(tracks.begin(), tracks.end(), [](const QJsonObject& a, const QJsonObject& b) {
            const int ao = a.value(QStringLiteral("order")).toInt();
            const int bo = b.value(QStringLiteral("order")).toInt();
            if (ao != bo) return ao < bo;
            return a.value(QStringLiteral("id")).toString() < b.value(QStringLiteral("id")).toString();
        });
        const auto firstTrackContaining = [&tracks](const QSet<QString>& candidates) {
            for (const auto& track : tracks) {
                for (const auto& device : track.value(QStringLiteral("device_ids")).toArray())
                    if (candidates.contains(device.toString()))
                        return track.value(QStringLiteral("id")).toString();
            }
            return QString{};
        };
        QString trackId = firstTrackContaining(modulationTargets);
        if (trackId.isEmpty()) trackId = firstTrackContaining(filters);
        if (trackId.isEmpty()) {
            for (const auto& track : tracks) {
                const QString kind = track.value(QStringLiteral("kind")).toString();
                if (kind != QStringLiteral("master") && kind != QStringLiteral("bus") && kind != QStringLiteral("reference")) {
                    trackId = track.value(QStringLiteral("id")).toString();
                    break;
                }
            }
            if (trackId.isEmpty() && !tracks.isEmpty()) trackId = tracks.front().value(QStringLiteral("id")).toString();
        }
        QString clipId;
        QVector<QJsonObject> clips;
        for (const auto& value : project.value(QStringLiteral("clips")).toArray()) {
            const QJsonObject clip = value.toObject();
            if (clip.value(QStringLiteral("track_id")).toString() == trackId) clips.push_back(clip);
        }
        std::sort(clips.begin(), clips.end(), [](const QJsonObject& a, const QJsonObject& b) {
            const double aStart = quarterNotes(a.value(QStringLiteral("start")));
            const double bStart = quarterNotes(b.value(QStringLiteral("start")));
            if (aStart != bStart) return aStart < bStart;
            return a.value(QStringLiteral("id")).toString() < b.value(QStringLiteral("id")).toString();
        });
        if (!clips.isEmpty()) clipId = clips.front().value(QStringLiteral("id")).toString();
        return {trackId, clipId};
    }
    QString trackDisplayName(const QJsonObject& project, const QString& trackId) const {
        for (const auto& value : project.value(QStringLiteral("tracks")).toArray()) {
            const QJsonObject track = value.toObject();
            if (track.value(QStringLiteral("id")).toString() == trackId) {
                const QString name = track.value(QStringLiteral("name")).toString();
                return name.isEmpty() ? QStringLiteral("轨道 %1").arg(trackId) : name;
            }
        }
        return trackId.isEmpty() ? QStringLiteral("轨道") : QStringLiteral("轨道 %1").arg(trackId);
    }

    QString operationHistoryLabel(const QString& operation, const QJsonObject& arguments) const {
        if (operation == QStringLiteral("track.create")) {
            const QJsonObject track = arguments.value(QStringLiteral("track")).toObject();
            const QString name = track.value(QStringLiteral("name")).toString(
                arguments.value(QStringLiteral("name")).toString());
            return QStringLiteral("创建轨道 %1").arg(name.isEmpty() ? QStringLiteral("新轨道") : name);
        }
        if (operation != QStringLiteral("track.update") &&
            operation != QStringLiteral("track.remove") &&
            operation != QStringLiteral("track.delete") &&
            operation != QStringLiteral("mixer.set"))
            return QStringLiteral("编辑工程");

        const QJsonObject& project = cachedProject;
        const QString trackId = arguments.value(QStringLiteral("track_id")).toString(
            arguments.value(QStringLiteral("trackId")).toString());
        const QString name = trackDisplayName(project, trackId);
        if (operation == QStringLiteral("track.remove") || operation == QStringLiteral("track.delete"))
            return QStringLiteral("移除轨道 %1").arg(name);
        const QJsonObject fields = arguments.value(QStringLiteral("fields")).toObject();
        if (fields.contains(QStringLiteral("muted")))
            return QStringLiteral("%1 %2").arg(fields.value(QStringLiteral("muted")).toBool()
                ? QStringLiteral("静音") : QStringLiteral("取消静音"), name);
        if (fields.contains(QStringLiteral("solo")))
            return QStringLiteral("%1 %2").arg(fields.value(QStringLiteral("solo")).toBool()
                ? QStringLiteral("独奏") : QStringLiteral("取消独奏"), name);
        if (fields.contains(QStringLiteral("enabled")))
            return QStringLiteral("%1轨道 %2").arg(fields.value(QStringLiteral("enabled")).toBool()
                ? QStringLiteral("启用") : QStringLiteral("停用"), name);
        if (fields.contains(QStringLiteral("fader_db")))
            return QStringLiteral("调整 %1 音量至 %2 dB")
                .arg(name, QString::number(fields.value(QStringLiteral("fader_db")).toDouble(), 'g', 6));
        if (fields.contains(QStringLiteral("pan")))
            return QStringLiteral("调整 %1 声像至 %2")
                .arg(name, QString::number(fields.value(QStringLiteral("pan")).toDouble(), 'g', 6));
        if (fields.contains(QStringLiteral("color"))) return QStringLiteral("更改 %1 轨道颜色").arg(name);
        return operation == QStringLiteral("mixer.set")
            ? QStringLiteral("调整 %1 混音设置").arg(name)
            : QStringLiteral("更新轨道 %1").arg(name);
    }

    void setParameterGesturePresentation(const QString& deviceId, const QString& key) {
        parameterGestureTrackName = deviceId;
        parameterGestureDisplayName = key;
        parameterGestureUnit.clear();
        const QJsonObject& project = cachedProject;
        QString kind;
        for (const auto& value : project.value(QStringLiteral("devices")).toArray()) {
            const QJsonObject device = value.toObject();
            if (device.value(QStringLiteral("id")).toString() == deviceId) {
                kind = device.value(QStringLiteral("kind")).toString();
                break;
            }
        }
        for (const auto& value : project.value(QStringLiteral("tracks")).toArray()) {
            const QJsonObject track = value.toObject();
            for (const auto& item : track.value(QStringLiteral("device_ids")).toArray()) {
                if (item.toString() == deviceId) {
                    const QString name = track.value(QStringLiteral("name")).toString();
                    if (!name.isEmpty()) parameterGestureTrackName = name;
                    break;
                }
            }
        }
        for (const auto& spec : createDeviceCatalog().value(kind).toArray()) {
            const QJsonObject parameter = spec.toObject();
            if (parameter.value(QStringLiteral("key")).toString() != key) continue;
            const QString name = parameter.value(QStringLiteral("name")).toString();
            const QString unit = parameter.value(QStringLiteral("unit")).toString();
            if (!name.isEmpty()) parameterGestureDisplayName = name;
            parameterGestureUnit = unit;
            break;
        }
    }

    QString parameterGestureHistoryLabel() const {
        QString label = QStringLiteral("调整 %1 · %2 至 %3")
            .arg(parameterGestureTrackName, parameterGestureDisplayName,
                 QString::number(parameterGestureValue, 'g', 8));
        if (!parameterGestureUnit.isEmpty()) label += QLatin1Char(' ') + parameterGestureUnit;
        return label;
    }

    State captureState(bool resetSelection, bool refreshServiceState = false) {
        State state;
        state.loading = false;
        state.errorText = lastError;
        state.statusText = lastError.isEmpty() ? QStringLiteral("工程已就绪") : QStringLiteral("工程操作失败");
        state.resetSelection = resetSelection;
        state.parameterReadouts = {};
        state.engineStats = QJsonObject{{QStringLiteral("audio_available"), false},
                                        {QStringLiteral("pipewire_connected"), false}};
        state.trackPeaks = {};
        if (!session) {
            state.statusText = state.errorText.isEmpty() ? QStringLiteral("等待工程服务") : QStringLiteral("工程服务不可用");
            return state;
        }
        const auto service = session->state(client);
        state.projectName = qString(service.projectName);
        state.projectPath = pathString(service.projectRoot);
        state.branchName = qString(service.activeBranch);
        state.revisionId = qString(service.headRevision);
        state.dirty = service.dirty;
        const bool refresh = refreshServiceState || cachedProject.isEmpty() ||
            cachedBranch != service.activeBranch || cachedRevision != service.headRevision;
        if (refresh) {
            cachedProject = currentProject();
            cachedBranch = qString(service.activeBranch);
            cachedRevision = qString(service.headRevision);
            cachedCanUndo = session->canUndo(client, service.activeBranch);
            cachedCanRedo = session->canRedo(client, service.activeBranch);
            cachedBranches = {};
            for (const auto& branch : session->branches(client)) {
                cachedBranches.append(QJsonObject{
                    {QStringLiteral("name"), qString(branch.name)},
                    {QStringLiteral("head_revision"), qString(branch.headRevision)},
                    {QStringLiteral("author"), qString(branch.author)},
                    {QStringLiteral("created_at_unix_ms"), static_cast<qint64>(branch.createdAtUnixMs)},
                });
            }
            cachedHistory = {};
            QString historyError;
            const auto [historyOk, historyResult] = rpcResult(QStringLiteral("history"),
                Json{{"branch", service.activeBranch}, {"limit", 100}}, &historyError);
            if (historyOk && historyResult.is_object() && historyResult.contains("revisions"))
                cachedHistory = toQJsonArray(historyResult.at("revisions"));
        }
        state.project = cachedProject;
        const QString jsonName = state.project.value(QStringLiteral("name")).toString();
        if (!jsonName.isEmpty()) state.projectName = jsonName;
        state.canUndo = cachedCanUndo;
        state.canRedo = cachedCanRedo;
        state.branches = cachedBranches;
        state.history = cachedHistory;
        state.capabilities = QJsonObject{
            {QStringLiteral("project_service"), true},
            {QStringLiteral("history"), true},
            {QStringLiteral("branches"), true},
            {QStringLiteral("diff"), true},
            {QStringLiteral("merge"), true},
            {QStringLiteral("undo"), true},
            {QStringLiteral("redo"), true},
            {QStringLiteral("parameter_gestures"), true},
            {QStringLiteral("audio"), audioAvailable},
            {QStringLiteral("save_as"), false},
        };
        if (live) {
            const auto currentStats = live->stats();
            const auto graph = live->graph_status();
            const bool activeProjectGraph = graph.activeBranch == service.activeBranch &&
                graph.activeRevision == service.headRevision;
            const bool pipewireFailed = currentStats.pipewire.state == divisi::PipeWireState::error;
            const bool audioStreaming = audioAvailable && activeProjectGraph &&
                currentStats.pipewire.state == divisi::PipeWireState::streaming;
            if (pipewireFailed) {
                audioAvailable = false;
                state.capabilities.insert(QStringLiteral("audio"), false);
            }
            if (demoTransportPending && (!audioAvailable || pipewireFailed)) {
                demoTransportPending = false;
            } else if (demoTransportPending && !graph.error.empty()) {
                demoTransportPending = false;
            } else if (demoTransportPending && !graph.compiling &&
                       graph.activeRevision == service.headRevision) {
                const auto startFrame = qnToFrame(64.0, state.project);
                const auto endFrame = qnToFrame(96.0, state.project);
                const auto transport = live->transport();
                const bool loopMatches = transport.loop &&
                    transport.loop->startFrame == startFrame && transport.loop->endFrame == endFrame;
                if (!loopMatches || !demoTransportRequestSent) {
                    const bool loopAccepted = live->set_loop(divisi::LoopRegion{
                        startFrame, endFrame, divisi::LoopMode::restartFromPreRoll});
                    const bool seekAccepted = live->seek(startFrame);
                    demoTransportRequestSent = loopAccepted && seekAccepted;
                    demoSeekReissued = seekAccepted;
                } else if (transport.timelineFrame == startFrame) {
                    demoTransportPending = false;
                    demoSeekReissued = false;
                } else if (!demoSeekReissued) {
                    demoSeekReissued = live->seek(startFrame);
                }
            }
            if (audioAvailable && activeProjectGraph) {
            const auto transport = live->transport();
            state.playing = transport.state == divisi::LiveTransportSnapshot::State::playing;
            state.playheadQuarterNotes = frameToQn(transport.timelineFrame, state.project);
            state.loopEnabled = transport.loop.has_value();
            if (transport.loop) {
                state.loopStartQuarterNotes = frameToQn(transport.loop->startFrame, state.project);
                state.loopEndQuarterNotes = frameToQn(transport.loop->endFrame, state.project);
            }
            if (audioStreaming) {
            QJsonObject trackPeaks;
            for (const auto& meter : live->track_meters()) {
                trackPeaks.insert(qString(meter.trackId), QJsonArray{meter.peakLeft, meter.peakRight});
                for (const auto& track : state.project.value(QStringLiteral("tracks")).toArray()) {
                    const auto object = track.toObject();
                    if (object.value(QStringLiteral("id")).toString() == qString(meter.trackId) &&
                        object.value(QStringLiteral("kind")).toString() == QStringLiteral("master")) {
                        state.masterPeakLeft = meter.peakLeft;
                        state.masterPeakRight = meter.peakRight;
                    }
                }
            }
            state.trackPeaks = std::move(trackPeaks);
            const double currentQn = state.playheadQuarterNotes;
            QJsonObject readouts;
            for (const auto& parameter : live->parameter_snapshots()) {
                if (parameter.target.branch != service.activeBranch) continue;
                const QString deviceId = qString(parameter.target.address.deviceId);
                const QString key = qString(parameter.target.address.key);
                const QString address = qString(divisi::formatParameterAddress(parameter.target.address));
                QJsonValue automationValue(QJsonValue::Null);
                if (const auto value = automationAt(state.project, deviceId, key, currentQn))
                    automationValue = *value;
                readouts.insert(address, QJsonObject{
                    {QStringLiteral("automation"), automationValue},
                    {QStringLiteral("effective"), parameter.effectiveValue},
                    {QStringLiteral("base"), parameter.baseValue},
                    {QStringLiteral("source"), modulationSources(state.project, deviceId, key, parameter.modulationSources)},
                    {QStringLiteral("manual_gesture_active"), parameter.manualGestureActive},
                });
            }
            state.parameterReadouts = std::move(readouts);
            }
            }
            const auto previousValue = [this](std::uint64_t current, std::uint64_t previous) {
                return havePreviousLiveStats && current >= previous ? current - previous : current;
            };
            const auto pipewireState = [&] {
                switch (currentStats.pipewire.state) {
                case divisi::PipeWireState::connecting: return QStringLiteral("connecting");
                case divisi::PipeWireState::streaming: return QStringLiteral("streaming");
                case divisi::PipeWireState::error: return QStringLiteral("error");
                case divisi::PipeWireState::stopped: return QStringLiteral("stopped");
                }
                return QStringLiteral("unknown");
            }();
            const auto diagnosticTransport = live->transport();
            const QString transportState = diagnosticTransport.state == divisi::LiveTransportSnapshot::State::playing
                ? QStringLiteral("playing")
                : diagnosticTransport.state == divisi::LiveTransportSnapshot::State::paused
                    ? QStringLiteral("paused") : QStringLiteral("stopped");
            const auto count = [](std::uint64_t value) { return static_cast<qint64>(value); };
            state.engineStats = QJsonObject{
                {QStringLiteral("audio_available"), audioAvailable},
                {QStringLiteral("pipewire_connected"), currentStats.pipewire.state == divisi::PipeWireState::streaming},
                {QStringLiteral("requested_branch"), qString(graph.requestedBranch)},
                {QStringLiteral("requested_revision"), qString(graph.requestedRevision)},
                {QStringLiteral("active_branch"), qString(graph.activeBranch)},
                {QStringLiteral("active_revision"), qString(graph.activeRevision)},
                {QStringLiteral("graph_compiling"), graph.compiling},
                {QStringLiteral("graph_error"), qString(graph.error)},
                {QStringLiteral("transport"), QJsonObject{
                    {QStringLiteral("state"), transportState},
                    {QStringLiteral("timeline_frame"), count(diagnosticTransport.timelineFrame)},
                    {QStringLiteral("monotonic_frame"), count(diagnosticTransport.monotonicFrame)},
                }},
                {QStringLiteral("counters"), QJsonObject{
                    {QStringLiteral("rendered_callbacks"), count(currentStats.renderedCallbacks)},
                    {QStringLiteral("rendered_frames"), count(currentStats.renderedFrames)},
                    {QStringLiteral("graph_adoptions"), count(currentStats.graphAdoptions)},
                    {QStringLiteral("render_failures"), count(currentStats.renderFailures)},
                    {QStringLiteral("rejected_agent_events"), count(currentStats.rejectedAgentEvents)},
                    {QStringLiteral("dropped_manual_events"), count(currentStats.droppedManualEvents)},
                    {QStringLiteral("pipewire_callbacks"), count(currentStats.pipewire.callbacks)},
                    {QStringLiteral("pipewire_frames"), count(currentStats.pipewire.frames_processed)},
                    {QStringLiteral("xruns"), count(currentStats.pipewire.xruns)},
                    {QStringLiteral("callback_overruns"), count(currentStats.pipewire.callback_overruns)},
                    {QStringLiteral("pipewire_xruns"), count(currentStats.pipewire.pipewire_xruns)},
                    {QStringLiteral("unavailable_buffers"), count(currentStats.pipewire.unavailable_buffers)},
                }},
                {QStringLiteral("counter_deltas"), QJsonObject{
                    {QStringLiteral("rendered_callbacks"), count(previousValue(currentStats.renderedCallbacks, previousLiveStats.renderedCallbacks))},
                    {QStringLiteral("rendered_frames"), count(previousValue(currentStats.renderedFrames, previousLiveStats.renderedFrames))},
                    {QStringLiteral("graph_adoptions"), count(previousValue(currentStats.graphAdoptions, previousLiveStats.graphAdoptions))},
                    {QStringLiteral("render_failures"), count(previousValue(currentStats.renderFailures, previousLiveStats.renderFailures))},
                    {QStringLiteral("rejected_agent_events"), count(previousValue(currentStats.rejectedAgentEvents, previousLiveStats.rejectedAgentEvents))},
                    {QStringLiteral("dropped_manual_events"), count(previousValue(currentStats.droppedManualEvents, previousLiveStats.droppedManualEvents))},
                    {QStringLiteral("pipewire_callbacks"), count(previousValue(currentStats.pipewire.callbacks, previousLiveStats.pipewire.callbacks))},
                    {QStringLiteral("pipewire_frames"), count(previousValue(currentStats.pipewire.frames_processed, previousLiveStats.pipewire.frames_processed))},
                    {QStringLiteral("xruns"), count(previousValue(currentStats.pipewire.xruns, previousLiveStats.pipewire.xruns))},
                    {QStringLiteral("callback_overruns"), count(previousValue(currentStats.pipewire.callback_overruns, previousLiveStats.pipewire.callback_overruns))},
                    {QStringLiteral("pipewire_xruns"), count(previousValue(currentStats.pipewire.pipewire_xruns, previousLiveStats.pipewire.pipewire_xruns))},
                    {QStringLiteral("unavailable_buffers"), count(previousValue(currentStats.pipewire.unavailable_buffers, previousLiveStats.pipewire.unavailable_buffers))},
                }},
                {QStringLiteral("pipewire"), QJsonObject{
                    {QStringLiteral("state"), pipewireState},
                    {QStringLiteral("sample_rate"), static_cast<int>(currentStats.pipewire.sample_rate)},
                    {QStringLiteral("quantum"), static_cast<int>(currentStats.pipewire.quantum)},
                    {QStringLiteral("last_block_frames"), static_cast<int>(currentStats.pipewire.last_block_frames)},
                    {QStringLiteral("last_callback_ns"), count(currentStats.pipewire.last_callback_ns)},
                    {QStringLiteral("max_callback_ns"), count(currentStats.pipewire.max_callback_ns)},
                    {QStringLiteral("p99_callback_ns"), count(currentStats.pipewire.p99_callback_ns)},
                    {QStringLiteral("p999_callback_ns"), count(currentStats.pipewire.p999_callback_ns)},
                    {QStringLiteral("device_delay_frames"), static_cast<qint64>(currentStats.pipewire.device_delay_frames)},
                }},
            };
            previousLiveStats = currentStats;
            havePreviousLiveStats = true;
            if (graph.compiling) state.statusText = QStringLiteral("正在准备实时音频图…");
            else if (!graph.error.empty()) {
                state.statusText = QStringLiteral("实时音频图准备失败");
                state.errorText = qString(graph.error);
            }
            if (pipewireFailed) {
                const QString detail = qString(live->pipewire_error());
                state.statusText = QStringLiteral("PipeWire 音频连接已断开");
                state.errorText = detail.isEmpty() ? QStringLiteral("音频设备不可用") : detail;
            }
        }
        if (demoTransportPending && audioAvailable) {
            state.loading = true;
            const QString pipewireState = state.engineStats.value(QStringLiteral("pipewire"))
                .toObject().value(QStringLiteral("state")).toString();
            if (pipewireState != QStringLiteral("streaming")) {
                state.statusText = QStringLiteral("正在等待 PipeWire 音频设备连接…");
            } else if (state.engineStats.value(QStringLiteral("graph_compiling")).toBool() ||
                       state.engineStats.value(QStringLiteral("active_revision")).toString() != state.revisionId ||
                       state.engineStats.value(QStringLiteral("active_branch")).toString() != state.branchName) {
                state.statusText = QStringLiteral("正在准备示例工程实时音频图…");
            } else {
                state.statusText = QStringLiteral("正在定位示例工程循环起点…");
            }
            if (resetSelection || demoSelectionPending) {
                const auto [trackId, clipId] = defaultSelection(state.project);
                state.suggestedTrackId = trackId;
                state.suggestedClipId = clipId;
                state.resetSelection = true;
                demoSelectionPending = false;
            }
            return state;
        }
        if (resetSelection || demoSelectionPending) {
            const auto [trackId, clipId] = defaultSelection(state.project);
            state.suggestedTrackId = trackId;
            state.suggestedClipId = clipId;
            state.resetSelection = true;
            demoSelectionPending = false;
        }
        return state;
    }

    void publishState(bool resetSelection, bool refreshServiceState = false) {
        try { postState(captureState(resetSelection, refreshServiceState)); }
        catch (const std::exception& error) {
            lastError = QString::fromUtf8(error.what());
            State state;
            state.loading = false;
            state.errorText = lastError;
            state.statusText = QStringLiteral("读取工程状态失败");
            postState(std::move(state));
        }
    }

    void subscribeSession() {
        if (!session) return;
        subscription = session->subscribe([this](const divisi::SessionEvent& event) {
            if (event.kind == divisi::SessionEventKind::requestFailed && !event.message.empty())
                lastError = qString(event.message);
            const bool refreshProject = event.kind == divisi::SessionEventKind::revisionCommitted ||
                event.kind == divisi::SessionEventKind::branchChanged ||
                event.kind == divisi::SessionEventKind::projectOpened;
            const bool refreshStateOnly = event.kind == divisi::SessionEventKind::requestFailed ||
                event.kind == divisi::SessionEventKind::gestureBegan ||
                event.kind == divisi::SessionEventKind::gestureEnded ||
                event.kind == divisi::SessionEventKind::gestureCancelled;
            if (!refreshProject && !refreshStateOnly) return;
            QMetaObject::invokeMethod(context, [this, refreshProject] {
                publishState(false, refreshProject);
            }, Qt::QueuedConnection);
        });
    }

    void replaceSession(std::unique_ptr<divisi::Session> candidate, bool resetSelection) {
        if (session && subscription) session->unsubscribe(subscription);
        subscription = 0;
        session = std::move(candidate);
        cachedProject = {};
        cachedHistory = {};
        cachedBranches = {};
        cachedBranch.clear();
        cachedRevision.clear();
        cachedCanUndo = false;
        cachedCanRedo = false;
        lastError.clear();
        parameterGestureActive = false;
        parameterGestureToken.clear();
        gestureKind.clear();
        subscribeSession();
        publishState(resetSelection, true);
    }

    std::unique_ptr<divisi::Session> openSession(const QString& path) {
        divisi::SessionOptions sessionOptions;
        sessionOptions.observations = observations;
        sessionOptions.live = live.get();
        return divisi::Session::open(fsPath(path), std::move(sessionOptions));
    }

    void openPath(const QString& path, bool resetSelection = true, bool demoStartup = false) {
        if (path.trimmed().isEmpty()) { fail(QStringLiteral("工程路径为空")); return; }
        try {
            if (demoStartup) demoSelectionPending = true;
            else {
                demoTransportPending = false;
                demoTransportRequestSent = false;
                demoSeekReissued = false;
                demoSelectionPending = false;
            }
            const auto requestedRoot = std::filesystem::absolute(fsPath(path)).lexically_normal();
            if (session && requestedRoot == session->projectRoot().lexically_normal()) {
                if (demoStartup) primeDemoTransport(currentProject());
                startAudioIfRequested(false);
                if (options.audio && live && !audioAvailable) {
                    startAudioIfRequested(true);
                    if (!audioAvailable) return;
                }
                publishState(resetSelection, true);
                succeed(QStringLiteral("工程已打开"));
                return;
            }
            auto candidate = openSession(path);
            if (demoStartup) {
                const auto text = candidate->snapshotJson(client);
                const QJsonDocument doc = QJsonDocument::fromJson(QByteArray::fromStdString(text));
                if (doc.isObject()) primeDemoTransport(doc.object());
            }
            startAudioIfRequested(false);
            replaceSession(std::move(candidate), resetSelection);
            if (options.audio && live && !audioAvailable) {
                startAudioIfRequested(true);
                if (!audioAvailable) return;
            }
            succeed(QStringLiteral("已打开工程"));
        } catch (const std::exception& error) {
            fail(QStringLiteral("无法打开工程：%1").arg(QString::fromUtf8(error.what())));
        }
    }

    void primeDemoTransport(const QJsonObject& project) {
        if (!live || !options.audio) {
            demoTransportPending = false;
            demoTransportRequestSent = false;
            demoSeekReissued = false;
            return;
        }
        demoTransportPending = true;
        demoSeekReissued = false;
        const auto startFrame = qnToFrame(64.0, project);
        const auto endFrame = qnToFrame(96.0, project);
        const bool loopAccepted = live->set_loop(divisi::LoopRegion{
            startFrame, endFrame, divisi::LoopMode::restartFromPreRoll});
        const bool seekAccepted = live->seek(startFrame);
        demoTransportRequestSent = loopAccepted && seekAccepted;
    }

    void createDemoProject() {
        const QString path = demoProjectPath();
        try {
            demoSelectionPending = true;
            if (std::filesystem::exists(fsPath(path))) {
                openPath(path, true, true);
                return;
            }
            divisi::SessionOptions sessionOptions;
            sessionOptions.observations = observations;
            sessionOptions.live = live.get();
            auto candidate = divisi::Session::createDemo(fsPath(path), std::move(sessionOptions));
            const auto text = candidate->snapshotJson(client);
            const QJsonDocument doc = QJsonDocument::fromJson(QByteArray::fromStdString(text));
            if (doc.isObject()) primeDemoTransport(doc.object());
            startAudioIfRequested(false);
            replaceSession(std::move(candidate), true);
            if (options.audio && live && !audioAvailable) {
                startAudioIfRequested(true);
                if (!audioAvailable) return;
            }
            succeed(QStringLiteral("已载入示例工程"));
        } catch (const std::exception& error) {
            fail(QStringLiteral("无法创建示例工程：%1").arg(QString::fromUtf8(error.what())));
        }
    }

    void createNewProject() {
        try {
            demoTransportPending = false;
            demoTransportRequestSent = false;
            demoSeekReissued = false;
            demoSelectionPending = false;
            divisi::Project project;
            project.id = generatedId(QStringLiteral("project")).toStdString();
            project.name = "新建工程";
            divisi::SessionOptions sessionOptions;
            sessionOptions.observations = observations;
            sessionOptions.live = live.get();
            auto candidate = divisi::Session::createNew(fsPath(newProjectPath()), std::move(project),
                                                        std::move(sessionOptions));
            startAudioIfRequested(false);
            replaceSession(std::move(candidate), true);
            if (options.audio && live && !audioAvailable) {
                startAudioIfRequested(true);
                if (!audioAvailable) return;
            }
            succeed(QStringLiteral("已创建新工程"));
        } catch (const std::exception& error) {
            fail(QStringLiteral("无法创建新工程：%1").arg(QString::fromUtf8(error.what())));
        }
    }

    void initialize() {
        try {
            observations = std::make_shared<divisi::IndependentObservationProvider>();
            if (options.audio) live = std::make_unique<divisi::LiveRuntime>();
            if (!options.projectPath.isEmpty()) openPath(options.projectPath, true);
            else createDemoProject();
        } catch (const std::exception& error) {
            fail(QStringLiteral("桌面宿主初始化失败：%1").arg(QString::fromUtf8(error.what())));
        }
    }

    void startAudioIfRequested(bool reportStatus = true) {
        if (!options.audio || !live || audioAvailable) return;
        audioAvailable = live->start_pipewire();
        if (!audioAvailable) {
            demoTransportPending = false;
            const QString detail = qString(live->pipewire_error());
            lastError = detail.isEmpty() ? QStringLiteral("无法连接 PipeWire 音频设备") : detail;
            if (reportStatus) {
                State state = captureState(false, false);
                state.errorText = lastError;
                state.statusText = QStringLiteral("工程已打开，音频设备不可用");
                postState(std::move(state));
            }
        } else {
            lastError.clear();
            if (reportStatus) publishState(false, false);
        }
    }


    void save() {
        if (!session) { fail(QStringLiteral("没有打开的工程")); return; }
        const auto result = session->save(client);
        if (!result.ok) { fail(errorMessage(result)); return; }
        succeed(QStringLiteral("所有已提交更改均已保存"));
    }

    void saveAs(const QString& path) {
        if (!session) { fail(QStringLiteral("没有打开的工程")); return; }
        const auto result = session->saveAs(fsPath(path), client);
        if (!result.ok) { fail(errorMessage(result)); return; }
        succeed(QStringLiteral("工程已另存为"));
    }

    void selectBranchNamed(const QString& name) {
        if (!session) { fail(QStringLiteral("没有打开的工程")); return; }
        const auto result = session->selectBranch(name.toStdString(), client);
        if (!result.ok) { fail(errorMessage(result)); return; }
        publishState(true, true);
        succeed(QStringLiteral("已切换分支：%1").arg(name));
    }

    void setTransport(const std::function<bool(divisi::LiveRuntime&)>& action, const QString& label) {
        if (!audioAvailable || !live) { fail(QStringLiteral("音频设备不可用；请检查 PipeWire 或使用正常音频启动")); return; }
        if (!action(*live)) { fail(QStringLiteral("%1 请求未被实时引擎接受").arg(label)); return; }
        State state = captureState(false);
        state.statusText = label;
        state.errorText.clear();
        postState(std::move(state));
        postResult(true, {});
    }

    void seek(double qn) {
        if (!audioAvailable || !live || !session) { fail(QStringLiteral("音频设备不可用")); return; }
        if (!std::isfinite(qn) || qn < 0.0) { fail(QStringLiteral("播放位置无效")); return; }
        const auto project = currentProject();
        const bool ok = live->seek(qnToFrame(qn, project));
        if (!ok) { fail(QStringLiteral("实时引擎未接受定位请求")); return; }
        succeed(QStringLiteral("正在定位"));
    }

    void loop(bool enabled, double startQn, double endQn) {
        if (!audioAvailable || !live || !session) { fail(QStringLiteral("音频设备不可用")); return; }
        if (enabled && (!std::isfinite(startQn) || !std::isfinite(endQn) || startQn < 0.0 || endQn <= startQn)) {
            fail(QStringLiteral("循环范围无效")); return;
        }
        const bool ok = enabled
            ? live->set_loop(divisi::LoopRegion{qnToFrame(startQn, currentProject()),
                                               qnToFrame(endQn, currentProject()),
                                               divisi::LoopMode::restartFromPreRoll})
            : live->clear_loop();
        if (!ok) { fail(QStringLiteral("实时引擎未接受循环设置")); return; }
        succeed(enabled ? QStringLiteral("循环已启用") : QStringLiteral("循环已关闭"));
    }

    void runUndo(bool redo) {
        if (!session) { fail(QStringLiteral("没有打开的工程")); return; }
        const auto result = redo ? session->redo(client) : session->undo(client);
        if (!result.ok) { fail(errorMessage(result)); return; }
        publishState(false, true);
        succeed(redo ? QStringLiteral("已重做") : QStringLiteral("已撤销"));
    }

    void runServiceRequest(const QString& method, const QJsonObject& input) {
        if (!session) { fail(QStringLiteral("没有打开的工程"), method); return; }
        if (method == QStringLiteral("edit") || method == QStringLiteral("commit")) {
            fail(QStringLiteral("请通过 dispatchOperation 提交编辑事务"), method);
            return;
        }
        Json params;
        try { params = fromQJsonObject(input); }
        catch (const std::exception& error) { fail(QString::fromUtf8(error.what()), method); return; }
        const auto service = session->state(client);
        if ((method == QStringLiteral("history") || method == QStringLiteral("inspect") || method == QStringLiteral("diff")) &&
            !params.contains("branch")) params["branch"] = service.activeBranch;
        if (method == QStringLiteral("history") && !params.contains("limit")) params["limit"] = 100;
        const bool mutating = method == QStringLiteral("branch") || method == QStringLiteral("merge") || method == QStringLiteral("rewind");
        if (mutating && !params.contains("idempotency_key")) params["idempotency_key"] = "studio." + uuid().toStdString();
        if (method == QStringLiteral("branch") && !params.contains("from_revision")) params["from_revision"] = service.headRevision;
        if (method == QStringLiteral("merge") && !params.contains("expected_head")) {
            const std::string target = params.value("target_branch", service.activeBranch);
            for (const auto& branch : session->branches(client)) {
                if (branch.name == target) { params["expected_head"] = branch.headRevision; break; }
            }
        }
        if (method == QStringLiteral("rewind") && !params.contains("target_branch"))
            params["target_branch"] = service.activeBranch;
        try {
            const Json response = rpc(method, params);
            const QString error = rpcErrorText(response);
            if (!error.isEmpty()) { fail(error, method); return; }
            const Json result = response.value("result", Json::object());
            if (method == QStringLiteral("history")) {
                if (params.value("branch", service.activeBranch) == service.activeBranch) {
                    State state = captureState(false, false);
                    if (result.is_object() && result.contains("revisions")) {
                        state.history = toQJsonArray(result.at("revisions"));
                        cachedHistory = state.history;
                    }
                    postState(std::move(state));
                }
            } else if (method == QStringLiteral("branch") || method == QStringLiteral("merge") ||
                       method == QStringLiteral("rewind")) {
                publishState(false, true);
            }
            lastError.clear();
            postServiceResult(method, result);
            postResult(true, {});
        } catch (const std::exception& error) {
            fail(QStringLiteral("Session 请求失败：%1").arg(QString::fromUtf8(error.what())), method);
        }
    }

    void applyOperations(const Json& operations, const QString& label) {
        if (!session) { fail(QStringLiteral("没有打开的工程")); return; }
        try {
            const auto service = session->state(client);
            const std::string branch = service.activeBranch;
            const std::string head = service.headRevision;
            Json editParams{{"branch", branch}, {"base_revision", head},
                            {"idempotency_key", "studio.edit." + uuid().toStdString()},
                            {"label", label.toStdString()}, {"ops", operations}};
            QString error;
            const auto [editOk, editResult] = rpcResult(QStringLiteral("edit"), editParams, &error);
            if (!editOk) { fail(error); return; }
            const std::string transactionId = editResult.value("transaction_id", std::string{});
            if (transactionId.empty()) { fail(QStringLiteral("Session 未返回事务标识")); return; }
            Json commitParams{{"branch", branch}, {"transaction_id", transactionId},
                              {"expected_head", head},
                              {"idempotency_key", "studio.commit." + uuid().toStdString()}};
            const auto [commitOk, commitResult] = rpcResult(QStringLiteral("commit"), commitParams, &error);
            if (!commitOk) { fail(error); return; }
            lastError.clear();
            if (editScope == QStringLiteral("this_copy")) editScope = QStringLiteral("shared");
            publishState(false, true);
            postResult(true, {});
            postServiceResult(QStringLiteral("commit"), commitResult);
        } catch (const std::exception& error) {
            fail(QStringLiteral("编辑事务失败：%1").arg(QString::fromUtf8(error.what())));
        }
    }

    void dispatchOperation(const QString& operation, const QJsonObject& arguments) {
        if (!session) { fail(QStringLiteral("没有打开的工程")); return; }
        if (operation.trimmed().isEmpty()) { fail(QStringLiteral("编辑操作名称为空")); return; }
        if (arguments.contains(QStringLiteral("op"))) { fail(QStringLiteral("操作参数不得覆盖 op 字段")); return; }
        Json params;
        try {
            params = fromQJsonObject(arguments);
            normalizeOperationFields(params);
        } catch (const std::exception& error) {
            fail(QStringLiteral("编辑参数无效：%1").arg(QString::fromUtf8(error.what())));
            return;
        }

        QString opName = operation;
        if (opName == QStringLiteral("clip.remove")) opName = QStringLiteral("clip.delete");
        if (opName == QStringLiteral("note.remove")) opName = QStringLiteral("note.delete");
        if (opName == QStringLiteral("note.move") || opName == QStringLiteral("note.resize") ||
            opName == QStringLiteral("note.velocity")) opName = QStringLiteral("note.update");

        if (opName == QStringLiteral("clip.create")) {
            Json body = params.contains("clip") ? params.at("clip") : params;
            normalizeOperationFields(body);
            const std::string trackId = body.value("track_id", std::string{});
            if (trackId.empty()) { fail(QStringLiteral("新片段必须指定 track_id")); return; }
            const QJsonObject project = currentProject();
            const QJsonArray tracks = project.value(QStringLiteral("tracks")).toArray();
            const auto trackIt = std::find_if(tracks.begin(), tracks.end(), [&](const QJsonValue& value) {
                return value.toObject().value(QStringLiteral("id")).toString().toStdString() == trackId;
            });
            if (trackIt == tracks.end()) { fail(QStringLiteral("目标轨道不存在")); return; }
            const QString trackKind = trackIt->toObject().value(QStringLiteral("kind")).toString();
            if (trackKind == QStringLiteral("audio") && !body.contains("asset_id")) {
                fail(QStringLiteral("音频片段需要真实 asset_id；未选择素材，未创建片段"));
                return;
            }
            if (trackKind != QStringLiteral("audio") && trackKind != QStringLiteral("instrument")) {
                fail(QStringLiteral("只能在乐器轨或音频轨创建片段"));
                return;
            }
            if (!body.contains("id")) body["id"] = generatedId(QStringLiteral("clip")).toStdString();
            Json operations = Json::array();
            if (trackKind == QStringLiteral("instrument") && !body.contains("pattern_id")) {
                const QString patternId = generatedId(QStringLiteral("pattern"));
                body["pattern_id"] = patternId.toStdString();
                operations.push_back({{"op", "pattern.create"},
                                      {"pattern", {{"id", patternId.toStdString()}, {"name", "MIDI Pattern"}}}});
            }
            operations.push_back({{"op", "clip.create"}, {"clip", body}});
            applyOperations(operations, QStringLiteral("创建片段"));
            return;
        }

        if (opName == QStringLiteral("note.create") || opName == QStringLiteral("note.add")) {
            Json body = params.contains("note") ? params.at("note") : Json::object();
            if (!params.contains("note")) {
                for (const char* key : {"start", "length", "pitch", "velocity", "velocity_midi", "velocity_unit", "cents"})
                    if (params.contains(key)) body[key] = params.at(key);
            }
            normalizeOperationFields(body);
            if (!body.contains("id")) body["id"] = generatedId(QStringLiteral("note")).toStdString();
            if (!params.contains("pattern_id") && params.contains("clip_id")) {
                const QString clipId = qString(params.at("clip_id").get<std::string>());
                const QJsonArray clips = currentProject().value(QStringLiteral("clips")).toArray();
                const auto clipIt = std::find_if(clips.begin(), clips.end(), [&](const QJsonValue& value) {
                    return value.toObject().value(QStringLiteral("id")).toString() == clipId;
                });
                if (clipIt != clips.end()) params["pattern_id"] = clipIt->toObject().value(QStringLiteral("pattern_id")).toString().toStdString();
            }
            const QString scopeText = qString(params.value("scope", editScope.toStdString()));
            const bool clipScope = scopeText == QStringLiteral("clip") ||
                scopeText == QStringLiteral("this_copy") || params.value("independent_copy", false);
            params["scope"] = clipScope ? "clip" : "shared";
            params.erase("independent_copy");
            if (clipScope) {
                if (!params.contains("clip_id")) { fail(QStringLiteral("此处编辑需要 clip_id")); return; }
                if (!params.contains("new_pattern_id")) params["new_pattern_id"] = generatedId(QStringLiteral("pattern")).toStdString();
            }
            params["note"] = std::move(body);
        } else if (opName == QStringLiteral("note.update") || opName == QStringLiteral("note.delete")) {
            if (!params.contains("fields") && opName == QStringLiteral("note.update")) {
                Json fields = Json::object();
                for (const char* key : {"start", "length", "pitch", "velocity", "velocity_midi", "velocity_unit", "cents"})
                    if (params.contains(key)) fields[key] = params.at(key);
                params["fields"] = std::move(fields);
            }
            const QString scopeText = qString(params.value("scope", editScope.toStdString()));
            const bool clipScope = scopeText == QStringLiteral("clip") ||
                scopeText == QStringLiteral("this_copy") || params.value("independent_copy", false);
            params["scope"] = clipScope ? "clip" : "shared";
            params.erase("independent_copy");
            if (clipScope) {
                if (!params.contains("clip_id")) { fail(QStringLiteral("此处编辑需要 clip_id")); return; }
                if (!params.contains("new_pattern_id")) params["new_pattern_id"] = generatedId(QStringLiteral("pattern")).toStdString();
            }
        } else if (opName == QStringLiteral("note.copy")) {
            const QString scopeText = qString(params.value("scope", editScope.toStdString()));
            const bool clipScope = scopeText == QStringLiteral("clip") ||
                scopeText == QStringLiteral("this_copy") || params.value("independent_copy", false);
            params.erase("independent_copy");
            if (clipScope) {
                const QString clipId = qString(params.value("clip_id", std::string{}));
                const QString sourcePattern = qString(params.value("pattern_id", std::string{}));
                const QString oldNoteId = qString(params.value("note_id", std::string{}));
                if (clipId.isEmpty() || sourcePattern.isEmpty() || oldNoteId.isEmpty()) {
                    fail(QStringLiteral("此处复制音符需要 clip_id、pattern_id 和 note_id")); return;
                }
                const QString copiedPattern = generatedId(QStringLiteral("pattern"));
                Json copy{{"op", "pattern.copy"}, {"pattern_id", sourcePattern.toStdString()},
                          {"id", copiedPattern.toStdString()}, {"scope", "independent"}};
                Json rebind{{"op", "clip.update"}, {"clip_id", clipId.toStdString()},
                            {"fields", {{"pattern_id", copiedPattern.toStdString()}}}};
                params["pattern_id"] = copiedPattern.toStdString();
                params["note_id"] = (copiedPattern + QLatin1Char('.') + oldNoteId).toStdString();
                params["scope"] = "shared";
                if (!params.contains("new_id")) params["new_id"] = generatedId(QStringLiteral("note")).toStdString();
                params["op"] = "note.copy";
                normalizeOperationFields(params);
                Json operations = Json::array({copy, rebind, params});
                applyOperations(operations, QStringLiteral("仅在此处复制音符"));
                return;
            }
            params["scope"] = "shared";
            if (!params.contains("new_id")) params["new_id"] = generatedId(QStringLiteral("note")).toStdString();
        } else if (opName == QStringLiteral("pattern.copy")) {
            if (!params.contains("scope")) params["scope"] = "independent";
        } else if (opName == QStringLiteral("clip.copy") || opName == QStringLiteral("clip.duplicate")) {
            if (!params.contains("scope")) params["scope"] = "shared";
            if (params.value("scope", std::string{}) == "this_copy") params["scope"] = "independent";
            if (params.value("scope", std::string{}) == "independent" && !params.contains("new_pattern_id"))
                params["new_pattern_id"] = generatedId(QStringLiteral("pattern")).toStdString();
            if (!params.contains("id")) params["id"] = generatedId(QStringLiteral("clip")).toStdString();
        }

        params["op"] = opName.toStdString();
        normalizeOperationFields(params);
        applyOperations(Json::array({params}), operationHistoryLabel(operation, arguments));
    }

    void deleteTimelineSelection(const QString& kind, const QString& clipId, const QStringList& ids) {
        if (!session) { fail(QStringLiteral("没有打开的工程")); return; }
        Json operations = Json::array();
        const QJsonObject project = currentProject();
        if (kind == QStringLiteral("clip")) {
            QStringList selected = ids;
            if (selected.isEmpty() && !clipId.isEmpty()) selected.push_back(clipId);
            for (const auto& id : selected) operations.push_back({{"op", "clip.delete"}, {"clip_id", id.toStdString()}});
        } else if (kind == QStringLiteral("note")) {
            const auto clips = project.value(QStringLiteral("clips")).toArray();
            const auto clipIt = std::find_if(clips.begin(), clips.end(), [&](const QJsonValue& value) {
                return value.toObject().value(QStringLiteral("id")).toString() == clipId;
            });
            if (clipIt == clips.end()) { fail(QStringLiteral("所选片段不存在")); return; }
            const QString sourcePattern = clipIt->toObject().value(QStringLiteral("pattern_id")).toString();
            if (sourcePattern.isEmpty()) { fail(QStringLiteral("所选片段没有可编辑的 MIDI Pattern")); return; }
            const QString scope = editScope == QStringLiteral("this_copy") ? QStringLiteral("clip") : QStringLiteral("shared");
            QString patternId = sourcePattern;
            QString copiedPattern;
            if (scope == QStringLiteral("clip")) {
                copiedPattern = generatedId(QStringLiteral("pattern"));
                operations.push_back({{"op", "pattern.copy"}, {"pattern_id", sourcePattern.toStdString()}, {"id", copiedPattern.toStdString()}, {"scope", "independent"}});
                operations.push_back({{"op", "clip.update"}, {"clip_id", clipId.toStdString()},
                                      {"fields", {{"pattern_id", copiedPattern.toStdString()}}}});
                patternId = copiedPattern;
            }
            for (const auto& id : ids) {
                const QString noteId = scope == QStringLiteral("clip") ? copiedPattern + QLatin1Char('.') + id : id;
                operations.push_back({{"op", "note.remove"}, {"pattern_id", patternId.toStdString()},
                                      {"note_id", noteId.toStdString()}, {"scope", "shared"}});
            }
        } else { fail(QStringLiteral("未知的时间线选择类型：%1").arg(kind)); return; }
        if (operations.empty()) { fail(QStringLiteral("没有选中可删除的对象")); return; }
        applyOperations(operations, QStringLiteral("删除所选内容"));
    }

    void duplicateTimelineSelection(const QString& kind, const QString& clipId, const QStringList& ids) {
        if (!session) { fail(QStringLiteral("没有打开的工程")); return; }
        const QJsonObject project = currentProject();
        Json operations = Json::array();
        if (kind == QStringLiteral("clip")) {
            QStringList selected = ids;
            if (selected.isEmpty() && !clipId.isEmpty()) selected.push_back(clipId);
            for (const auto& id : selected) {
                const QJsonArray clips = project.value(QStringLiteral("clips")).toArray();
                const auto found = std::find_if(clips.begin(), clips.end(), [&](const QJsonValue& value) {
                    return value.toObject().value(QStringLiteral("id")).toString() == id;
                });
                if (found == clips.end()) continue;
                const QJsonObject source = found->toObject();
                const QString newId = generatedId(QStringLiteral("clip"));
                const QString scope = editScope == QStringLiteral("this_copy") ? QStringLiteral("independent") : QStringLiteral("shared");
                Json op{{"op", "clip.copy"}, {"clip_id", id.toStdString()}, {"id", newId.toStdString()},
                        {"scope", scope.toStdString()},
                        {"start", rationalTime(quarterNotes(source.value(QStringLiteral("start"))) + quarterNotes(source.value(QStringLiteral("length"))))}};
                if (scope == QStringLiteral("independent")) op["new_pattern_id"] = generatedId(QStringLiteral("pattern")).toStdString();
                operations.push_back(std::move(op));
            }
        } else if (kind == QStringLiteral("note")) {
            const QJsonArray clips = project.value(QStringLiteral("clips")).toArray();
            const auto clipIt = std::find_if(clips.begin(), clips.end(), [&](const QJsonValue& value) {
                return value.toObject().value(QStringLiteral("id")).toString() == clipId;
            });
            if (clipIt == clips.end()) { fail(QStringLiteral("所选片段不存在")); return; }
            const QString sourcePattern = clipIt->toObject().value(QStringLiteral("pattern_id")).toString();
            if (sourcePattern.isEmpty()) { fail(QStringLiteral("所选片段没有可编辑的 MIDI Pattern")); return; }
            QString patternId = sourcePattern;
            QString copiedPattern;
            if (editScope == QStringLiteral("this_copy")) {
                copiedPattern = generatedId(QStringLiteral("pattern"));
                operations.push_back({{"op", "pattern.copy"}, {"pattern_id", sourcePattern.toStdString()}, {"id", copiedPattern.toStdString()}, {"scope", "independent"}});
                operations.push_back({{"op", "clip.update"}, {"clip_id", clipId.toStdString()},
                                      {"fields", {{"pattern_id", copiedPattern.toStdString()}}}});
                patternId = copiedPattern;
            }
            const QJsonArray patterns = project.value(QStringLiteral("patterns")).toArray();
            const auto patternIt = std::find_if(patterns.begin(), patterns.end(), [&](const QJsonValue& value) {
                return value.toObject().value(QStringLiteral("id")).toString() == sourcePattern;
            });
            if (patternIt == patterns.end()) { fail(QStringLiteral("所选片段的 Pattern 不存在")); return; }
            const QJsonArray notes = patternIt->toObject().value(QStringLiteral("notes")).toArray();
            for (const auto& selectedId : ids) {
                const auto noteIt = std::find_if(notes.begin(), notes.end(), [&](const QJsonValue& value) {
                    return value.toObject().value(QStringLiteral("id")).toString() == selectedId;
                });
                if (noteIt == notes.end()) continue;
                const QJsonObject note = noteIt->toObject();
                const QString sourceNoteId = editScope == QStringLiteral("this_copy") ? copiedPattern + QLatin1Char('.') + selectedId : selectedId;
                const QString newId = generatedId(QStringLiteral("note"));
                const Json newStart = rationalTime(quarterNotes(note.value(QStringLiteral("start"))) + quarterNotes(note.value(QStringLiteral("length"))));
                operations.push_back({{"op", "note.copy"}, {"pattern_id", patternId.toStdString()},
                                      {"note_id", sourceNoteId.toStdString()}, {"new_id", newId.toStdString()},
                                      {"start", newStart}, {"scope", "shared"}});
            }
        } else { fail(QStringLiteral("未知的时间线选择类型：%1").arg(kind)); return; }
        if (operations.empty()) { fail(QStringLiteral("没有选中可复制的对象")); return; }
        applyOperations(operations, QStringLiteral("复制所选内容"));
    }

    void beginEditGesture(const QString& kind, const QJsonObject& target, const QJsonObject& initial) {
        if (gestureKind.size()) { gestureKind.clear(); gestureTarget = {}; gestureInitial = {}; gestureValues = {}; }
        gestureKind = kind;
        gestureTarget = target;
        gestureInitial = initial;
        gestureValues = initial;
    }

    void updateEditGesture(const QJsonObject& values) {
        if (gestureKind.isEmpty()) return;
        for (auto it = values.begin(); it != values.end(); ++it) gestureValues.insert(it.key(), it.value());
    }
    void moveClipGesture(const QJsonObject& args) {
        const QJsonArray selected = args.value(QStringLiteral("clip_ids")).toArray();
        QStringList ids;
        for (const auto& value : selected) if (value.isString()) ids.push_back(value.toString());
        if (ids.isEmpty()) {
            const QString id = args.value(QStringLiteral("clip_id")).toString(args.value(QStringLiteral("id")).toString());
            if (!id.isEmpty()) ids.push_back(id);
        }
        if (ids.isEmpty()) { fail(QStringLiteral("没有选中可移动的片段")); return; }
        const QJsonObject project = currentProject();
        const QJsonArray clips = project.value(QStringLiteral("clips")).toArray();
        double delta = args.value(QStringLiteral("deltaStartQuarterNotes")).toDouble(
            args.value(QStringLiteral("delta_start")).toDouble(std::numeric_limits<double>::quiet_NaN()));
        if (!std::isfinite(delta) && args.contains(QStringLiteral("startQuarterNotes"))) {
            const QString anchorId = args.value(QStringLiteral("clip_id")).toString();
            const auto anchor = std::find_if(clips.begin(), clips.end(), [&](const QJsonValue& value) {
                return value.toObject().value(QStringLiteral("id")).toString() == anchorId;
            });
            if (anchor != clips.end()) delta = args.value(QStringLiteral("startQuarterNotes")).toDouble() -
                                                  quarterNotes(anchor->toObject().value(QStringLiteral("start")));
        }
        const QString trackId = args.value(QStringLiteral("targetTrackId")).toString(
            args.value(QStringLiteral("target_track_id")).toString());
        Json operations = Json::array();
        for (const auto& id : ids) {
            const auto clip = std::find_if(clips.begin(), clips.end(), [&](const QJsonValue& value) {
                return value.toObject().value(QStringLiteral("id")).toString() == id;
            });
            if (clip == clips.end()) { fail(QStringLiteral("所选片段已不存在：%1").arg(id)); return; }
            const QJsonObject source = clip->toObject();
            const double start = std::isfinite(delta)
                ? quarterNotes(source.value(QStringLiteral("start"))) + delta
                : args.value(QStringLiteral("startQuarterNotes")).toDouble();
            Json operation{{"op", "clip.move"}, {"clip_id", id.toStdString()}, {"start", rationalTime(start)}};
            if (!trackId.isEmpty()) operation["track_id"] = trackId.toStdString();
            operations.push_back(std::move(operation));
        }
        applyOperations(operations, QStringLiteral("移动片段"));
    }

    void resizeClipGesture(const QJsonObject& args) {
        QStringList ids;
        for (const auto& value : args.value(QStringLiteral("clip_ids")).toArray())
            if (value.isString()) ids.push_back(value.toString());
        if (ids.isEmpty()) {
            const QString id = args.value(QStringLiteral("clip_id")).toString(args.value(QStringLiteral("id")).toString());
            if (!id.isEmpty()) ids.push_back(id);
        }
        const double length = args.value(QStringLiteral("lengthQuarterNotes")).toDouble(
            args.value(QStringLiteral("length")).toDouble(std::numeric_limits<double>::quiet_NaN()));
        if (ids.isEmpty() || !std::isfinite(length)) { fail(QStringLiteral("片段长度或选择无效")); return; }
        Json operations = Json::array();
        for (const auto& id : ids)
            operations.push_back({{"op", "clip.resize"}, {"clip_id", id.toStdString()}, {"length", rationalTime(length)}});
        applyOperations(operations, QStringLiteral("调整片段长度"));
    }

    void updateNoteGesture(const QJsonObject& args) {
        const QString clipId = args.value(QStringLiteral("clip_id")).toString();
        if (clipId.isEmpty()) { fail(QStringLiteral("音符手势缺少 clip_id")); return; }
        const QJsonObject project = currentProject();
        const QJsonArray clips = project.value(QStringLiteral("clips")).toArray();
        const auto clip = std::find_if(clips.begin(), clips.end(), [&](const QJsonValue& value) {
            return value.toObject().value(QStringLiteral("id")).toString() == clipId;
        });
        if (clip == clips.end()) { fail(QStringLiteral("所选片段不存在")); return; }
        const QString sourcePattern = args.value(QStringLiteral("pattern_id")).toString(
            clip->toObject().value(QStringLiteral("pattern_id")).toString());
        if (sourcePattern.isEmpty()) { fail(QStringLiteral("片段没有 MIDI Pattern")); return; }
        QStringList ids;
        for (const auto& value : args.value(QStringLiteral("note_ids")).toArray())
            if (value.isString()) ids.push_back(value.toString());
        if (ids.isEmpty()) {
            const QString id = args.value(QStringLiteral("note_id")).toString(args.value(QStringLiteral("id")).toString());
            if (!id.isEmpty()) ids.push_back(id);
        }
        if (ids.isEmpty()) { fail(QStringLiteral("没有选中可编辑的音符")); return; }
        const QString scopeValue = args.value(QStringLiteral("scope")).toString(
            editScope == QStringLiteral("this_copy") ? QStringLiteral("clip") : QStringLiteral("shared"));
        const bool copyScope = scopeValue == QStringLiteral("clip") || scopeValue == QStringLiteral("this_copy") ||
                               args.value(QStringLiteral("independentCopy")).toBool() ||
                               args.value(QStringLiteral("independent_copy")).toBool();
        const QJsonArray patterns = project.value(QStringLiteral("patterns")).toArray();
        const auto pattern = std::find_if(patterns.begin(), patterns.end(), [&](const QJsonValue& value) {
            return value.toObject().value(QStringLiteral("id")).toString() == sourcePattern;
        });
        if (pattern == patterns.end()) { fail(QStringLiteral("所选片段的 Pattern 不存在")); return; }
        const QJsonArray notes = pattern->toObject().value(QStringLiteral("notes")).toArray();
        Json operations = Json::array();
        QString patternId = sourcePattern;
        QString copiedPattern;
        if (copyScope) {
            copiedPattern = generatedId(QStringLiteral("pattern"));
            operations.push_back({{"op", "pattern.copy"}, {"pattern_id", sourcePattern.toStdString()},
                                  {"id", copiedPattern.toStdString()}, {"scope", "independent"}});
            operations.push_back({{"op", "clip.update"}, {"clip_id", clipId.toStdString()},
                                  {"fields", {{"pattern_id", copiedPattern.toStdString()}}}});
            patternId = copiedPattern;
        }
        const double deltaStart = args.value(QStringLiteral("deltaStartQuarterNotes")).toDouble(
            args.value(QStringLiteral("delta_start")).toDouble(0.0));
        const int deltaPitch = args.value(QStringLiteral("deltaPitch")).toInt();
        for (const auto& id : ids) {
            const auto note = std::find_if(notes.begin(), notes.end(), [&](const QJsonValue& value) {
                return value.toObject().value(QStringLiteral("id")).toString() == id;
            });
            if (note == notes.end()) { fail(QStringLiteral("所选音符已不存在：%1").arg(id)); return; }
            QJsonObject fields;
            if (args.contains(QStringLiteral("startQuarterNotes")) || args.contains(QStringLiteral("start")) ||
                args.contains(QStringLiteral("deltaStartQuarterNotes")) || args.contains(QStringLiteral("delta_start"))) {
                const double start = args.contains(QStringLiteral("deltaStartQuarterNotes")) || args.contains(QStringLiteral("delta_start"))
                    ? quarterNotes(note->toObject().value(QStringLiteral("start"))) + deltaStart
                    : args.value(QStringLiteral("startQuarterNotes")).toDouble(
                        quarterNotes(args.value(QStringLiteral("start"))));
                fields.insert(QStringLiteral("start"), toQJsonObject(rationalTime(start)));
            }
            if (args.contains(QStringLiteral("lengthQuarterNotes")) || args.contains(QStringLiteral("length"))) {
                const double length = args.value(QStringLiteral("lengthQuarterNotes")).toDouble(
                    args.value(QStringLiteral("length")).toDouble());
                fields.insert(QStringLiteral("length"), toQJsonObject(rationalTime(length)));
            }
            if (args.contains(QStringLiteral("deltaPitch")))
                fields.insert(QStringLiteral("pitch"), note->toObject().value(QStringLiteral("pitch")).toInt() + deltaPitch);
            else if (args.contains(QStringLiteral("pitch"))) fields.insert(QStringLiteral("pitch"), args.value(QStringLiteral("pitch")));
            if (args.contains(QStringLiteral("velocity"))) fields.insert(QStringLiteral("velocity"), args.value(QStringLiteral("velocity")));
            const QString noteId = copyScope ? copiedPattern + QLatin1Char('.') + id : id;
            operations.push_back({{"op", "note.update"}, {"pattern_id", patternId.toStdString()},
                                  {"note_id", noteId.toStdString()}, {"fields", fromQJsonObject(fields)},
                                  {"scope", "shared"}});
        }
        if (operations.empty()) { fail(QStringLiteral("音符手势没有可提交的字段")); return; }
        applyOperations(operations, QStringLiteral("编辑音符"));
    }

    void endEditGesture() {
        if (gestureKind.isEmpty()) {
            fail(QStringLiteral("没有活动的时间线手势，编辑未提交"));
            return;
        }
        const QString kind = gestureKind;
        QJsonObject args = gestureTarget;
        for (auto it = gestureValues.begin(); it != gestureValues.end(); ++it) args.insert(it.key(), it.value());
        gestureKind.clear();
        gestureTarget = {};
        gestureInitial = {};
        gestureValues = {};
        if (kind == QStringLiteral("clip.move") || kind == QStringLiteral("clip-move")) {
            moveClipGesture(args);
        } else if (kind == QStringLiteral("clip.resize") || kind == QStringLiteral("clip-resize")) {
            resizeClipGesture(args);
        } else if (kind == QStringLiteral("clip.create")) {
            dispatchOperation(QStringLiteral("clip.create"), args);
        } else if (kind == QStringLiteral("note.create")) {
            dispatchOperation(QStringLiteral("note.create"), args);
        } else if (kind == QStringLiteral("note.move") || kind == QStringLiteral("note.resize") ||
                   kind == QStringLiteral("note.velocity") || kind == QStringLiteral("note-resize")) {
            updateNoteGesture(args);
        } else {
            fail(QStringLiteral("不支持的时间线手势：%1").arg(kind));
        }
    }

    void cancelEditGesture() {
        gestureKind.clear(); gestureTarget = {}; gestureInitial = {}; gestureValues = {};
    }

    void beginParameterGesture(const QString& deviceId, const QString& key, double value) {
        if (!session) { fail(QStringLiteral("没有打开的工程")); return; }
        if (!std::isfinite(value)) { fail(QStringLiteral("参数值无效")); return; }
        try {
            const auto service = session->state(client);
            const divisi::ParameterAddress target{deviceId.toStdString(), key.toStdString()};
            auto [token, result] = session->beginGesture(client, service.activeBranch, target, value);
            if (!result.ok) { fail(errorMessage(result)); return; }
            parameterGestureToken = token.value;
            parameterGestureAddress = target;
            parameterGestureValue = value;
            setParameterGesturePresentation(deviceId, key);
            parameterGestureActive = true;
            succeed(QStringLiteral("已接管参数：%1/%2").arg(deviceId, key));
        } catch (const std::exception& error) {
            fail(QStringLiteral("无法开始参数手势：%1").arg(QString::fromUtf8(error.what())));
        }
    }

    void previewParameterGesture(double value) {
        if (!session || !parameterGestureActive) { fail(QStringLiteral("当前没有活动的参数手势")); return; }
        const auto result = session->changeGesture(client, parameterGestureToken, value);
        if (!result.ok) { fail(errorMessage(result)); return; }
        parameterGestureValue = value;
        publishState(false);
    }

    void finishParameterGesture(bool commit) {
        if (!session || !parameterGestureActive) return;
        const QString label = parameterGestureHistoryLabel();
        const auto result = commit
            ? session->endGesture(client, parameterGestureToken, label.toStdString())
            : session->cancelGesture(client, parameterGestureToken);
        if (!result.ok) { fail(errorMessage(result)); return; }
        parameterGestureActive = false;
        parameterGestureToken.clear();
        parameterGestureTrackName.clear();
        parameterGestureDisplayName.clear();
        parameterGestureUnit.clear();
        parameterGestureValue = 0.0;
        publishState(false, commit);
        succeed(commit ? QStringLiteral("参数更改已提交") : QStringLiteral("已取消参数更改"));
    }

    void cleanup() {
        if (session && subscription) session->unsubscribe(subscription);
        subscription = 0;
        if (parameterGestureActive && session) {
            (void)session->cancelGesture(client, parameterGestureToken);
            parameterGestureActive = false;
        }
        if (observations) observations->shutdown();
        session.reset();
        if (live) live->stop_pipewire();
        live.reset();
        observations.reset();
    }
};

StudioController::StudioController(LaunchOptions options, QObject* parent)
    : QObject(parent), options_(std::move(options)), worker_(new Worker) {
    deviceCatalog_ = createDeviceCatalog();
    worker_->owner = this;
    worker_->options = options_;
    worker_->context = new QObject;
    worker_->context->moveToThread(&workerThread_);
    QObject::connect(&workerThread_, &QThread::finished, worker_->context, &QObject::deleteLater);
    workerThread_.setObjectName(QStringLiteral("Divisi Studio Service"));
    workerThread_.start();
    livePollTimer_.setInterval(40);
    QObject::connect(&livePollTimer_, &QTimer::timeout, this, [this] {
        if (livePollPending_.exchange(true)) return;
        invokeWorker([this](Worker& worker) {
            worker.publishState(false);
            livePollPending_.store(false);
        });
    });
    statusText_ = QStringLiteral("正在准备工程…");
}

StudioController::~StudioController() {
    livePollTimer_.stop();
    if (worker_ && workerThread_.isRunning()) {
        QMetaObject::invokeMethod(worker_->context, [worker = worker_] { worker->cleanup(); },
                                  Qt::BlockingQueuedConnection);
        workerThread_.quit();
        workerThread_.wait();
    }
    delete worker_;
}

void StudioController::invokeWorker(std::function<void(Worker&)> task) {
    if (!worker_ || !workerThread_.isRunning()) return;
    QMetaObject::invokeMethod(worker_->context,
        [worker = worker_, task = std::move(task)]() mutable { task(*worker); },
        Qt::QueuedConnection);
}

void StudioController::start() {
    livePollTimer_.start();
    setStatus(QStringLiteral("正在准备工程…"));
    invokeWorker([](Worker& worker) { worker.initialize(); });
}

void StudioController::openProject(const QString& path) {
    loading_ = true; emit loadingChanged();
    setError({}); setStatus(QStringLiteral("正在打开工程…"));
    invokeWorker([path](Worker& worker) { worker.openPath(path, true); });
}

void StudioController::saveProject() {
    setStatus(QStringLiteral("正在检查工程保存状态…"));
    invokeWorker([](Worker& worker) { worker.save(); });
}

void StudioController::saveProjectAs(const QString& path) {
    setStatus(QStringLiteral("正在保存工程副本…"));
    invokeWorker([path](Worker& worker) { worker.saveAs(path); });
}

void StudioController::newProject() {
    loading_ = true; emit loadingChanged();
    setError({}); setStatus(QStringLiteral("正在创建新工程…"));
    invokeWorker([](Worker& worker) { worker.createNewProject(); });
}

void StudioController::loadDemo() {
    loading_ = true; emit loadingChanged();
    setError({}); setStatus(QStringLiteral("正在载入示例工程…"));
    invokeWorker([](Worker& worker) { worker.createDemoProject(); });
}

void StudioController::play() {
    invokeWorker([](Worker& worker) {
        worker.setTransport([](divisi::LiveRuntime& live) { return live.play(); }, QStringLiteral("播放"));
    });
}
void StudioController::pause() {
    invokeWorker([](Worker& worker) {
        worker.setTransport([](divisi::LiveRuntime& live) { return live.pause(); }, QStringLiteral("暂停"));
    });
}
void StudioController::stop() {
    invokeWorker([](Worker& worker) {
        worker.setTransport([](divisi::LiveRuntime& live) { return live.stop(true); }, QStringLiteral("停止"));
    });
}
void StudioController::seek(double qn) { invokeWorker([qn](Worker& worker) { worker.seek(qn); }); }
void StudioController::setLoop(bool enabled, double start, double end) {
    invokeWorker([enabled, start, end](Worker& worker) { worker.loop(enabled, start, end); });
}

void StudioController::selectBranch(const QString& name) {
    setStatus(QStringLiteral("正在切换分支…"));
    invokeWorker([name](Worker& worker) { worker.selectBranchNamed(name); });
}

void StudioController::selectTrack(const QString& id) {
    if (selectedTrackId_ == id) return;
    selectedTrackId_ = id;
    const QJsonArray clips = project_.value(QStringLiteral("clips")).toArray();
    const auto found = std::find_if(clips.begin(), clips.end(), [&](const QJsonValue& value) {
        return value.toObject().value(QStringLiteral("id")).toString() == selectedClipId_ &&
               value.toObject().value(QStringLiteral("track_id")).toString() == id;
    });
    if (found == clips.end()) selectedClipId_.clear();
    emit selectionChanged();
}

void StudioController::selectClip(const QString& id) {
    if (selectedClipId_ == id) return;
    selectedClipId_ = id;
    if (!id.isEmpty()) {
        for (const auto& value : project_.value(QStringLiteral("clips")).toArray()) {
            const QJsonObject clip = value.toObject();
            if (clip.value(QStringLiteral("id")).toString() == id) {
                selectedTrackId_ = clip.value(QStringLiteral("track_id")).toString();
                break;
            }
        }
    }
    emit selectionChanged();
}

void StudioController::setViewport(double start, double scale, double verticalOffset) {
    if (!std::isfinite(start) || !std::isfinite(scale) || scale <= 0.0 || !std::isfinite(verticalOffset)) return;
    if (viewportStartQuarterNotes_ == start && viewportQuarterNotesPerPixel_ == scale &&
        viewportVerticalOffset_ == verticalOffset) return;
    viewportStartQuarterNotes_ = start;
    viewportQuarterNotesPerPixel_ = scale;
    viewportVerticalOffset_ = verticalOffset;
    emit viewportChanged();
}

void StudioController::serviceRequest(const QString& method, const QJsonObject& params) {
    invokeWorker([method, params](Worker& worker) { worker.runServiceRequest(method, params); });
}
void StudioController::dispatchGatewayRequest(nlohmann::json request,
                                             divisi::ClientContext client,
                                             std::stop_token stopToken,
                                             divisi::GatewayCompletion completion) {
    if (!completion) return;
    invokeWorker([request = std::move(request), client = std::move(client),
                  stopToken = std::move(stopToken), completion = std::move(completion)](Worker& worker) mutable {
        const nlohmann::json id = request.is_object()
            ? request.value("id", nlohmann::json(nullptr)) : nlohmann::json(nullptr);
        if (stopToken.stop_requested()) return;
        if (!worker.session) {
            completion({{"jsonrpc", "2.0"}, {"id", id},
                        {"error", {{"code", -32000}, {"message", "project service is not ready"}}}});
            return;
        }
        try {
            const auto response = worker.session->dispatch(request, client);
            if (request.is_object()) {
                const auto method = request.value("method", std::string{});
                if (method == "commit" || method == "merge" || method == "rewind" ||
                    method == "branch" || method == "undo" || method == "redo") {
                    worker.lastError.clear();
                    worker.publishState(false);
                }
            }
            completion(response);
        } catch (const std::exception& error) {
            completion({{"jsonrpc", "2.0"}, {"id", id},
                        {"error", {{"code", -32000}, {"message", error.what()}}}});
        }
    });
}

void StudioController::reportHostError(const QString& message) {
    setError(message);
    setStatus(QStringLiteral("宿主服务启动失败"));
}


void StudioController::setTimelineSelection(const QString& kind, const QString& clipId, const QStringList& ids) {
    QString selectedClip = clipId;
    if (kind == QStringLiteral("clip") && selectedClip.isEmpty() && !ids.isEmpty())
        selectedClip = ids.front();
    if (!selectedClip.isEmpty()) selectClip(selectedClip);
    else if (kind == QStringLiteral("clip") && !selectedClipId_.isEmpty()) {
        selectedClipId_.clear();
        emit selectionChanged();
    }
}

void StudioController::deleteTimelineSelection(const QString& kind, const QString& clipId, const QStringList& ids) {
    invokeWorker([kind, clipId, ids](Worker& worker) { worker.deleteTimelineSelection(kind, clipId, ids); });
}
void StudioController::duplicateTimelineSelection(const QString& kind, const QString& clipId, const QStringList& ids) {
    invokeWorker([kind, clipId, ids](Worker& worker) { worker.duplicateTimelineSelection(kind, clipId, ids); });
}
void StudioController::dispatchOperation(const QString& operation, const QJsonObject& args) {
    invokeWorker([operation, args](Worker& worker) { worker.dispatchOperation(operation, args); });
}
void StudioController::beginEditGesture(const QString& kind, const QJsonObject& target, const QJsonObject& initial) {
    invokeWorker([kind, target, initial](Worker& worker) { worker.beginEditGesture(kind, target, initial); });
}
void StudioController::updateEditGesture(const QJsonObject& values) {
    invokeWorker([values](Worker& worker) { worker.updateEditGesture(values); });
}
void StudioController::endEditGesture() { invokeWorker([](Worker& worker) { worker.endEditGesture(); }); }
void StudioController::cancelEditGesture() { invokeWorker([](Worker& worker) { worker.cancelEditGesture(); }); }
void StudioController::beginParameterGesture(const QString& deviceId, const QString& key, double value) {
    invokeWorker([deviceId, key, value](Worker& worker) { worker.beginParameterGesture(deviceId, key, value); });
}
void StudioController::previewParameterGesture(double value) {
    invokeWorker([value](Worker& worker) { worker.previewParameterGesture(value); });
}
void StudioController::endParameterGesture() { invokeWorker([](Worker& worker) { worker.finishParameterGesture(true); }); }
void StudioController::cancelParameterGesture() { invokeWorker([](Worker& worker) { worker.finishParameterGesture(false); }); }
void StudioController::deleteSelection() {
    const QString clip = selectedClipId_;
    if (clip.isEmpty()) return;
    invokeWorker([clip](Worker& worker) { worker.deleteTimelineSelection(QStringLiteral("clip"), clip, {clip}); });
}
void StudioController::duplicateSelection() {
    const QString clip = selectedClipId_;
    if (clip.isEmpty()) return;
    invokeWorker([clip](Worker& worker) { worker.duplicateTimelineSelection(QStringLiteral("clip"), clip, {clip}); });
}
void StudioController::editClip(const QString& clipId, const QString& scope) {
    if (scope != QStringLiteral("shared") && scope != QStringLiteral("this_copy")) {
        setError(QStringLiteral("片段编辑范围必须为 shared 或 this_copy"));
        return;
    }
    selectClip(clipId);
    invokeWorker([clipId, scope](Worker& worker) {
        if (!worker.session) { worker.fail(QStringLiteral("没有打开的工程")); return; }
        const auto project = worker.currentProject();
        const QJsonArray clips = project.value(QStringLiteral("clips")).toArray();
        const auto clipIt = std::find_if(clips.begin(), clips.end(), [&](const QJsonValue& value) {
            return value.toObject().value(QStringLiteral("id")).toString() == clipId;
        });
        if (clipIt == clips.end()) { worker.fail(QStringLiteral("所选片段不存在")); return; }
        if (scope == QStringLiteral("this_copy") &&
            clipIt->toObject().value(QStringLiteral("pattern_id")).toString().isEmpty()) {
            worker.fail(QStringLiteral("所选片段没有可独立编辑的 MIDI Pattern"));
            return;
        }
        worker.editScope = scope;
        worker.succeed(scope == QStringLiteral("this_copy")
            ? QStringLiteral("下次 Pattern 编辑仅影响此处")
            : QStringLiteral("Pattern 编辑将影响所有引用"));
    });
}
void StudioController::undo() { invokeWorker([](Worker& worker) { worker.runUndo(false); }); }
void StudioController::redo() { invokeWorker([](Worker& worker) { worker.runUndo(true); }); }

#define DIVISI_GETTER(name, member, type) type StudioController::name() const { return member; }
DIVISI_GETTER(projectName, projectName_, QString)
DIVISI_GETTER(projectPath, projectPath_, QString)
DIVISI_GETTER(statusText, statusText_, QString)
DIVISI_GETTER(errorText, errorText_, QString)
DIVISI_GETTER(loading, loading_, bool)
DIVISI_GETTER(dirty, dirty_, bool)
DIVISI_GETTER(branchName, branchName_, QString)
DIVISI_GETTER(revisionId, revisionId_, QString)
DIVISI_GETTER(project, project_, QJsonObject)
DIVISI_GETTER(selectedTrackId, selectedTrackId_, QString)
DIVISI_GETTER(selectedClipId, selectedClipId_, QString)
DIVISI_GETTER(playing, playing_, bool)
DIVISI_GETTER(playheadQuarterNotes, playheadQuarterNotes_, double)
DIVISI_GETTER(loopEnabled, loopEnabled_, bool)
DIVISI_GETTER(loopStartQuarterNotes, loopStartQuarterNotes_, double)
DIVISI_GETTER(loopEndQuarterNotes, loopEndQuarterNotes_, double)
DIVISI_GETTER(masterPeakLeft, masterPeakLeft_, double)
DIVISI_GETTER(masterPeakRight, masterPeakRight_, double)
DIVISI_GETTER(trackPeaks, trackPeaks_, QJsonObject)
DIVISI_GETTER(parameterReadouts, parameterReadouts_, QJsonObject)
DIVISI_GETTER(deviceCatalog, deviceCatalog_, QJsonObject)
DIVISI_GETTER(canUndo, canUndo_, bool)
DIVISI_GETTER(canRedo, canRedo_, bool)
DIVISI_GETTER(history, history_, QJsonArray)
DIVISI_GETTER(branches, branches_, QJsonArray)
DIVISI_GETTER(capabilities, capabilities_, QJsonObject)
DIVISI_GETTER(viewportStartQuarterNotes, viewportStartQuarterNotes_, double)
DIVISI_GETTER(viewportQuarterNotesPerPixel, viewportQuarterNotesPerPixel_, double)
DIVISI_GETTER(viewportVerticalOffset, viewportVerticalOffset_, double)
#undef DIVISI_GETTER
QJsonObject StudioController::engineStats() const {
    const auto snapshot = engineStatsSnapshot_.load(std::memory_order_acquire);
    return snapshot ? *snapshot : QJsonObject{};
}

void StudioController::setStatus(QString text) {
    if (statusText_ == text) return;
    statusText_ = std::move(text);
    emit statusChanged();
}
void StudioController::setError(QString text) {
    if (errorText_ == text) return;
    errorText_ = std::move(text);
    emit errorChanged();
}

void StudioController::applyState(State state) {
    const bool projectChanged = projectName_ != state.projectName || project_ != state.project;
    const bool pathChanged = projectPath_ != state.projectPath;
    const bool statusChanged = statusText_ != state.statusText;
    const bool errorChanged = errorText_ != state.errorText;
    const bool revisionChanged = branchName_ != state.branchName || revisionId_ != state.revisionId;
    const bool loadingChanged = loading_ != state.loading;
    const bool dirtyChanged = dirty_ != state.dirty;
    const bool transportChanged = playing_ != state.playing || playheadQuarterNotes_ != state.playheadQuarterNotes;
    const bool loopChanged = loopEnabled_ != state.loopEnabled ||
        loopStartQuarterNotes_ != state.loopStartQuarterNotes ||
        loopEndQuarterNotes_ != state.loopEndQuarterNotes;
    const bool metersChanged = masterPeakLeft_ != state.masterPeakLeft ||
        masterPeakRight_ != state.masterPeakRight || trackPeaks_ != state.trackPeaks;
    const bool readoutsChanged = parameterReadouts_ != state.parameterReadouts;
    const bool historyChanged = canUndo_ != state.canUndo || canRedo_ != state.canRedo ||
        history_ != state.history || branches_ != state.branches;
    const bool capabilitiesChanged = capabilities_ != state.capabilities;

    projectName_ = std::move(state.projectName);
    projectPath_ = std::move(state.projectPath);
    statusText_ = std::move(state.statusText);
    errorText_ = std::move(state.errorText);
    branchName_ = std::move(state.branchName);
    revisionId_ = std::move(state.revisionId);
    project_ = std::move(state.project);
    loading_ = state.loading;
    dirty_ = state.dirty;
    playing_ = state.playing;
    playheadQuarterNotes_ = state.playheadQuarterNotes;
    loopEnabled_ = state.loopEnabled;
    loopStartQuarterNotes_ = state.loopStartQuarterNotes;
    loopEndQuarterNotes_ = state.loopEndQuarterNotes;
    masterPeakLeft_ = state.masterPeakLeft;
    masterPeakRight_ = state.masterPeakRight;
    trackPeaks_ = std::move(state.trackPeaks);
    parameterReadouts_ = std::move(state.parameterReadouts);
    canUndo_ = state.canUndo;
    canRedo_ = state.canRedo;
    history_ = std::move(state.history);
    branches_ = std::move(state.branches);
    capabilities_ = std::move(state.capabilities);
    engineStatsSnapshot_.store(
        std::make_shared<const QJsonObject>(std::move(state.engineStats)),
        std::memory_order_release);

    if (pathChanged) emit projectPathChanged();
    if (statusChanged) emit this->statusChanged();
    if (errorChanged) emit this->errorChanged();
    if (revisionChanged) emit this->revisionChanged();
    if (loadingChanged) emit this->loadingChanged();
    if (dirtyChanged) emit this->dirtyChanged();
    if (transportChanged) emit this->transportChanged();
    if (loopChanged) emit this->loopChanged();
    if (metersChanged) emit this->metersChanged();
    if (readoutsChanged) emit parameterReadoutsChanged();
    if (historyChanged) emit this->historyChanged();
    if (capabilitiesChanged) emit this->capabilitiesChanged();
    if (projectChanged) emit this->projectChanged();

    bool selectionWasChanged = false;
    if (state.resetSelection) {
        selectionWasChanged = selectedTrackId_ != state.suggestedTrackId ||
                              selectedClipId_ != state.suggestedClipId;
        selectedTrackId_ = std::move(state.suggestedTrackId);
        selectedClipId_ = std::move(state.suggestedClipId);
    } else {
        const QJsonArray tracks = project_.value(QStringLiteral("tracks")).toArray();
        const QJsonArray clips = project_.value(QStringLiteral("clips")).toArray();
        const bool trackStillExists = std::any_of(tracks.begin(), tracks.end(), [&](const QJsonValue& value) {
            return value.toObject().value(QStringLiteral("id")).toString() == selectedTrackId_;
        });
        const auto selectedClip = std::find_if(clips.begin(), clips.end(), [&](const QJsonValue& value) {
            return value.toObject().value(QStringLiteral("id")).toString() == selectedClipId_;
        });
        if (!selectedTrackId_.isEmpty() && !trackStillExists) {
            selectedTrackId_.clear();
            selectionWasChanged = true;
        }
        if (!selectedClipId_.isEmpty() && selectedClip == clips.end()) {
            selectedClipId_.clear();
            selectionWasChanged = true;
        } else if (selectedClip != clips.end()) {
            const QString clipTrack = selectedClip->toObject().value(QStringLiteral("track_id")).toString();
            if (selectedTrackId_ != clipTrack) {
                selectedTrackId_ = clipTrack;
                selectionWasChanged = true;
            }
        }
    }
    if (selectionWasChanged) emit selectionChanged();
}

} // namespace divisi::desktop
