#include "studio_controller.hpp"
#include "audio_workspace.hpp"
#include "freeze_workspace.hpp"
#include "timeline/project_clock.hpp"
#include "delivery_controller.hpp"
#include "access_controller.hpp"
#include "review_controller.hpp"

#include <divisi/commands.hpp>
#include <divisi/catalog.hpp>
#include <divisi/live.hpp>
#include <divisi/pipewire.hpp>
#include <divisi/model.hpp>
#include <divisi/external.hpp>
#include <divisi/synth.hpp>
#include <divisi/midi.hpp>
#include <divisi/take.hpp>
#include <divisi/session.hpp>
#include <divisi/observation.hpp>
#include <divisi/trial_lab.hpp>
#include <divisi/media.hpp>

#include <nlohmann/json.hpp>

#include <QByteArray>
#include <QBuffer>
#include <QCryptographicHash>
#include <QImageReader>
#include <QUrl>
#include <QDir>
#include <QJsonDocument>
#include <QJsonParseError>
#include <QMetaObject>
#include <QPointer>
#include <QRunnable>
#include <QStandardPaths>
#include <QSettings>
#include <QUuid>
#include <QVariant>
#include <QSet>
#include <QStringList>
#include <QVector>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <optional>
#include <chrono>
#include <utility>
#include <limits>
#include <numeric>
#include <string_view>
#include <map>
#include <functional>
#include <initializer_list>
#include <set>
#include <mutex>
#include <span>
#include <stdexcept>
#include <random>
#include <bit>
#include <thread>

namespace divisi::desktop {
namespace {
using Json = nlohmann::json;

QString uuid() {
    return QUuid::createUuid().toString(QUuid::WithoutBraces);
}

std::filesystem::path fsPath(const QString& text) {
    QString localPath = text;
    if (text.startsWith(QStringLiteral("file:"), Qt::CaseInsensitive)) {
        const QUrl url(text);
        if (!url.isLocalFile()) throw std::invalid_argument("trusted local operation requires a file URL or path");
        localPath = url.toLocalFile();
    }
    const QByteArray utf8 = localPath.toUtf8();
    return std::filesystem::path(std::string(utf8.constData(), static_cast<std::size_t>(utf8.size())));
}

QString qString(const std::string& text) {
    return QString::fromUtf8(text.data(), static_cast<qsizetype>(text.size()));
}

QJsonObject emptyAudioRecordingState() {
    return {
        {QStringLiteral("active"), false},
        {QStringLiteral("phase"), QStringLiteral("idle")},
        {QStringLiteral("message"), QString{}},
        {QStringLiteral("error"), QString{}},
        {QStringLiteral("captured_frames"), QStringLiteral("0")},
        {QStringLiteral("dropped_frames"), QStringLiteral("0")},
        {QStringLiteral("start_frame"), QStringLiteral("0")},
        {QStringLiteral("end_frame"), QStringLiteral("0")},
        {QStringLiteral("sources"), QJsonArray{}},
        {QStringLiteral("takes"), QJsonArray{}},
    };
}

QJsonObject emptyAudioBakeState() {
    return {
        {QStringLiteral("busy"), false},
        {QStringLiteral("kind"), QString{}},
        {QStringLiteral("clip_id"), QString{}},
        {QStringLiteral("status"), QStringLiteral("idle")},
        {QStringLiteral("error"), QString{}},
        {QStringLiteral("available"), false},
        {QStringLiteral("restore_available"), false},
        {QStringLiteral("recipe"), QJsonObject{}},
        {QStringLiteral("progress"), -1.0},
        {QStringLiteral("cancellable"), false},
    };
}
QJsonObject emptyTrackFreezeState() {
    return {
        {QStringLiteral("busy"), false},
        {QStringLiteral("cancellable"), false},
        {QStringLiteral("track_id"), QString{}},
        {QStringLiteral("status"), QStringLiteral("就绪")},
        {QStringLiteral("error"), QString{}},
        {QStringLiteral("progress"), -1.0},
    };
}

QJsonObject emptyLiveGraphStatus() {
    return {
        {QStringLiteral("compiling"), false},
        {QStringLiteral("active_project_id"), QString{}},
        {QStringLiteral("active_branch"), QString{}},
        {QStringLiteral("active_revision"), QString{}},
        {QStringLiteral("requested_project_id"), QString{}},
        {QStringLiteral("requested_branch"), QString{}},
        {QStringLiteral("requested_revision"), QString{}},
        {QStringLiteral("error"), QString{}},
        {QStringLiteral("delay_compensation_frames"), 0},
        {QStringLiteral("rendering_original_sources"), false},
        {QStringLiteral("sample_rate"), 0},
    };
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

QJsonArray waveformPeakArray(std::span<const divisi::Stereo> samples,
                             std::uint64_t firstFrame, int requestedBins) {
    QJsonArray peaks;
    if (samples.empty()) return peaks;
    const std::size_t count = samples.size();
    const std::size_t bins = std::min<std::size_t>(
        count, static_cast<std::size_t>(std::clamp(requestedBins, 1, 4096)));
    for (std::size_t index = 0; index < bins; ++index) {
        const std::size_t begin = count * index / bins;
        const std::size_t end = count * (index + 1) / bins;
        float minLeft = std::numeric_limits<float>::infinity();
        float maxLeft = -std::numeric_limits<float>::infinity();
        float minRight = std::numeric_limits<float>::infinity();
        float maxRight = -std::numeric_limits<float>::infinity();
        for (std::size_t frame = begin; frame < end; ++frame) {
            const auto sample = samples[frame];
            if (!std::isfinite(sample.l) || !std::isfinite(sample.r))
                throw std::runtime_error("source PCM contains a non-finite sample");
            minLeft = std::min(minLeft, sample.l);
            maxLeft = std::max(maxLeft, sample.l);
            minRight = std::min(minRight, sample.r);
            maxRight = std::max(maxRight, sample.r);
        }
        peaks.append(QJsonObject{
            {QStringLiteral("start_frame"), static_cast<qint64>(firstFrame + begin)},
            {QStringLiteral("frames"), static_cast<qint64>(end - begin)},
            {QStringLiteral("min_left"), static_cast<double>(minLeft)},
            {QStringLiteral("max_left"), static_cast<double>(maxLeft)},
            {QStringLiteral("min_right"), static_cast<double>(minRight)},
            {QStringLiteral("max_right"), static_cast<double>(maxRight)},
        });
    }
    return peaks;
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
std::string rpcErrorCode(const Json& response) {
    if (!response.is_object() || !response.contains("error") ||
        !response["error"].is_object()) return {};
    const Json& error = response["error"];
    if (!error.contains("data") || !error["data"].is_object()) return {};
    return error["data"].value("code", std::string{});
}

bool tapCaptureInvalidated(const Json& response) {
    const std::string code = rpcErrorCode(response);
    return code == "NOT_FOUND" || code == "STALE_REVISION" ||
           code == "PERMISSION_DENIED" || code == "FORBIDDEN";
}
QString tapInvalidationMessage(const Json& response) {
    const QString original = rpcErrorText(response);
    return original.isEmpty() ? QStringLiteral("Live采样已失效")
                              : QStringLiteral("Live采样已失效：%1").arg(original);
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
            if (kind == QStringLiteral("synth")) {
                const auto key = parameter.value("key", std::string{});
                const auto parentKey = divisi::legacy_synth_parent_key(key);
                if (!parentKey.empty()) projection["legacy_parent_key"] = std::string(parentKey);
            }
            parameters.append(toQJsonObject(projection));
        }
        catalog.insert(kind, parameters);
    }
    return catalog;
}

QJsonObject createModulationSourceCatalog() {
    QJsonObject catalog;
    const Json actual = divisi::deviceCatalog();
    for (const auto& device : actual) {
        const QString kind = qString(device.value("kind", std::string{}));
        QJsonArray sources;
        for (const auto& source : device.value("modulation_sources", Json::array())) {
            Json projection = source;
            projection["device_kind"] = kind.toStdString();
            projection["scope"] = "global";
            projection["port"] = projection.value("key", std::string{});
            sources.append(toQJsonObject(projection));
        }
        catalog.insert(kind, sources);
    }
    return catalog;
}

QJsonArray createSynthModulationSourceCatalog() {
    QJsonArray sources;
    for (const auto& source : divisi::synth_modulation_source_specs()) {
        const auto asQString = [](std::string_view text) {
            return QString::fromUtf8(text.data(), static_cast<qsizetype>(text.size()));
        };
        sources.append(QJsonObject{
            {QStringLiteral("device_kind"), QStringLiteral("synth")},
            {QStringLiteral("source_id"), static_cast<int>(source.id)},
            {QStringLiteral("key"), asQString(source.key)},
            {QStringLiteral("name"), asQString(source.name)},
            {QStringLiteral("unit"), asQString(source.unit)},
            {QStringLiteral("min"), source.min},
            {QStringLiteral("max"), source.max},
            {QStringLiteral("default_value"), source.defaultValue},
            {QStringLiteral("scope"), source.scope == divisi::SynthModScope::per_note
                ? QStringLiteral("per_note") : QStringLiteral("global")},
            {QStringLiteral("graph_port"), false},
        });
    }
    return sources;
}

double quarterNotes(const QJsonValue& value) {
    if (value.isDouble()) return value.toDouble();
    if (!value.isObject()) return 0.0;
    const QJsonObject time = value.toObject();
    const double denominator = time.value(QStringLiteral("denominator")).toDouble(1.0);
    if (denominator == 0.0) return 0.0;
    return time.value(QStringLiteral("numerator")).toDouble() / denominator;
}

std::optional<divisi::MusicalTime> musicalTimeValue(const QJsonValue& value) {
    try {
        if (value.isObject()) {
            const QJsonObject object = value.toObject();
            bool numeratorOk = false;
            bool denominatorOk = false;
            const qlonglong numerator = object.value(QStringLiteral("numerator"))
                                            .toVariant().toLongLong(&numeratorOk);
            const qlonglong denominator = object.value(QStringLiteral("denominator"))
                                              .toVariant().toLongLong(&denominatorOk);
            if (!numeratorOk || !denominatorOk || denominator <= 0) return std::nullopt;
            return divisi::MusicalTime{numerator, denominator};
        }
        if (!value.isDouble()) return std::nullopt;
        const double qn = value.toDouble();
        if (!std::isfinite(qn)) return std::nullopt;
        constexpr std::int64_t denominator = 1'000'000'000;
        const long double scaled = static_cast<long double>(qn) * denominator;
        if (scaled < static_cast<long double>(std::numeric_limits<std::int64_t>::min()) ||
            scaled > static_cast<long double>(std::numeric_limits<std::int64_t>::max()))
            return std::nullopt;
        return divisi::MusicalTime{static_cast<std::int64_t>(std::llround(scaled)), denominator};
    } catch (...) {
        return std::nullopt;
    }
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

std::optional<divisi::MusicalTime> musicalTimeFromQuarterNotes(double qn) {
    if (!std::isfinite(qn)) return std::nullopt;
    constexpr std::int64_t denominator = 9600;
    const long double scaled = static_cast<long double>(qn) * denominator;
    if (scaled < static_cast<long double>(std::numeric_limits<std::int64_t>::min()) ||
        scaled > static_cast<long double>(std::numeric_limits<std::int64_t>::max())) return std::nullopt;
    return divisi::MusicalTime{static_cast<std::int64_t>(std::llround(scaled)), denominator};
}

std::optional<std::uint64_t> unsignedJsonValue(const QJsonValue& value) {
    if (!value.isDouble()) return std::nullopt;
    const double number = value.toDouble();
    if (!std::isfinite(number) || number < 0.0 || std::trunc(number) != number ||
        static_cast<long double>(number) >= std::ldexp(1.0L, 64)) return std::nullopt;
    return static_cast<std::uint64_t>(number);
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

struct ScheduledAutomationPoint {
    std::uint64_t frame{};
    double value{};
};

struct ScheduledAutomationLane {
    QString interpolation;
    std::vector<ScheduledAutomationPoint> points;
};

using ScheduledAutomation = std::map<QString, ScheduledAutomationLane>;

QString automationAddress(const QString& deviceId, const QString& key) {
    return deviceId + QChar(0x1f) + key;
}

ScheduledAutomation compileAutomation(const QJsonObject& project,
                                      const divisi::TimelineClock& clock) {
    ScheduledAutomation result;
    const QJsonArray lanes = project.value(QStringLiteral("automation")).toArray();
    for (const QJsonValue& laneValue : lanes) {
        if (!laneValue.isObject()) continue;
        const QJsonObject lane = laneValue.toObject();
        const QJsonObject target = lane.value(QStringLiteral("target")).toObject();
        const QString deviceId = target.value(QStringLiteral("device_id")).toString();
        const QString key = target.value(QStringLiteral("key")).toString();
        const QJsonArray points = lane.value(QStringLiteral("points")).toArray();
        if (deviceId.isEmpty() || key.isEmpty() || points.isEmpty()) continue;
        ScheduledAutomationLane schedule;
        schedule.interpolation = lane.value(QStringLiteral("interpolation")).toString();
        schedule.points.reserve(static_cast<std::size_t>(points.size()));
        bool valid = true;
        for (const QJsonValue& pointValue : points) {
            if (!pointValue.isObject()) { valid = false; break; }
            const QJsonObject point = pointValue.toObject();
            const auto at = musicalTimeValue(point.value(QStringLiteral("at")));
            const QJsonValue value = point.value(QStringLiteral("value"));
            if (!at || !value.isDouble() || !std::isfinite(value.toDouble())) {
                valid = false;
                break;
            }
            try {
                schedule.points.push_back({clock.frame_at(*at), value.toDouble()});
            } catch (...) {
                valid = false;
                break;
            }
        }
        if (!valid || schedule.points.empty()) continue;
        std::stable_sort(schedule.points.begin(), schedule.points.end(),
            [](const auto& left, const auto& right) { return left.frame < right.frame; });
        result.emplace(automationAddress(deviceId, key), std::move(schedule));
    }
    return result;
}

std::optional<double> automationAt(const ScheduledAutomation& automation,
                                   const QString& deviceId,
                                   const QString& key,
                                   std::uint64_t frame) {
    const auto lane = automation.find(automationAddress(deviceId, key));
    if (lane == automation.end() || lane->second.points.empty()) return std::nullopt;
    const auto& points = lane->second.points;
    const auto upper = std::upper_bound(points.begin(), points.end(), frame,
        [](std::uint64_t at, const ScheduledAutomationPoint& point) { return at < point.frame; });
    if (upper == points.begin() || upper == points.end()) {
        if (upper == points.begin()) return std::nullopt;
        const auto& last = points.back();
        return frame == last.frame ? std::optional<double>(last.value) : std::nullopt;
    }
    const auto& left = *(upper - 1);
    const auto& right = *upper;
    if ((lane->second.interpolation != QStringLiteral("linear") &&
         lane->second.interpolation != QStringLiteral("cubic")) || right.frame == left.frame)
        return left.value;
    double fraction = static_cast<double>(frame - left.frame) /
                      static_cast<double>(right.frame - left.frame);
    if (lane->second.interpolation == QStringLiteral("cubic"))
        fraction = fraction * fraction * (3.0 - 2.0 * fraction);
    return left.value + (right.value - left.value) * fraction;
}

QJsonArray modulationSources(const QJsonObject& project,
                             const QString& deviceId,
                             const QString& key,
                             const std::vector<divisi::LiveModulationSourceSnapshot>& observations) {
    QJsonArray sources;
    const QJsonArray modulations = project.value(QStringLiteral("modulations")).toArray();
    for (const auto& source : observations) {
        const QString sourceId = qString(source.sourceDeviceId);
        const QString sourcePort = qString(source.sourcePort);
        QJsonObject entry{{QStringLiteral("source_device_id"), sourceId},
                          {QStringLiteral("source_port"), sourcePort},
                          {QStringLiteral("value"), source.value}};
        for (const auto& value : modulations) {
            const QJsonObject modulation = value.toObject();
            const QJsonObject target = modulation.value(QStringLiteral("target")).toObject();
            if (target.value(QStringLiteral("device_id")).toString() == deviceId &&
                target.value(QStringLiteral("key")).toString() == key &&
                modulation.value(QStringLiteral("source_device_id")).toString() == sourceId &&
                modulation.value(QStringLiteral("source_port")).toString(QStringLiteral("out")) == sourcePort) {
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

Json sessionResultJson(const divisi::SessionResult& result) {
    Json projected{
        {"ok", result.ok},
        {"code", result.code},
        {"message", result.message},
        {"branch", result.branch},
        {"revision_id", result.revisionId},
        {"transaction_id", result.transactionId},
        {"target", result.target},
        {"asset_id", result.assetId},
        {"clip_id", result.clipId},
        {"track_id", result.trackId},
        {"device_id", result.deviceId},
        {"content_hash", result.contentHash},
        {"asset_ids", result.assetIds},
        {"pad_ids", result.padIds},
    };
    if (result.assetIndex) projected["asset_index"] = *result.assetIndex;
    return projected;
}

QString generatedId(const QString& prefix) {
    return prefix + QLatin1Char('.') + uuid();
}

struct ProjectBranchPreference {
    QString projectId;
    QString branch;
};

QString projectBranchPreferenceKey(const std::filesystem::path& root) {
    std::error_code error;
    std::filesystem::path canonical = std::filesystem::weakly_canonical(root, error);
    if (error) {
        error.clear();
        canonical = std::filesystem::absolute(root, error);
        if (error) canonical = root;
        canonical = canonical.lexically_normal();
    }
    const auto utf8 = canonical.generic_u8string();
    const QByteArray bytes(reinterpret_cast<const char*>(utf8.data()),
                           static_cast<qsizetype>(utf8.size()));
    return QString::fromLatin1(QCryptographicHash::hash(
        bytes, QCryptographicHash::Sha256).toHex());
}

ProjectBranchPreference loadProjectBranchPreference(
    const std::filesystem::path& root) {
    QSettings settings;
    settings.beginGroup(QStringLiteral("studio/projectBranches"));
    settings.beginGroup(projectBranchPreferenceKey(root));
    ProjectBranchPreference preference{
        settings.value(QStringLiteral("project_id")).toString(),
        settings.value(QStringLiteral("branch")).toString()};
    settings.endGroup();
    settings.endGroup();
    if (preference.projectId.isEmpty() || preference.branch.isEmpty()) return {};
    return preference;
}

void saveProjectBranchPreference(const std::filesystem::path& root,
                                 const QString& projectId,
                                 const QString& branch) {
    if (projectId.isEmpty() || branch.isEmpty()) return;
    QSettings settings;
    settings.beginGroup(QStringLiteral("studio/projectBranches"));
    settings.beginGroup(projectBranchPreferenceKey(root));
    settings.setValue(QStringLiteral("project_id"), projectId);
    settings.setValue(QStringLiteral("branch"), branch);
    settings.endGroup();
    settings.endGroup();
    settings.sync();
}
QString trialErrorCodeName(divisi::TrialLabErrorCode code) {
    using Code = divisi::TrialLabErrorCode;
    switch (code) {
    case Code::invalidRequest: return QStringLiteral("invalidRequest");
    case Code::unsupportedSelection: return QStringLiteral("unsupportedSelection");
    case Code::missingAsset: return QStringLiteral("missingAsset");
    case Code::staleSnapshot: return QStringLiteral("staleSnapshot");
    case Code::notAuthorized: return QStringLiteral("notAuthorized");
    case Code::faustFailure: return QStringLiteral("faustFailure");
    case Code::referenceFailure: return QStringLiteral("referenceFailure");
    case Code::cancelled: return QStringLiteral("cancelled");
    case Code::resourceLimit: return QStringLiteral("resourceLimit");
    case Code::artifactFailure: return QStringLiteral("artifactFailure");
    }
    return QStringLiteral("trialFailure");
}

QString trialProgressName(divisi::TrialProgressPhase phase) {
    using Phase = divisi::TrialProgressPhase;
    switch (phase) {
    case Phase::validatingSelection: return QStringLiteral("validatingSelection");
    case Phase::loadingAudio: return QStringLiteral("loadingAudio");
    case Phase::runningFaust: return QStringLiteral("runningFaust");
    case Phase::verifyingStateRoundTrip: return QStringLiteral("verifyingStateRoundTrip");
    case Phase::rankingReference: return QStringLiteral("rankingReference");
    case Phase::complete: return QStringLiteral("complete");
    }
    return QStringLiteral("processing");
}

QJsonObject faustTrialReportJson(const divisi::FaustTrialReport& report) {
    QJsonArray parameters;
    for (const auto& parameter : report.parameters) {
        parameters.append(QJsonObject{
            {QStringLiteral("id"), qString(parameter.id)},
            {QStringLiteral("defaultValue"), parameter.defaultValue},
            {QStringLiteral("minimum"), parameter.minimum},
            {QStringLiteral("maximum"), parameter.maximum},
            {QStringLiteral("step"), parameter.step},
            {QStringLiteral("value"), parameter.value},
        });
    }
    const QByteArray presetBytes = QByteArray::fromStdString(
        divisi::serializeFaustLabPreset(report.preset));
    const QJsonDocument presetDocument = QJsonDocument::fromJson(presetBytes);
    QJsonObject preset;
    if (presetDocument.isObject()) preset = presetDocument.object();
    return QJsonObject{
        {QStringLiteral("branch"), qString(report.branch)},
        {QStringLiteral("expected_head"), qString(report.expectedHead)},
        {QStringLiteral("track_id"), qString(report.trackId)},
        {QStringLiteral("clip_id"), qString(report.clipId)},
        {QStringLiteral("source_sha256"), qString(report.sourceSha256)},
        {QStringLiteral("dependency_hash"), qString(report.dependencyHash)},
        {QStringLiteral("faust_version"), qString(report.faustVersion)},
        {QStringLiteral("cxx_version"), qString(report.cxxVersion)},
        {QStringLiteral("sample_rate"), static_cast<qint64>(report.sampleRate)},
        {QStringLiteral("frames"), QString::number(report.frames)},
        {QStringLiteral("state_round_trip_verified"), report.stateRoundTripVerified},
        {QStringLiteral("verified"), report.stateRoundTripVerified},
        {QStringLiteral("parameters"), parameters},
        {QStringLiteral("preset"), preset},
    };
}

QString referenceUncertaintyName(divisi::analysis::ReferenceUncertainty uncertainty) {
    using Uncertainty = divisi::analysis::ReferenceUncertainty;
    switch (uncertainty) {
    case Uncertainty::shortOverlap: return QStringLiteral("shortOverlap");
    case Uncertainty::lowSignal: return QStringLiteral("lowSignal");
    case Uncertainty::ambiguousAlignment: return QStringLiteral("ambiguousAlignment");
    case Uncertainty::possibleMixedMaterialInterference:
        return QStringLiteral("possibleMixedMaterialInterference");
    }
    return QStringLiteral("unknown");
}

QJsonObject referenceTrialReportJson(const divisi::ReferenceTrialReport& report) {
    QJsonArray ranked;
    for (const auto& candidate : report.search.rankedCandidates) {
        QJsonArray uncertainty;
        for (const auto item : candidate.uncertainty)
            uncertainty.append(referenceUncertaintyName(item));
        QJsonArray bands;
        for (const auto& band : candidate.timbreProposal.bands) {
            bands.append(QJsonObject{
                {QStringLiteral("center_hz"), band.centerHz},
                {QStringLiteral("q"), band.q},
                {QStringLiteral("gain_db"), band.gainDb},
                {QStringLiteral("reference_relative_power"), band.referenceRelativePower},
                {QStringLiteral("candidate_relative_power"), band.candidateRelativePower},
            });
        }
        QJsonObject alignment;
        if (candidate.alignment) {
            const auto& value = *candidate.alignment;
            alignment = QJsonObject{
                {QStringLiteral("reference_start_frame"), QString::number(value.referenceStartFrame)},
                {QStringLiteral("candidate_start_frame"), QString::number(value.candidateStartFrame)},
                {QStringLiteral("overlap_frames"), QString::number(value.overlapFrames)},
                {QStringLiteral("candidate_minus_reference_frames"),
                    QString::number(value.candidateMinusReferenceFrames)},
                {QStringLiteral("downbeat_anchored"), value.downbeatAnchored},
            };
        }
        const auto& components = candidate.components;
        ranked.append(QJsonObject{
            {QStringLiteral("candidate_id"), qString(candidate.candidateId)},
            {QStringLiteral("score"), candidate.score},
            {QStringLiteral("confidence"), candidate.confidence},
            {QStringLiteral("components"), QJsonObject{
                {QStringLiteral("frequency_envelope"), components.frequencyEnvelope},
                {QStringLiteral("temporal_brightness"), components.temporalBrightness},
                {QStringLiteral("pulse_shape"), components.pulseShape},
                {QStringLiteral("transients"), components.transients},
                {QStringLiteral("stereo_spread"), components.stereoSpread},
            }},
            {QStringLiteral("alignment"), alignment},
            {QStringLiteral("uncertainty"), uncertainty},
            {QStringLiteral("usable_for_timbre_proposal"),
                candidate.usableForTimbreProposal},
            {QStringLiteral("proposal_only"), candidate.timbreProposal.proposalOnly},
            {QStringLiteral("automatically_applied"),
                candidate.timbreProposal.automaticallyApplied},
            {QStringLiteral("bands"), bands},
        });
    }
    QJsonArray candidateIds;
    for (const std::string& id : report.candidateClipIds)
        candidateIds.append(qString(id));
    return QJsonObject{
        {QStringLiteral("branch"), qString(report.branch)},
        {QStringLiteral("expected_head"), qString(report.expectedHead)},
        {QStringLiteral("reference_clip_id"), qString(report.referenceClipId)},
        {QStringLiteral("candidate_clip_ids"), candidateIds},
        {QStringLiteral("algorithm_version"),
            static_cast<int>(report.search.algorithmVersion)},
        {QStringLiteral("sample_rate"),
            static_cast<qint64>(report.search.sampleRate)},
        {QStringLiteral("feature_hop_frames"),
            QString::number(report.search.featureHopFrames)},
        {QStringLiteral("ranked_candidates"), ranked},
    };
}

std::optional<std::uint64_t> referenceFrameOption(const QJsonValue& value) {
    if (!value.isDouble()) return std::nullopt;
    const double number = value.toDouble();
    constexpr double maxExactInteger = 9007199254740991.0;
    if (!std::isfinite(number) || number < 0.0 || std::trunc(number) != number ||
        number > maxExactInteger) return std::nullopt;
    return static_cast<std::uint64_t>(number);
}

std::optional<std::int64_t> referenceAdjustmentOption(const QJsonValue& value) {
    if (!value.isDouble()) return std::nullopt;
    const double number = value.toDouble();
    constexpr double maxExactInteger = 9007199254740991.0;
    if (!std::isfinite(number) || std::trunc(number) != number ||
        number < -maxExactInteger || number > maxExactInteger) return std::nullopt;
    return static_cast<std::int64_t>(number);
}

std::optional<divisi::analysis::BeatRange> referenceBeatRangeOption(
    const QJsonValue& value) {
    if (!value.isObject()) return std::nullopt;
    const QJsonObject object = value.toObject();
    static const QSet<QString> allowedFields{
        QStringLiteral("first_beat"),
        QStringLiteral("end_beat"),
        QStringLiteral("frames_per_beat"),
    };
    for (auto it = object.begin(); it != object.end(); ++it)
        if (!allowedFields.contains(it.key())) return std::nullopt;
    const QJsonValue first = object.value(QStringLiteral("first_beat"));
    const QJsonValue end = object.value(QStringLiteral("end_beat"));
    const QJsonValue framesPerBeat = object.value(QStringLiteral("frames_per_beat"));
    if (!first.isDouble() || !end.isDouble() || !framesPerBeat.isDouble())
        return std::nullopt;
    const double firstBeat = first.toDouble();
    const double endBeat = end.toDouble();
    const double frames = framesPerBeat.toDouble();
    if (!std::isfinite(firstBeat) || !std::isfinite(endBeat) ||
        !std::isfinite(frames) || firstBeat < 0.0 || endBeat <= firstBeat ||
        frames <= 0.0) return std::nullopt;
    return divisi::analysis::BeatRange{firstBeat, endBeat, frames};
}

QString applyReferenceAlignmentOptions(
    const QJsonObject& options, const QStringList& candidateClipIds,
    divisi::ReferenceTrialRequest& request) {
    static const QSet<QString> allowedFields{
        QStringLiteral("reference_first_downbeat_frame"),
        QStringLiteral("reference_beat_range"),
        QStringLiteral("candidate_alignments"),
    };
    for (auto it = options.begin(); it != options.end(); ++it)
        if (!allowedFields.contains(it.key()))
            return QStringLiteral("参考对齐请求包含未知字段：%1").arg(it.key());

    if (options.contains(QStringLiteral("reference_first_downbeat_frame"))) {
        const auto frame = referenceFrameOption(
            options.value(QStringLiteral("reference_first_downbeat_frame")));
        if (!frame)
            return QStringLiteral("参考强拍帧必须是非负且精确的整数。");
        request.referenceFirstDownbeatFrame = frame;
    }
    if (options.contains(QStringLiteral("reference_beat_range"))) {
        const auto range = referenceBeatRangeOption(
            options.value(QStringLiteral("reference_beat_range")));
        if (!range)
            return QStringLiteral("参考拍范围必须包含有效的 first_beat、end_beat 与 frames_per_beat。");
        request.referenceBeatRange = *range;
    }

    const QJsonValue candidateValue = options.value(QStringLiteral("candidate_alignments"));
    if (!candidateValue.isUndefined() && !candidateValue.isObject())
        return QStringLiteral("候选对齐必须是按候选片段 ID 索引的对象。");
    const QJsonObject candidates = candidateValue.toObject();
    QSet<QString> selected;
    for (const QString& id : candidateClipIds) selected.insert(id);
    for (auto it = candidates.begin(); it != candidates.end(); ++it) {
        if (!selected.contains(it.key()))
            return QStringLiteral("候选对齐包含未选择的片段：%1").arg(it.key());
        if (!it.value().isObject())
            return QStringLiteral("候选 %1 的对齐参数必须是对象。").arg(it.key());
        const QJsonObject candidateOptions = it.value().toObject();
        static const QSet<QString> candidateFields{
            QStringLiteral("first_downbeat_frame"),
            QStringLiteral("beat_range"),
            QStringLiteral("alignment_adjustment_frames"),
        };
        for (auto field = candidateOptions.begin(); field != candidateOptions.end(); ++field)
            if (!candidateFields.contains(field.key()))
                return QStringLiteral("候选 %1 的对齐参数包含未知字段：%2")
                    .arg(it.key(), field.key());

        divisi::ReferenceClipAlignment alignment;
        bool hasOption = false;
        if (candidateOptions.contains(QStringLiteral("first_downbeat_frame"))) {
            const auto frame = referenceFrameOption(
                candidateOptions.value(QStringLiteral("first_downbeat_frame")));
            if (!frame)
                return QStringLiteral("候选 %1 的强拍帧必须是非负且精确的整数。").arg(it.key());
            alignment.firstDownbeatFrame = frame;
            hasOption = true;
        }
        if (candidateOptions.contains(QStringLiteral("beat_range"))) {
            const auto range = referenceBeatRangeOption(
                candidateOptions.value(QStringLiteral("beat_range")));
            if (!range)
                return QStringLiteral("候选 %1 的拍范围字段无效。").arg(it.key());
            alignment.beatRange = *range;
            hasOption = true;
        }
        if (candidateOptions.contains(QStringLiteral("alignment_adjustment_frames"))) {
            const auto adjustment = referenceAdjustmentOption(
                candidateOptions.value(QStringLiteral("alignment_adjustment_frames")));
            if (!adjustment)
                return QStringLiteral("候选 %1 的手动帧偏移必须是精确整数。").arg(it.key());
            alignment.alignmentAdjustmentFrames = adjustment;
            hasOption = true;
        }
        if (!hasOption)
            return QStringLiteral("候选 %1 的对齐参数为空。").arg(it.key());
        request.candidateAlignments.emplace(it.key().toStdString(), alignment);
    }
    return {};
}
} // namespace

namespace {
void cleanupProjectClient(divisi::Session& session,
                          const std::pair<QString, bool>& cleanup) {
    const QByteArray utf8 = cleanup.first.toUtf8();
    const std::string_view clientId(
        utf8.constData(), static_cast<std::size_t>(utf8.size()));
    if (cleanup.second) (void)session.revokeClient(clientId);
    else (void)session.discardClient(clientId);
}
} // namespace

struct StudioController::ReplacementHandshake {
    enum class State : std::uint8_t { pending, running, completed, cancelled, failed };

    bool begin() {
        std::lock_guard lock(mutex);
        if (state != State::pending) return false;
        state = State::running;
        return true;
    }
    void complete(std::vector<std::pair<QString, bool>> clients) {
        {
            std::lock_guard lock(mutex);
            if (state != State::running) return;
            result = std::move(clients);
            state = State::completed;
        }
        condition.notify_all();
    }
    void fail(std::exception_ptr exception) {
        {
            std::lock_guard lock(mutex);
            if (state != State::running) return;
            error = std::move(exception);
            state = State::failed;
        }
        condition.notify_all();
    }
    void cancel() {
        {
            std::lock_guard lock(mutex);
            if (state != State::pending) return;
            state = State::cancelled;
        }
        condition.notify_all();
    }
    std::optional<std::vector<std::pair<QString, bool>>> wait() {
        std::unique_lock lock(mutex);
        condition.wait(lock, [this] {
            return state == State::completed || state == State::cancelled ||
                   state == State::failed;
        });
        if (state == State::failed) std::rethrow_exception(error);
        if (state == State::cancelled) return std::nullopt;
        return std::move(result);
    }

private:
    std::mutex mutex;
    std::condition_variable condition;
    State state{State::pending};
    std::vector<std::pair<QString, bool>> result;
    std::exception_ptr error;
};

struct StudioController::State {
    quint64 projectEpoch{1};
    QString projectName;
    QString projectPath;
    QString statusText;
    QString errorText;
    QString branchName;
    QString revisionId;
    QJsonObject project;
    QJsonObject externalRecoveryStatus;
    bool readOnlyRecovery{};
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
    QJsonArray midiTakes;
    QJsonObject audioRecording;
    QJsonObject trackFreeze;
    QJsonObject liveGraphStatus;
    QJsonObject audioBake;
    QJsonArray assetStatuses;
    QJsonArray midiInputDevices;
    QString midiInputDeviceId;
    QString midiInputDeviceName;
    QString midiInputError;
    QJsonArray audioOutputDevices;
    QString audioOutputDeviceId;
    QString audioOutputError;
    QString armedMidiTrackId;
    bool midiMonitorEnabled{};
    bool metronomeEnabled{};
};

struct StudioController::WaveformCache {
    struct Entry {
        QJsonArray peaks;
        qint64 firstFrame{};
        qint64 frameCount{};
        int sourceSampleRate{};
        qint64 sourceFrameCount{};
    };
    std::mutex mutex;
    std::map<std::string, Entry, std::less<>> entries;
};

struct StudioController::Worker {
    struct ActiveTake {
        std::uint64_t numericId{};
        std::string takeId;
        std::string projectId;
        std::string branch;
        QString repositoryRoot;
        std::string expectedHead;
        std::string trackId;
        divisi::MidiTakeStart start;
        std::unique_ptr<divisi::MidiTakeRecorder> recorder;
        std::uint64_t pendingDroppedEvents{};
        std::uint64_t droppedEvents{};
        std::set<std::uint32_t> sourceSlots;
        std::uint64_t observedNoteOns{};
        std::uint64_t observedControlCount{};
        std::optional<double> startQuarterNotes;
        bool awaitingTransportStart{};
        bool startedTransportForTake{};
        std::chrono::steady_clock::time_point startDeadline{};
        bool stopRequested{};
        bool partial{};
        bool interrupted{};
        bool sourceTerminated{};
        bool droppedEventsExact{true};
        std::uint64_t lossStartFrame{};
        std::uint64_t lossEndFrame{};
        std::uint64_t lossFirstSequence{};
        std::uint64_t lossLastSequence{};
        QString lossReason;
        QString terminationReason;
        QString error;
    };
    struct RetainedTakePlan {
        divisi::TakePlan plan;
        QString repositoryRoot;
        QString status;
        QString lastError;
        std::set<std::uint32_t> sourceSlots;
        bool partialAccepted{};
        bool partial{};
        bool interrupted{};
        bool sourceTerminated{};
        bool droppedEventsExact{true};
        std::uint64_t droppedEvents{};
        std::uint64_t lossStartFrame{};
        std::uint64_t lossEndFrame{};
        std::uint64_t lossFirstSequence{};
        std::uint64_t lossLastSequence{};
        QString lossReason;
        QString terminationReason;
        bool submissionAttempted{};
        std::uint32_t attempts{};
    };
    struct TakeCaptureSummary {
        bool partial{};
        bool interrupted{};
        bool sourceTerminated{};
        bool droppedEventsExact{true};
        std::uint64_t droppedEvents{};
        std::uint64_t lossStartFrame{};
        std::uint64_t lossEndFrame{};
        std::uint64_t lossFirstSequence{};
        std::uint64_t lossLastSequence{};
        QString lossReason;
        QString terminationReason;
    };
    struct ReviewArtifact {
        QString mimeType;
        QString sha256;
        std::uint64_t byteCount{};
        int width{};
        int height{};
    };
    struct ReviewJob {
        QString requestId;
        QString method;
        QString providerJobId;
        QString observationId;
        QString groupId;
        QString branch;
        QString revision;
        QString projectRoot;
        std::uint64_t epoch{};
        QJsonObject frozenRequest;
        QJsonObject result;
        std::map<std::string, ReviewArtifact, std::less<>> artifacts;
        std::chrono::steady_clock::time_point deadline{};
        std::chrono::steady_clock::time_point nextPoll{};
        std::chrono::steady_clock::time_point artifactExpiry{};
        double lastProgress{-1.0};
        bool completed{};
    };
    struct TapJob {
        QString requestId;
        QString tapId;
        QString branch;
        QString revision;
        QString sourceId;
        QString projectRoot;
        std::uint64_t epoch{};
        std::uint64_t offset{};
        std::uint64_t sampleCount{};
        std::uint64_t reservoirState{0x9e3779b97f4a7c15ULL};
        std::vector<QJsonObject> samplePreview;
        QJsonObject lastPage;
        Json startParams{Json::object()};
        std::uint32_t durationMs{};
        std::chrono::steady_clock::time_point deadline{};
        std::chrono::steady_clock::time_point nextPoll{};
        std::chrono::steady_clock::time_point preparationDeadline{};
        std::uint32_t cancelPollFailures{};
        bool captureClockStarted{};
        QString cancelError;
        bool cancelRequested{};
        bool cancelSent{};
        bool cancelAccepted{};
        bool cancelledByUser{};
        bool suppressDelivery{};
    };
    struct TrialJob {
        enum class Kind : std::uint8_t { faust, reference };
        QString id;
        Kind kind{Kind::faust};
        quint64 epoch{};
        QString projectId;
        QString branch;
        QString expectedHead;
        QString trackId;
        QString clipId;
        bool preparationComplete{};
        std::stop_source stop;
        std::optional<divisi::PreparedFaustTrial> preparedFaust;
        std::optional<divisi::PreparedReferenceTrial> preparedReference;
    };

    struct AudibleMember {
        QString branch;
        QString revision;
        QString baseRevision;
        QString transactionId;
        bool preview{};
    };
    struct AuditionLease {
        QString groupId;
        QString providerJobId;
        QString projectRoot;
        QString kind;
        std::uint64_t epoch{};
        std::shared_ptr<const divisi::AuditionGroup> group;
        std::vector<AudibleMember> members;
        std::uint64_t stopFenceSequence{};
        std::uint64_t startFenceSequence{};
        bool stopRequested{};
    };
    struct ImageCacheEntry {
        QImage image;
        QString projectRoot;
        std::chrono::steady_clock::time_point expires{};
        std::size_t bytes{};
    };
    QJsonArray assetStatuses;
    StudioController* owner{};
    QObject* context{};
    LaunchOptions options;
    std::unique_ptr<divisi::Session> session;
    std::unique_ptr<divisi::LiveRuntime> live;
    std::unique_ptr<AudioWorkspace> audioWorkspace;
    std::unique_ptr<TrackFreezeWorkspace> freezeWorkspace;
    bool freezeWorkspaceAttached{};
    std::string audioSessionIdentity;
    bool audioWorkspaceAttached{};
    bool audioWorkspaceTransition{};
    std::shared_ptr<divisi::IndependentObservationProvider> observations;
    std::unique_ptr<divisi::MidiInput> midiInput;
    QString midiInputError;
    QJsonArray midiInputDevices;
    QString midiInputDeviceId;
    QString midiInputDeviceName;
    std::uint32_t midiInputSourceSlot{};
    QJsonArray audioOutputDevices;
    QString audioOutputDeviceId;
    QString audioOutputError;
    QString armedMidiTrackId;
    QString armedMidiRepositoryRoot;
    bool midiMonitorEnabled{};
    bool metronomeEnabled{};
    std::optional<ActiveTake> activeTake;
    std::map<QString, std::shared_ptr<TrialJob>> trialJobs;
    std::function<bool(divisi::LiveRuntime&)> deferredTransportAction;
    QString deferredTransportLabel;
    std::map<std::string, RetainedTakePlan, std::less<>> retainedTakePlans;
    std::uint64_t nextTakeId{1};
    bool audioAvailable{};
    bool deferredLiveActivationPending{};
    QString deferredLiveActivationError;
    divisi::LiveStats previousLiveStats{};
    bool havePreviousLiveStats{};
    divisi::LiveStats pressurePreviousLiveStats{};
    bool havePressurePreviousLiveStats{};
    std::uint64_t lastEngineFaultNoticeSequence{};
    QString engineFaultNotice;
    std::chrono::steady_clock::time_point engineFaultNoticeUntil{};
    divisi::ClientContext client{divisi::ClientContext::trustedStudio()};
    divisi::SubscriptionId subscription{};
    std::uint64_t rpcId{1};
    QString lastError;
    QJsonObject cachedProject;
    QJsonObject cachedExternalRecoveryStatus;
    bool cachedReadOnlyRecovery{};
    QJsonArray cachedHistory;
    QJsonArray cachedBranches;
    QString cachedBranch;
    QString cachedRevision;
    bool cachedCanUndo{};
    QJsonArray cachedClockTempoMap;
    QJsonArray cachedClockMeterMap;
    QJsonArray cachedAutomationSource;
    std::uint32_t cachedClockRate{};
    QJsonValue cachedClockProjectRate;
    bool clockCacheInitialized{};
    std::optional<divisi::TimelineClock> cachedClock;
    ScheduledAutomation scheduledAutomation;
    bool cachedCanRedo{};
    QString editScope{QStringLiteral("shared")};
    QString gestureKind;
    QJsonObject gestureTarget;
    QJsonObject gestureInitial;
    QJsonObject gestureValues;
    std::string timelineGestureLeaseToken;
    QString timelineGestureLeaseBranch;
    QString timelineGestureLeaseHead;
    std::uint64_t timelineGestureProjectEpoch{};
    std::uint64_t nextTrackFaderGestureGeneration{1};
    std::optional<divisi::LiveTrackFaderGesture> liveTrackFaderGesture;
    std::string parameterGestureToken;
    divisi::ParameterAddress parameterGestureAddress;
    bool parameterGestureActive{};
    QString parameterGestureTrackName;
    QString parameterGestureDisplayName;
    QString parameterGestureUnit;
    double parameterGestureValue{};
    bool parameterGestureAutomationWriting{};
    QString parameterGestureAutomationLaneId;
    QByteArray parameterGestureTimeMap;
    std::uint32_t parameterGestureSampleRate{};
    QString parameterGestureBranch;
    std::uint64_t parameterGestureProjectEpoch{};
    std::uint64_t parameterGestureLoopPass{};
    std::uint64_t parameterGestureTransportGeneration{};
    bool automationWriteArmed{};
    QString automationWriteTarget;
    bool demoTransportRequestSent{};
    bool demoSeekReissued{};
    bool demoSelectionPending{};
    bool demoTransportPending{};
    double loopSelectionStartQuarterNotes{};
    double loopSelectionEndQuarterNotes{16.0};
    std::uint64_t projectEpoch{1};
    QJsonObject stagedMergeState;
    QJsonObject stagedMergePreviewData;
    QString stagedMergeTransactionId;
    QString stagedMergeError;
    QString stagedMergeBranch;
    QString stagedMergeBaseRevision;
    QString stagedMergeExpectedHead;
    bool stagedMergeBusy{};
    std::map<std::string, ReviewJob, std::less<>> reviewJobs;
    std::map<std::string, TapJob, std::less<>> tapJobs;
    std::optional<AuditionLease> auditionLease;
    std::map<std::string, ImageCacheEntry, std::less<>> reviewImageCache;
    std::size_t reviewImageCacheBytes{};
    bool realtimePressure{};
    double callbackLoadFraction{};
    bool visualRefreshBackoff{};
    int pressureHighTicks{};
    int pressureLowTicks{};
    int pressureHoldTicks{};
    std::chrono::steady_clock::time_point lastVisualPublish{};

    void postState(State state) {
        auto* target = owner;
        QMetaObject::invokeMethod(target, [target, state = std::move(state)]() mutable {
            target->applyState(std::move(state));
        }, Qt::QueuedConnection);
    }
    void postStateFailure(const QString& message) {
        if (!owner) return;
        const QPointer<StudioController> guard(owner);
        const std::uint64_t epoch = projectEpoch;
        QMetaObject::invokeMethod(owner, [guard, epoch, message] {
            if (!guard || guard->projectEpoch() != epoch) return;
            if (guard->errorText_ != message) {
                guard->errorText_ = message;
                emit guard->errorChanged();
            }
            const QString status = QStringLiteral("读取工程状态失败");
            if (guard->statusText_ != status) {
                guard->statusText_ = status;
                emit guard->statusChanged();
            }
        }, Qt::QueuedConnection);
    }


    void postResult(bool ok, QString error, QString requestId = {}) {
        auto* target = owner;
        QMetaObject::invokeMethod(target,
            [target, ok, error = std::move(error), requestId = std::move(requestId)] {
            emit target->operationFinished(ok, error);
            if (!requestId.isEmpty()) emit target->operationFinishedFor(requestId, ok, error);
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

    void postWaveformPeaksReady(const QString& sourceId, const QString& requestId,
                                const StudioController::WaveformCache::Entry& entry,
                                const QString& root, const QString& branch,
                                const QString& revision) {
        auto* target = owner;
        if (!target) return;
        const QPointer<StudioController> guard(target);
        QMetaObject::invokeMethod(target, [guard, sourceId, requestId, entry, root, branch, revision] {
            if (!guard) return;
            if ((!root.isEmpty() && guard->projectPath() != root) ||
                (!branch.isEmpty() && guard->branchName() != branch) ||
                (!revision.isEmpty() && guard->revisionId() != revision))
                return;
            emit guard->waveformPeaksReady(sourceId, requestId, entry.peaks,
                entry.firstFrame, entry.frameCount, entry.sourceSampleRate, entry.sourceFrameCount);
        }, Qt::QueuedConnection);
    }

    void postWaveformPeaksFailed(const QString& sourceId, const QString& requestId,
                                 const QString& error, const QString& root,
                                 const QString& branch, const QString& revision) {
        auto* target = owner;
        if (!target) return;
        const QPointer<StudioController> guard(target);
        QMetaObject::invokeMethod(target, [guard, sourceId, requestId, error, root, branch, revision] {
            if (!guard) return;
            if ((!root.isEmpty() && guard->projectPath() != root) ||
                (!branch.isEmpty() && guard->branchName() != branch) ||
                (!revision.isEmpty() && guard->revisionId() != revision))
                return;
            emit guard->waveformPeaksFailed(sourceId, requestId, error);
        }, Qt::QueuedConnection);
    }

    void fail(const QString& message, const QString& method = {}, const QString& requestId = {}) {
        lastError = message;
        if (!method.isEmpty()) postServiceError(method, message);
        postResult(false, message, requestId);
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
    QString safeReviewError(const Json& response, const QString& fallback) const {
        if (response.is_object() && response.contains("error") && response["error"].is_object()) {
            const Json& error = response["error"];
            const Json data = error.contains("data") && error["data"].is_object()
                ? error["data"] : Json::object();
            const std::string code = data.value("code", std::string{});
            if (code == "STALE_REVISION")
                return QStringLiteral("工程版本已变化，请重新选择版本与时间范围");
            if (code == "PERMISSION_DENIED" || code == "FORBIDDEN")
                return QStringLiteral("当前宿主授权不允许此操作");
            if (code == "NOT_FOUND") return QStringLiteral("观察结果已过期或不可用");
            if (code == "CAPABILITY_MISSING")
                return QStringLiteral("当前宿主没有安装此观察能力");
            if (code == "CONFLICT")
                return QStringLiteral("合并提案存在冲突或依赖不一致，请调整明确选择");
            if (code == "NO_CHANGES")
                return QStringLiteral("选择的来源没有可合并的变化");
            if (code == "HUMAN_OVERRIDE")
                return QStringLiteral("手动参数编辑与该合并提案冲突");
            const QString message = QString::fromStdString(error.value("message", std::string{}));
            if (!message.isEmpty() && !message.contains(QLatin1Char('/')) &&
                !message.contains(QStringLiteral("file:"), Qt::CaseInsensitive))
                return message.left(512);
        }
        return fallback;
    }

    void postReviewProgress(const QString& method, const QString& requestId,
                            std::uint64_t epoch, double progress, const QString& status) {
        if (!owner || owner->shuttingDown_.load(std::memory_order_acquire)) return;
        const QPointer<StudioController> guard(owner);
        QMetaObject::invokeMethod(owner, [guard, method, requestId, epoch, progress, status] {
            if (!guard || !guard->review_) return;
            if (method == QStringLiteral("analyze"))
                guard->review_->deliverAnalysisProgress(requestId, epoch, progress, status);
            else
                guard->review_->deliverComparisonProgress(requestId, epoch, progress, status);
        }, Qt::QueuedConnection);
    }

    void postReviewResult(const QString& method, const QString& requestId,
                          std::uint64_t epoch, const QJsonObject& result) {
        if (!owner || owner->shuttingDown_.load(std::memory_order_acquire)) return;
        const QPointer<StudioController> guard(owner);
        QMetaObject::invokeMethod(owner, [guard, method, requestId, epoch, result] {
            if (!guard || !guard->review_) return;
            if (method == QStringLiteral("analyze"))
                guard->review_->deliverAnalysisResult(requestId, epoch, result);
            else
                guard->review_->deliverComparisonResult(requestId, epoch, result);
        }, Qt::QueuedConnection);
    }

    void postReviewError(const QString& method, const QString& requestId,
                         std::uint64_t epoch, const QString& error) {
        if (!owner || owner->shuttingDown_.load(std::memory_order_acquire)) return;
        const QPointer<StudioController> guard(owner);
        QMetaObject::invokeMethod(owner, [guard, method, requestId, epoch, error] {
            if (!guard || !guard->review_) return;
            if (method == QStringLiteral("analyze"))
                guard->review_->deliverAnalysisError(requestId, epoch, error);
            else
                guard->review_->deliverComparisonError(requestId, epoch, error);
        }, Qt::QueuedConnection);
    }

    void postReviewCancelled(const QString& method, const QString& requestId,
                             std::uint64_t epoch) {
        if (!owner || owner->shuttingDown_.load(std::memory_order_acquire)) return;
        const QPointer<StudioController> guard(owner);
        QMetaObject::invokeMethod(owner, [guard, method, requestId, epoch] {
            if (!guard || !guard->review_) return;
            if (method == QStringLiteral("analyze"))
                guard->review_->deliverAnalysisCancelled(requestId, epoch);
            else
                guard->review_->deliverComparisonCancelled(requestId, epoch);
        }, Qt::QueuedConnection);
    }

    void postTapProgress(const QString& requestId, std::uint64_t epoch,
                         double progress, const QString& status) {
        if (!owner || owner->shuttingDown_.load(std::memory_order_acquire)) return;
        const QPointer<StudioController> guard(owner);
        QMetaObject::invokeMethod(owner, [guard, requestId, epoch, progress, status] {
            if (guard && guard->review_)
                guard->review_->deliverTapProgress(requestId, epoch, progress, status);
        }, Qt::QueuedConnection);
    }

    void postTapResult(const QString& requestId, std::uint64_t epoch,
                       const QJsonObject& result) {
        if (!owner || owner->shuttingDown_.load(std::memory_order_acquire)) return;
        const QPointer<StudioController> guard(owner);
        QMetaObject::invokeMethod(owner, [guard, requestId, epoch, result] {
            if (guard && guard->review_)
                guard->review_->deliverTapResult(requestId, epoch, result);
        }, Qt::QueuedConnection);
    }

    void postTapError(const QString& requestId, std::uint64_t epoch, const QString& error) {
        if (!owner || owner->shuttingDown_.load(std::memory_order_acquire)) return;
        const QPointer<StudioController> guard(owner);
        QMetaObject::invokeMethod(owner, [guard, requestId, epoch, error] {
            if (guard && guard->review_)
                guard->review_->deliverTapError(requestId, epoch, error);
        }, Qt::QueuedConnection);
    }

    void postTapCancelled(const QString& requestId, std::uint64_t epoch) {
        if (!owner || owner->shuttingDown_.load(std::memory_order_acquire)) return;
        const QPointer<StudioController> guard(owner);
        QMetaObject::invokeMethod(owner, [guard, requestId, epoch] {
            if (guard && guard->review_)
                guard->review_->deliverTapCancelled(requestId, epoch);
        }, Qt::QueuedConnection);
    }

    void postMonitorReport(const QString& groupId, std::uint64_t epoch,
                           const QJsonObject& report) {
        if (!owner || owner->shuttingDown_.load(std::memory_order_acquire)) return;
        const QPointer<StudioController> guard(owner);
        QMetaObject::invokeMethod(owner, [guard, groupId, epoch, report] {
            if (guard && guard->review_)
                guard->review_->deliverMonitorReport(groupId, epoch, report);
        }, Qt::QueuedConnection);
    }
    void postMonitorPending(const QString& groupId, std::uint64_t epoch,
                            const QString& kind) {
        if (!owner || owner->shuttingDown_.load(std::memory_order_acquire)) return;
        const QPointer<StudioController> guard(owner);
        QMetaObject::invokeMethod(owner, [guard, groupId, epoch, kind] {
            if (guard && guard->review_)
                guard->review_->deliverMonitorPending(groupId, epoch, kind);
        }, Qt::QueuedConnection);
    }
    void postMonitorTerminalUnavailable(const QString& groupId, std::uint64_t epoch,
                                        const QString& reason) {
        postMonitorReport(groupId, epoch, QJsonObject{
            {QStringLiteral("terminal"), true},
            {QStringLiteral("terminationReason"), reason},
            {QStringLiteral("requested"), false},
            {QStringLiteral("audible"), false},
        });
    }

    void postMonitorError(const QString& groupId, std::uint64_t epoch, const QString& error) {
        if (!owner || owner->shuttingDown_.load(std::memory_order_acquire)) return;
        const QPointer<StudioController> guard(owner);
        QMetaObject::invokeMethod(owner, [guard, groupId, epoch, error] {
            if (guard && guard->review_)
                guard->review_->deliverMonitorError(groupId, epoch, error);
        }, Qt::QueuedConnection);
    }

    void postAudibleIdentity(const QString& branch, const QString& revision,
                             std::uint64_t epoch) {
        if (!owner || owner->shuttingDown_.load(std::memory_order_acquire)) return;
        const QPointer<StudioController> guard(owner);
        QMetaObject::invokeMethod(owner, [guard, branch, revision, epoch] {
            if (guard && guard->review_)
                guard->review_->deliverAudibleIdentity(branch, revision, epoch);
        }, Qt::QueuedConnection);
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

    [[nodiscard]] QJsonObject externalRecoveryStatusFor(
        const divisi::Project& snapshot) const {
        const divisi::ExternalDependencyInspection inspection =
            divisi::inspectExternalDependencies(snapshot);
        QJsonArray devices;
        for (const divisi::ExternalDeviceImpact& impact : inspection.devices) {
            QJsonArray tracks;
            for (const std::string& id : impact.trackIds)
                tracks.append(qString(id));
            QJsonArray bindingTracks;
            for (const std::string& id : impact.currentFreezeBindingTrackIds)
                bindingTracks.append(qString(id));
            QJsonArray frozenTracks;
            for (const std::string& id : impact.currentFrozenTrackIds)
                frozenTracks.append(qString(id));
            QJsonObject item{
                {QStringLiteral("device_id"), qString(impact.deviceId)},
                {QStringLiteral("track_ids"), tracks},
                {QStringLiteral("current_freeze_binding_track_ids"), bindingTracks},
                {QStringLiteral("current_frozen_track_ids"), frozenTracks},
                {QStringLiteral("unresolved"), impact.unresolved},
            };
            if (const divisi::Device* device = divisi::findDevice(snapshot, impact.deviceId);
                device && device->external) {
                const QJsonObject binding =
                    toQJsonObject(divisi::externalBindingToJson(*device->external));
                item.insert(QStringLiteral("format"), binding.value(QStringLiteral("format")));
                item.insert(QStringLiteral("class_id"), binding.value(QStringLiteral("class_id")));
                item.insert(QStringLiteral("version"), binding.value(QStringLiteral("version")));
                item.insert(QStringLiteral("state_hash"), binding.value(QStringLiteral("state_hash")));
                item.insert(QStringLiteral("fallback_policy"), binding.value(QStringLiteral("fallback_policy")));
            }
            devices.append(item);
        }
        QJsonArray tracks;
        for (const divisi::ExternalTrackImpact& impact : inspection.tracks) {
            QJsonArray deviceIds;
            for (const std::string& id : impact.externalDeviceIds)
                deviceIds.append(qString(id));
            tracks.append(QJsonObject{
                {QStringLiteral("track_id"), qString(impact.trackId)},
                {QStringLiteral("external_device_ids"), deviceIds},
                {QStringLiteral("freeze_binding_current"), impact.freezeBindingCurrent},
                {QStringLiteral("current_freeze_eligible"), impact.currentFreezeEligible},
                {QStringLiteral("freeze_reason"), qString(impact.freezeReason)},
            });
        }
        const bool unresolved = inspection.hasUnresolvedDevices();
        return {
            {QStringLiteral("available"), true},
            {QStringLiteral("read_only"), unresolved},
            {QStringLiteral("has_unresolved_external_devices"), unresolved},
            {QStringLiteral("devices"), devices},
            {QStringLiteral("tracks"), tracks},
        };
    }

    const divisi::TimelineClock* clockForProject(const QJsonObject& project,
                                                  std::uint32_t rate) {
        const QJsonArray tempo = project.value(QStringLiteral("tempo_map")).toArray();
        const QJsonArray meter = project.value(QStringLiteral("time_signature_map")).toArray();
        const QJsonArray automation = project.value(QStringLiteral("automation")).toArray();
        const QJsonValue projectRate = project.value(QStringLiteral("sample_rate"));
        if (!clockCacheInitialized || cachedClockTempoMap != tempo ||
            cachedClockMeterMap != meter || cachedAutomationSource != automation ||
            cachedClockProjectRate != projectRate || cachedClockRate != rate) {
            cachedClockTempoMap = tempo;
            cachedClockMeterMap = meter;
            cachedAutomationSource = automation;
            cachedClockProjectRate = projectRate;
            cachedClockRate = rate;
            clockCacheInitialized = true;
            cachedClock = clockFromJson(project, rate);
            scheduledAutomation = cachedClock ? compileAutomation(project, *cachedClock)
                                              : ScheduledAutomation{};
        }
        return cachedClock ? &*cachedClock : nullptr;
    }

    struct TrialTaskResult {
        std::optional<divisi::PreparedFaustTrial> faust;
        std::optional<divisi::PreparedReferenceTrial> reference;
        std::optional<divisi::TrialLabError> error;
    };

    void postTrialFailure(const QString& jobId, const QString& code,
                          const QString& message) const {
        if (!owner) return;
        const QPointer<StudioController> guard(owner);
        QMetaObject::invokeMethod(owner, [guard, jobId, code, message] {
            if (guard && guard->trialWorkspace_)
                guard->trialWorkspace_->reportFailure(jobId, code, message);
        }, Qt::QueuedConnection);
    }

    void postTrialProgress(const QString& jobId,
                           const divisi::TrialProgress& value) const {
        if (!owner) return;
        const QString phase = trialProgressName(value.phase);
        const QPointer<StudioController> guard(owner);
        QMetaObject::invokeMethod(owner, [guard, jobId, phase,
                                          done = static_cast<quint64>(value.completed),
                                          total = static_cast<quint64>(value.total)] {
            if (guard && guard->trialWorkspace_)
                guard->trialWorkspace_->reportProgress(jobId, phase, done, total);
        }, Qt::QueuedConnection);
    }

    [[nodiscard]] QString trialContextError(quint64 epoch, const QString& projectId,
                                            const QString& branch, const QString& head,
                                            bool mutation) const {
        if (!session) return QStringLiteral("没有打开的工程");
        if (epoch != projectEpoch || (owner && epoch != owner->projectEpoch()))
            return QStringLiteral("工程已切换；拒绝使用过期的试验请求");
        const divisi::SessionState current = session->state(client);
        if (projectId != qString(current.projectId))
            return QStringLiteral("工程身份已变化；请重新选择片段");
        if (branch != qString(current.activeBranch))
            return QStringLiteral("当前工作分支已变化；请切回该分支后重新准备");
        if (head != qString(current.headRevision))
            return QStringLiteral("当前分支 HEAD 已变化；请基于新版本重新准备");
        if (mutation && owner && owner->reviewBlind_.load(std::memory_order_acquire))
            return QStringLiteral("盲听状态下不允许运行、打印或应用试验结果");
        if (mutation && cachedReadOnlyRecovery)
            return QStringLiteral("只读恢复状态下不允许运行、打印或应用试验结果");
        if (mutation && branch == QStringLiteral("main"))
            return QStringLiteral("主分支受保护；此操作只能在试验分支进行");
        return {};
    }

    void cancelTrialJob(const QString& jobId) {
        const auto found = trialJobs.find(jobId);
        if (found == trialJobs.end()) return;
        found->second->stop.request_stop();
        trialJobs.erase(found); // drops any verified artifact unless a running worker still owns it
    }

    void cancelAllTrialJobs() {
        for (auto& [id, job] : trialJobs) {
            Q_UNUSED(id);
            if (job) job->stop.request_stop();
        }
        trialJobs.clear();
    }

    void startFaustTrial(const QString& jobId, quint64 epoch,
                         const QString& projectId, const QString& branch,
                         const QString& expectedHead, const QString& trackId,
                         const QString& clipId, const QString& source,
                         const QJsonObject& preset, bool explicitlyAuthorized) {
        cancelAllTrialJobs();
        const QString contextError = trialContextError(epoch, projectId, branch, expectedHead, true);
        if (!contextError.isEmpty()) {
            postTrialFailure(jobId, branch == QStringLiteral("main")
                ? QStringLiteral("notAuthorized") : QStringLiteral("staleSnapshot"), contextError);
            return;
        }
        if (!explicitlyAuthorized) {
            postTrialFailure(jobId, QStringLiteral("notAuthorized"),
                             QStringLiteral("运行 Faust 必须明确勾选本次隔离测试授权"));
            return;
        }
        if (trackId.isEmpty() || clipId.isEmpty() || source.isEmpty()) {
            postTrialFailure(jobId, QStringLiteral("invalidRequest"),
                             QStringLiteral("轨道、音频片段和 Faust 源码不能为空"));
            return;
        }

        try {
            const auto state = session->state(client);
            divisi::Project snapshot = session->snapshot(client, branch.toStdString(),
                                                          expectedHead.toStdString());
            if (qString(snapshot.id) != projectId || qString(snapshot.revisionId) != expectedHead ||
                qString(state.activeBranch) != branch || qString(state.headRevision) != expectedHead) {
                postTrialFailure(jobId, QStringLiteral("staleSnapshot"),
                    QStringLiteral("快照与当前分支 HEAD 不一致；请重新选择并测试"));
                return;
            }
            const std::filesystem::path root = session->projectRoot();
            divisi::FaustTrialRequest request;
            request.branch = branch.toStdString();
            request.expectedHead = expectedHead.toStdString();
            request.trackId = trackId.toStdString();
            request.clipId = clipId.toStdString();
            request.source = source.toStdString();
            request.explicitlyAuthorized = true;
            request.limits.maxFrames = 960000;
            if (!preset.isEmpty()) {
                const QByteArray bytes = QJsonDocument(preset).toJson(QJsonDocument::Compact);
                const auto parsed = divisi::deserializeFaustLabPreset(
                    std::string_view(bytes.constData(), static_cast<std::size_t>(bytes.size())));
                if (!parsed) {
                    postTrialFailure(jobId, QStringLiteral("invalidRequest"),
                        QStringLiteral("参数配方格式无效；请选择经验证结果中的参数后重新运行"));
                    return;
                }
                request.preset = *parsed;
            }

            auto job = std::make_shared<TrialJob>();
            job->id = jobId;
            job->kind = TrialJob::Kind::faust;
            job->epoch = epoch;
            job->projectId = projectId;
            job->branch = branch;
            job->expectedHead = expectedHead;
            job->trackId = trackId;
            job->clipId = clipId;
            trialJobs.emplace(jobId, job);

            auto outcome = std::make_shared<TrialTaskResult>();
            const QPointer<StudioController> lifetime(owner);
            if (owner) {
                const QPointer<StudioController> guard(owner);
                QMetaObject::invokeMethod(owner, [guard] {
                    if (guard && guard->trialWorkspace_)
                        guard->trialWorkspace_->reportFaustWorkerStarted();
                }, Qt::QueuedConnection);
            }
            owner->trialPool_.start(QRunnable::create(
                [lifetime, job, outcome, snapshot = std::move(snapshot), root,
                 request = std::move(request)]() mutable {
                    try {
                        auto prepared = divisi::prepare_faust_trial(snapshot, root, request,
                            job->stop.get_token(), [lifetime, jobId = job->id](const auto& value) {
                                if (!lifetime) return;
                                const QString phase = trialProgressName(value.phase);
                                QMetaObject::invokeMethod(lifetime.data(),
                                    [lifetime, jobId, phase,
                                     done = static_cast<quint64>(value.completed),
                                     total = static_cast<quint64>(value.total)] {
                                        if (lifetime && lifetime->trialWorkspace_)
                                            lifetime->trialWorkspace_->reportProgress(
                                                jobId, phase, done, total);
                                    }, Qt::QueuedConnection);
                            });
                        if (prepared) outcome->faust.emplace(std::move(*prepared));
                        else outcome->error = std::move(prepared.error());
                    } catch (const std::exception& error) {
                        outcome->error = divisi::TrialLabError{
                            divisi::TrialLabErrorCode::faustFailure, error.what()};
                    } catch (...) {
                        outcome->error = divisi::TrialLabError{
                            divisi::TrialLabErrorCode::faustFailure,
                            "unknown Faust trial worker failure"};
                    }
                    if (!lifetime) return;
                    lifetime->invokeWorker([job, outcome](Worker& worker) {
                        worker.finishTrialPreparation(job, outcome);
                    });
                }));
        } catch (const std::exception& error) {
            postTrialFailure(jobId, QStringLiteral("artifactFailure"),
                             QString::fromUtf8(error.what()));
        }
    }

    void startReferenceTrial(const QString& jobId, quint64 epoch,
                             const QString& projectId, const QString& branch,
                             const QString& expectedHead, const QString& referenceClipId,
                             const QStringList& candidateClipIds,
                             const QJsonObject& alignmentOptions) {
        cancelAllTrialJobs();
        const QString contextError = trialContextError(epoch, projectId, branch, expectedHead, true);
        if (!contextError.isEmpty()) {
            postTrialFailure(jobId, branch == QStringLiteral("main")
                ? QStringLiteral("notAuthorized") : QStringLiteral("staleSnapshot"), contextError);
            return;
        }
        if (referenceClipId.isEmpty() || candidateClipIds.isEmpty() ||
            candidateClipIds.size() > 16) {
            postTrialFailure(jobId, QStringLiteral("invalidRequest"),
                QStringLiteral("必须明确选择一个参考片段和 1–16 个候选片段"));
            return;
        }
        try {
            const auto state = session->state(client);
            divisi::Project snapshot = session->snapshot(client, branch.toStdString(),
                                                          expectedHead.toStdString());
            if (qString(snapshot.id) != projectId || qString(snapshot.revisionId) != expectedHead ||
                qString(state.activeBranch) != branch || qString(state.headRevision) != expectedHead) {
                postTrialFailure(jobId, QStringLiteral("staleSnapshot"),
                    QStringLiteral("快照与当前分支 HEAD 不一致；请重新选择并分析"));
                return;
            }
            divisi::ReferenceTrialRequest request;
            request.branch = branch.toStdString();
            request.expectedHead = expectedHead.toStdString();
            request.referenceClipId = referenceClipId.toStdString();
            request.candidateClipIds.reserve(static_cast<std::size_t>(candidateClipIds.size()));
            for (const QString& id : candidateClipIds)
                request.candidateClipIds.push_back(id.toStdString());
            const QString alignmentError =
                applyReferenceAlignmentOptions(alignmentOptions, candidateClipIds, request);
            if (!alignmentError.isEmpty()) {
                postTrialFailure(jobId, QStringLiteral("invalidRequest"), alignmentError);
                return;
            }
            const std::filesystem::path root = session->projectRoot();
            auto job = std::make_shared<TrialJob>();
            job->id = jobId;
            job->kind = TrialJob::Kind::reference;
            job->epoch = epoch;
            job->projectId = projectId;
            job->branch = branch;
            job->expectedHead = expectedHead;
            job->clipId = referenceClipId;
            trialJobs.emplace(jobId, job);

            auto outcome = std::make_shared<TrialTaskResult>();
            const QPointer<StudioController> lifetime(owner);
            owner->trialPool_.start(QRunnable::create(
                [lifetime, job, outcome, snapshot = std::move(snapshot), root,
                 request = std::move(request)]() mutable {
                    try {
                        auto prepared = divisi::prepare_reference_trial(snapshot, root, request,
                            job->stop.get_token(), [lifetime, jobId = job->id](const auto& value) {
                                if (!lifetime) return;
                                const QString phase = trialProgressName(value.phase);
                                QMetaObject::invokeMethod(lifetime.data(),
                                    [lifetime, jobId, phase,
                                     done = static_cast<quint64>(value.completed),
                                     total = static_cast<quint64>(value.total)] {
                                        if (lifetime && lifetime->trialWorkspace_)
                                            lifetime->trialWorkspace_->reportProgress(
                                                jobId, phase, done, total);
                                    }, Qt::QueuedConnection);
                            });
                        if (prepared) outcome->reference.emplace(std::move(*prepared));
                        else outcome->error = std::move(prepared.error());
                    } catch (const std::exception& error) {
                        outcome->error = divisi::TrialLabError{
                            divisi::TrialLabErrorCode::referenceFailure, error.what()};
                    } catch (...) {
                        outcome->error = divisi::TrialLabError{
                            divisi::TrialLabErrorCode::referenceFailure,
                            "unknown reference trial worker failure"};
                    }
                    if (!lifetime) return;
                    lifetime->invokeWorker([job, outcome](Worker& worker) {
                        worker.finishTrialPreparation(job, outcome);
                    });
                }));
        } catch (const std::exception& error) {
            postTrialFailure(jobId, QStringLiteral("artifactFailure"),
                             QString::fromUtf8(error.what()));
        }
    }

    void finishTrialPreparation(const std::shared_ptr<TrialJob>& job,
                                const std::shared_ptr<TrialTaskResult>& outcome) {
        if (!job || !outcome) return;
        const auto found = trialJobs.find(job->id);
        if (found == trialJobs.end() || found->second != job) return;
        const QString contextError = trialContextError(job->epoch, job->projectId,
                                                        job->branch, job->expectedHead, true);
        if (!contextError.isEmpty()) {
            trialJobs.erase(found);
            postTrialFailure(job->id, QStringLiteral("staleSnapshot"), contextError);
            return;
        }
        if (outcome->error) {
            const QString code = trialErrorCodeName(outcome->error->code);
            const QString message = QString::fromUtf8(outcome->error->message.data(),
                static_cast<qsizetype>(outcome->error->message.size()));
            trialJobs.erase(found);
            postTrialFailure(job->id, code, message);
            return;
        }
        job->preparationComplete = true;
        if (job->kind == TrialJob::Kind::faust && outcome->faust) {
            job->preparedFaust.emplace(std::move(*outcome->faust));
            const QJsonObject report = faustTrialReportJson(job->preparedFaust->report());
            if (owner) {
                const QPointer<StudioController> guard(owner);
                QMetaObject::invokeMethod(owner, [guard, id = job->id, report] {
                    if (guard && guard->trialWorkspace_)
                        guard->trialWorkspace_->reportFaustReady(id, report);
                }, Qt::QueuedConnection);
            }
        } else if (job->kind == TrialJob::Kind::reference && outcome->reference) {
            job->preparedReference.emplace(std::move(*outcome->reference));
            const QJsonObject report =
                referenceTrialReportJson(job->preparedReference->report());
            if (owner) {
                const QPointer<StudioController> guard(owner);
                QMetaObject::invokeMethod(owner, [guard, id = job->id, report] {
                    if (guard && guard->trialWorkspace_)
                        guard->trialWorkspace_->reportReferenceReady(id, report);
                }, Qt::QueuedConnection);
            }
        } else {
            trialJobs.erase(found);
            postTrialFailure(job->id, QStringLiteral("artifactFailure"),
                QStringLiteral("试验工作器没有返回有效的已验证结果"));
        }
    }

    void commitFaustTrial(const QString& jobId, quint64 epoch,
                          const QString& projectId, const QString& branch,
                          const QString& expectedHead) {
        const auto found = trialJobs.find(jobId);
        if (found == trialJobs.end() || !found->second->preparedFaust ||
            found->second->kind != TrialJob::Kind::faust) {
            postTrialFailure(jobId, QStringLiteral("invalidRequest"),
                             QStringLiteral("找不到当前验证结果；请重新运行 Faust 测试"));
            return;
        }
        const auto job = found->second;
        const QString contextError = trialContextError(epoch, projectId, branch, expectedHead, true);
        if (!contextError.isEmpty() || job->epoch != epoch || job->projectId != projectId ||
            job->branch != branch || job->expectedHead != expectedHead) {
            job->stop.request_stop();
            trialJobs.erase(found);
            postTrialFailure(jobId, QStringLiteral("staleSnapshot"),
                contextError.isEmpty() ? QStringLiteral("已验证结果与当前快照不一致") : contextError);
            return;
        }
        try {
            auto result = session->commitFaustTrial(client,
                std::move(*job->preparedFaust), expectedHead.toStdString());
            job->preparedFaust.reset();
            trialJobs.erase(found);
            if (!result.ok) {
                const QString message = errorMessage(result);
                postTrialFailure(jobId, qString(result.code), message);
                return;
            }
            lastError.clear();
            publishState(true, true);
            postResult(true, {});
            if (owner) {
                const QPointer<StudioController> guard(owner);
                const QString committedBranch = qString(result.branch);
                const QString revision = qString(result.revisionId);
                const QString clip = qString(result.clipId);
                const QString asset = qString(result.assetId);
                QMetaObject::invokeMethod(owner,
                    [guard, jobId, committedBranch, revision, clip, asset] {
                        if (guard && guard->trialWorkspace_)
                            guard->trialWorkspace_->reportFaustCommitted(
                                jobId, committedBranch, revision, clip, asset);
                    }, Qt::QueuedConnection);
            }
        } catch (const std::exception& error) {
            trialJobs.erase(found);
            postTrialFailure(jobId, QStringLiteral("artifactFailure"),
                             QString::fromUtf8(error.what()));
        }
    }

    void applyReferenceTrial(const QString& jobId, quint64 epoch,
                             const QString& projectId, const QString& branch,
                             const QString& expectedHead, const QString& candidateClipId,
                             const QString& targetTrackId) {
        const auto found = trialJobs.find(jobId);
        if (found == trialJobs.end() || !found->second->preparedReference ||
            found->second->kind != TrialJob::Kind::reference) {
            postTrialFailure(jobId, QStringLiteral("invalidRequest"),
                             QStringLiteral("找不到当前参考建议；请重新进行明确选择和分析"));
            return;
        }
        const auto job = found->second;
        const QString contextError = trialContextError(epoch, projectId, branch, expectedHead, true);
        if (!contextError.isEmpty() || job->epoch != epoch || job->projectId != projectId ||
            job->branch != branch || job->expectedHead != expectedHead) {
            job->stop.request_stop();
            trialJobs.erase(found);
            postTrialFailure(jobId, QStringLiteral("staleSnapshot"),
                contextError.isEmpty() ? QStringLiteral("参考建议与当前快照不一致") : contextError);
            return;
        }
        try {
            auto result = session->applyReferenceTrial(client,
                std::move(*job->preparedReference), candidateClipId.toStdString(),
                targetTrackId.toStdString(), expectedHead.toStdString());
            job->preparedReference.reset();
            trialJobs.erase(found);
            if (!result.ok) {
                postTrialFailure(jobId, qString(result.code), errorMessage(result));
                return;
            }
            lastError.clear();
            publishState(true, true);
            postResult(true, {});
            if (owner) {
                const QPointer<StudioController> guard(owner);
                const QString appliedBranch = qString(result.branch);
                const QString revision = qString(result.revisionId);
                const QString device = qString(result.deviceId);
                QMetaObject::invokeMethod(owner,
                    [guard, jobId, appliedBranch, revision, device] {
                        if (guard && guard->trialWorkspace_)
                            guard->trialWorkspace_->reportReferenceApplied(
                                jobId, appliedBranch, revision, device);
                    }, Qt::QueuedConnection);
            }
        } catch (const std::exception& error) {
            trialJobs.erase(found);
            postTrialFailure(jobId, QStringLiteral("referenceFailure"),
                             QString::fromUtf8(error.what()));
        }
    }

    void readFaustTrialRecipe(quint64 epoch, const QString& projectId,
                              const QString& branch, const QString& trackId,
                              const QString& clipId) {
        if (!owner) return;
        QJsonObject projection{{QStringLiteral("available"), false},
                               {QStringLiteral("track_id"), trackId},
                               {QStringLiteral("clip_id"), clipId}};
        const auto current = session ? session->state(client) : divisi::SessionState{};
        const QString head = qString(current.headRevision);
        if (const QString contextError = trialContextError(epoch, projectId, branch, head, false);
            !contextError.isEmpty()) {
            projection.insert(QStringLiteral("error"), contextError);
        } else {
            try {
                const divisi::Project snapshot = session->snapshot(
                    client, branch.toStdString(), head.toStdString());
                const auto track = std::find_if(snapshot.tracks.begin(), snapshot.tracks.end(),
                    [&](const divisi::Track& item) { return qString(item.id) == trackId; });
                const auto clip = std::find_if(snapshot.clips.begin(), snapshot.clips.end(),
                    [&](const divisi::Clip& item) {
                        return qString(item.id) == clipId && qString(item.trackId) == trackId;
                    });
                if (track != snapshot.tracks.end() && clip != snapshot.clips.end()) {
                    if (const auto recipe = divisi::read_faust_trial_recipe(*clip)) {
                        const QByteArray presetBytes = QByteArray::fromStdString(
                            divisi::serializeFaustLabPreset(recipe->preset));
                        const QJsonDocument presetDocument = QJsonDocument::fromJson(presetBytes);
                        projection.insert(QStringLiteral("available"), true);
                        projection.insert(QStringLiteral("schema_version"),
                                          static_cast<int>(recipe->schemaVersion));
                        projection.insert(QStringLiteral("source"), qString(recipe->source));
                        projection.insert(QStringLiteral("source_sha256"),
                                          qString(recipe->sourceSha256));
                        projection.insert(QStringLiteral("dependency_hash"),
                                          qString(recipe->dependencyHash));
                        projection.insert(QStringLiteral("faust_version"),
                                          qString(recipe->faustVersion));
                        projection.insert(QStringLiteral("cxx_version"),
                                          qString(recipe->cxxVersion));
                        projection.insert(QStringLiteral("frozen_asset_sha256"),
                                          qString(recipe->frozenAssetSha256));
                        projection.insert(QStringLiteral("original_asset_id"),
                                          qString(recipe->originalAssetId));
                        projection.insert(QStringLiteral("state_round_trip_verified"),
                                          recipe->stateRoundTripVerified);
                        projection.insert(QStringLiteral("branch"), branch);
                        projection.insert(QStringLiteral("head"), head);
                        if (presetDocument.isObject())
                            projection.insert(QStringLiteral("preset"), presetDocument.object());
                    } else {
                        projection.insert(QStringLiteral("message"),
                            QStringLiteral("此片段没有有效的 Faust 配方数据"));
                    }
                } else {
                    projection.insert(QStringLiteral("message"),
                        QStringLiteral("所选轨道与音频片段不匹配或已被删除"));
                }
            } catch (const std::exception& error) {
                projection.insert(QStringLiteral("message"), QString::fromUtf8(error.what()));
            }
        }
        const QPointer<StudioController> guard(owner);
        QMetaObject::invokeMethod(owner,
            [guard, epoch, projectId, branch, head, projection] {
                if (guard && guard->trialWorkspace_)
                    guard->trialWorkspace_->reportRecoveredRecipe(
                        epoch, projectId, branch, head, projection);
            }, Qt::QueuedConnection);
    }
    [[nodiscard]] AudioWorkspaceHostContext audioWorkspaceHostContext() const {
        AudioWorkspaceHostContext host;
        host.session = session.get();
        host.live = live.get();
        host.client = client;
        host.epoch = projectEpoch;
        host.sessionIdentity = audioSessionIdentity;
        host.audioAvailable = audioAvailable;
        host.activeMidiTake = activeTake.has_value();
        host.gestureActive = parameterGestureActive || !gestureKind.isEmpty() ||
            !timelineGestureLeaseToken.empty();
        host.transportPending = deferredTransportAction || deferredLiveActivationPending ||
            demoTransportPending;
        host.auditionOrBlind = auditionLease.has_value() ||
            (owner && owner->reviewBlind_.load(std::memory_order_acquire));
        host.replacingOrShuttingDown = audioWorkspaceTransition ||
            (owner && owner->shuttingDown_.load(std::memory_order_acquire));
        return host;
    }

    [[nodiscard]] bool audioRecordingActive() const {
        return audioWorkspace && audioWorkspaceAttached &&
            audioWorkspace->audioRecording().value(QStringLiteral("active")).toBool(false);
    }


    void updateAudioWorkspaceContext() {
        if (audioWorkspace) audioWorkspace->updateHostContext(audioWorkspaceHostContext());
    }
    [[nodiscard]] QJsonObject liveGraphStatusProjection() const {
        if (!live) return emptyLiveGraphStatus();
        try {
            const divisi::LiveGraphStatus graph = live->graph_status();
            const divisi::LiveTransportSnapshot transport = live->transport();
            return {
                {QStringLiteral("compiling"), graph.compiling},
                {QStringLiteral("active_project_id"), qString(graph.activeProjectId)},
                {QStringLiteral("active_branch"), qString(graph.activeBranch)},
                {QStringLiteral("active_revision"), qString(graph.activeRevision)},
                {QStringLiteral("requested_project_id"), qString(graph.requestedProjectId)},
                {QStringLiteral("requested_branch"), qString(graph.requestedBranch)},
                {QStringLiteral("requested_revision"), qString(graph.requestedRevision)},
                {QStringLiteral("error"), qString(graph.error)},
                {QStringLiteral("delay_compensation_frames"),
                    static_cast<qint64>(graph.delayCompensationFrames)},
                {QStringLiteral("rendering_original_sources"), graph.renderingOriginalSources},
                {QStringLiteral("sample_rate"), static_cast<qint64>(transport.sampleRate)},
            };
        } catch (...) {
            return emptyLiveGraphStatus();
        }
    }

    [[nodiscard]] bool trackFreezeBusy() const {
        return freezeWorkspace && freezeWorkspaceAttached &&
            freezeWorkspace->trackFreeze().value(QStringLiteral("busy")).toBool(false);
    }

    [[nodiscard]] bool audioBakeBusy() const {
        return audioWorkspace && audioWorkspaceAttached &&
            audioWorkspace->audioBake().value(QStringLiteral("busy")).toBool(false);
    }

    void updateFreezeWorkspaceContext() {
        if (freezeWorkspace) freezeWorkspace->updateHostContext(audioWorkspaceHostContext());
    }

    void mountFreezeWorkspace(divisi::Session* mountedSession) {
        if (!freezeWorkspace || !mountedSession) return;
        AudioWorkspaceHostContext host = audioWorkspaceHostContext();
        host.session = mountedSession;
        host.sessionIdentity = audioSessionIdentity;
        host.epoch = projectEpoch;
        host.replacingOrShuttingDown =
            owner && owner->shuttingDown_.load(std::memory_order_acquire);
        if (freezeWorkspaceAttached) freezeWorkspace->reset(std::move(host));
        else {
            freezeWorkspace->attach(std::move(host));
            freezeWorkspaceAttached = true;
        }
    }

    void unmountFreezeWorkspace() {
        if (!freezeWorkspace || !freezeWorkspaceAttached) return;
        audioWorkspaceTransition = true;
        try {
            freezeWorkspace->reset({});
            freezeWorkspaceAttached = false;
        } catch (...) {
            audioWorkspaceTransition = false;
            throw;
        }
        audioWorkspaceTransition = false;
    }

    void dispatchTrackFreezeAction(const QString& action, const QJsonObject& options) {
        if (!freezeWorkspace || !freezeWorkspaceAttached) {
            fail(QStringLiteral("Studio 冻结工作区尚未就绪"));
            return;
        }
        if (action != QStringLiteral("freeze") &&
            action != QStringLiteral("unfreeze") &&
            action != QStringLiteral("cancel")) {
            fail(QStringLiteral("冻结操作无效"));
            return;
        }
        updateFreezeWorkspaceContext();
        if (action == QStringLiteral("cancel")) {
            const QJsonObject current = freezeWorkspace->trackFreeze();
            if (!current.value(QStringLiteral("busy")).toBool(false) ||
                !current.value(QStringLiteral("cancellable")).toBool(false)) {
                fail(QStringLiteral("当前没有可取消的冻结任务"));
                return;
            }
        } else {
            if (audioRecordingActive() || audioBakeBusy()) {
                fail(QStringLiteral("音频录制或处理进行中，不能同时冻结或解冻轨道"));
                return;
            }
            if (deferredTransportAction || deferredLiveActivationPending || demoTransportPending) {
                fail(QStringLiteral("传输或工程切换尚未稳定，暂不能冻结轨道"));
                return;
            }
        }
        const AudioWorkspaceResult result = freezeWorkspace->dispatch(action, options);
        updateFreezeWorkspaceContext();
        if (!result.accepted) {
            const QString error = result.error.isEmpty()
                ? QStringLiteral("冻结工作区未接受此操作") : result.error;
            lastError = error;
            postResult(false, error);
            publishState(false, result.projectChanged);
            return;
        }
        lastError.clear();
        postResult(true, {});
        publishState(false, result.projectChanged);
    }

    void mountAudioWorkspace(divisi::Session* mountedSession) {
        if (!audioWorkspace || !mountedSession) return;
        const std::string identity = uuid().toStdString();
        AudioWorkspaceHostContext host = audioWorkspaceHostContext();
        host.session = mountedSession;
        host.sessionIdentity = identity;
        host.epoch = projectEpoch;
        host.replacingOrShuttingDown =
            owner && owner->shuttingDown_.load(std::memory_order_acquire);
        host.activeMidiTake = false;
        host.gestureActive = false;
        audioWorkspaceTransition = true;
        try {
            if (audioWorkspaceAttached) audioWorkspace->reset(std::move(host));
            else {
                audioWorkspace->attach(std::move(host));
                audioWorkspaceAttached = true;
            }
            audioSessionIdentity = identity;
        } catch (...) {
            audioWorkspaceTransition = false;
            throw;
        }
        audioWorkspaceTransition = false;
    }

    void unmountAudioWorkspace() {
        if (!audioWorkspace || !audioWorkspaceAttached) return;
        audioWorkspaceTransition = true;
        try {
            audioWorkspace->reset({});
            audioWorkspaceAttached = false;
            audioSessionIdentity.clear();
        } catch (...) {
            audioWorkspaceTransition = false;
            throw;
        }
        audioWorkspaceTransition = false;
    }

    void dispatchAudioWorkspaceAction(bool recording, const QString& qualifiedAction,
                                      const QJsonObject& options) {
        const QString prefix = recording ? QStringLiteral("recording.") : QStringLiteral("bake.");
        if (!qualifiedAction.startsWith(prefix)) {
            fail(QStringLiteral("音频工作区操作类型无效"));
            return;
        }
        const QString action = qualifiedAction.mid(prefix.size());
        if (!audioWorkspace) {
            fail(QStringLiteral("Studio 音频工作区尚未就绪"));
            return;
        }
        updateAudioWorkspaceContext();
        const bool startsCapture = recording && action == QStringLiteral("start");
        const bool startsBake = !recording &&
            (action == QStringLiteral("stretch") || action == QStringLiteral("restore"));
        if (trackFreezeBusy() && (startsCapture || startsBake)) {
            fail(QStringLiteral("冻结任务处理中，不能同时开始音频录制或处理"));
            return;
        }
        if (recording && action == QStringLiteral("start") &&
            (deferredTransportAction || deferredLiveActivationPending || demoTransportPending)) {
            const QString error = QStringLiteral("传输或实时工程切换尚未稳定，暂不能启动音频录制");
            lastError = error;
            postResult(false, error);
            State state = captureState(false);
            state.audioRecording.insert(QStringLiteral("error"), error);
            state.audioRecording.insert(QStringLiteral("message"), error);
            postState(std::move(state));
            return;
        }
        if (recording && action == QStringLiteral("stop") && audioWorkspaceAttached) {
            const QJsonObject current = audioWorkspace->audioRecording();
            if (current.value(QStringLiteral("active")).toBool(false) &&
                current.value(QStringLiteral("phase")).toString() == QStringLiteral("stopping")) {
                lastError.clear();
                postResult(true, {});
                publishState(false);
                return;
            }
        }
        const AudioWorkspaceResult result = audioWorkspace->dispatch(qualifiedAction, options);
        updateAudioWorkspaceContext();
        if (!result.accepted) {
            const QString error = result.error.isEmpty()
                ? QStringLiteral("音频工作区未接受此操作") : result.error;
            lastError = error;
            postResult(false, error);
            publishState(false, result.projectChanged);
            return;
        }
        lastError.clear();
        postResult(true, {});
        publishState(false, result.projectChanged);
    }

    void refreshAudioBakeRecipe(const QString& clipId) {
        if (!audioWorkspace || !audioWorkspaceAttached) return;
        updateAudioWorkspaceContext();
        const AudioWorkspaceResult result = audioWorkspace->dispatch(
            QStringLiteral("bake.refresh"),
            QJsonObject{{QStringLiteral("clip_id"), clipId}});
        updateAudioWorkspaceContext();
        if (result.projectChanged) publishState(false, true);
        else if (result.userVisibleChanged || !result.error.isEmpty()) publishState(false);
    }


    void submitReviewJob(const QString& method, const QString& requestId,
                         std::uint64_t epoch, const QJsonObject& input) {
        if (epoch != projectEpoch) return;
        if (!session) {
            postReviewError(method, requestId, epoch, QStringLiteral("工程服务当前不可用"));
            return;
        }
        if (method != QStringLiteral("analyze") && method != QStringLiteral("compare")) {
            postReviewError(method, requestId, epoch, QStringLiteral("不支持此观察任务"));
            return;
        }
        if (!owner) return;
        if (owner->reviewBlind_.load(std::memory_order_acquire) &&
            method != QStringLiteral("compare")) {
            postReviewError(method, requestId, epoch, QStringLiteral("盲听期间此观察任务不可用"));
            return;
        }
        try {
            Json params = fromQJsonObject(input);
            if (!params.is_object()) throw std::invalid_argument("invalid review request");
            if (method == QStringLiteral("compare")) {
                const auto signal = params.value("signal", Json::object());
                const std::string kind = signal.value("kind", std::string{});
                const auto outputs = params.value("outputs", Json::array());
                const bool audioRequested = outputs.is_array() &&
                    std::find(outputs.begin(), outputs.end(), Json("audio")) != outputs.end();
                if (kind != "probe" || audioRequested) params["audition_group"] = true;
            }
            const QString root = pathString(session->projectRoot());
            const auto service = session->state(client);
            Json response = rpc(method, params);
            const QString errorText = rpcErrorText(response);
            if (!errorText.isEmpty()) {
                postReviewError(method, requestId, epoch,
                    safeReviewError(response, QStringLiteral("观察请求未能提交")));
                return;
            }
            const Json result = response.value("result", Json::object());
            const std::string providerJob = result.value("job_id", std::string{});
            const std::string observation = result.value("observation_id", providerJob);
            if (!result.is_object() || !result.value("accepted", false) ||
                providerJob.empty() || observation.empty()) {
                postReviewError(method, requestId, epoch, QStringLiteral("观察服务未接受该任务"));
                return;
            }
            ReviewJob job;
            job.requestId = requestId;
            job.method = method;
            job.providerJobId = qString(providerJob);
            job.observationId = qString(observation);
            job.groupId = qString(result.value("group_id", std::string{}));
            job.branch = qString(params.value("branch", service.activeBranch));
            job.revision = qString(params.value("revision", service.headRevision));
            job.projectRoot = root;
            job.epoch = epoch;
            job.frozenRequest = toQJsonObject(params);
            const auto now = std::chrono::steady_clock::now();
            job.deadline = now + std::chrono::minutes(5);
            job.nextPoll = now + std::chrono::milliseconds(80);
            reviewJobs.insert_or_assign(requestId.toStdString(), std::move(job));
            postReviewProgress(method, requestId, epoch, 0.0, QStringLiteral("queued"));
        } catch (const std::exception& error) {
            postReviewError(method, requestId, epoch,
                QStringLiteral("无法提交观察任务：%1").arg(QString::fromUtf8(error.what())));
        }
    }

    void cancelReviewJob(const QString& method, const QString& requestId,
                        std::uint64_t epoch) {
        const auto found = reviewJobs.find(requestId.toStdString());
        if (found == reviewJobs.end() || found->second.epoch != epoch ||
            found->second.method != method) return;
        if (session && !found->second.observationId.isEmpty()) {
            try {
                (void)rpcResult(QStringLiteral("observation.cancel"),
                    Json{{"observation_id", found->second.observationId.toStdString()}});
            } catch (...) {
                // Cancellation is best effort; the provider has its own job expiry.
            }
        }
        reviewJobs.erase(found);
    }

    void rememberReviewArtifacts(ReviewJob& job, const QJsonObject& result) {
        const auto remember = [&](const QJsonArray& artifacts) {
            for (const auto& value : artifacts) {
                if (!value.isObject()) continue;
                const QJsonObject descriptor = value.toObject();
                const QString artifactId = descriptor.value(QStringLiteral("artifact_id")).toString();
                const QString mime = descriptor.value(QStringLiteral("mime_type")).toString();
                const qint64 byteCount = descriptor.value(QStringLiteral("bytes")).toVariant().toLongLong();
                const QString sha = descriptor.value(QStringLiteral("sha256")).toString();
                if (artifactId.isEmpty() || !mime.contains(QLatin1Char('/')) ||
                    byteCount <= 0 || static_cast<std::uint64_t>(byteCount) > 256ULL * 1024ULL * 1024ULL ||
                    sha.size() != 64) continue;
                ReviewArtifact artifact;
                artifact.mimeType = mime;
                artifact.sha256 = sha;
                artifact.byteCount = static_cast<std::uint64_t>(byteCount);
                artifact.width = descriptor.value(QStringLiteral("width")).toInt();
                artifact.height = descriptor.value(QStringLiteral("height")).toInt();
                job.artifacts.insert_or_assign(artifactId.toStdString(), std::move(artifact));
            }
        };
        if (job.method == QStringLiteral("analyze")) {
            remember(result.value(QStringLiteral("artifacts")).toArray());
            return;
        }
        for (const QJsonValue memberValue : result.value(QStringLiteral("members")).toArray()) {
            remember(memberValue.toObject().value(QStringLiteral("artifacts")).toArray());
        }
    }

    void pollReviewJobs() {
        if (!session || reviewJobs.empty()) return;
        const auto now = std::chrono::steady_clock::now();
        for (auto it = reviewJobs.begin(); it != reviewJobs.end();) {
            ReviewJob& job = it->second;
            if (job.epoch != projectEpoch) {
                ++it;
                continue;
            }
            if (job.completed) {
                if (now >= job.artifactExpiry) {
                    if (auditionLease && auditionLease->providerJobId == job.providerJobId)
                        (void)stopAuditionLease(false);
                    it = reviewJobs.erase(it);
                } else {
                    ++it;
                }
                continue;
            }
            if (now >= job.deadline) {
                try {
                    (void)rpcResult(QStringLiteral("observation.cancel"),
                        Json{{"observation_id", job.observationId.toStdString()}});
                } catch (...) {}
                postReviewError(job.method, job.requestId, job.epoch,
                                QStringLiteral("观察任务超时，已请求取消"));
                it = reviewJobs.erase(it);
                continue;
            }
            if (now < job.nextPoll) {
                ++it;
                continue;
            }
            job.nextPoll = now + std::chrono::milliseconds(120);
            Json statusResponse;
            try {
                statusResponse = rpc(QStringLiteral("observation.status"),
                    Json{{"observation_id", job.observationId.toStdString()}});
            } catch (const std::exception&) {
                postReviewError(job.method, job.requestId, job.epoch,
                                QStringLiteral("无法读取观察任务状态"));
                it = reviewJobs.erase(it);
                continue;
            }
            const QString statusError = rpcErrorText(statusResponse);
            if (!statusError.isEmpty()) {
                postReviewError(job.method, job.requestId, job.epoch,
                    safeReviewError(statusResponse, QStringLiteral("观察任务已过期或不可用")));
                it = reviewJobs.erase(it);
                continue;
            }
            const Json status = statusResponse.value("result", Json::object());
            const std::string state = status.value("state", std::string{});
            const double progress = status.value("progress", 0.0);
            if (std::isfinite(progress) && progress != job.lastProgress) {
                job.lastProgress = progress;
                postReviewProgress(job.method, job.requestId, job.epoch, progress,
                                   QString::fromStdString(state));
            }
            if (state == "failed") {
                const Json error = status.value("error", Json::object());
                QString message = QString::fromStdString(error.value("message", std::string{}));
                if (message.isEmpty() || message.contains(QLatin1Char('/')) ||
                    message.contains(QStringLiteral("file:"), Qt::CaseInsensitive))
                    message = QStringLiteral("观察任务执行失败，请检查素材状态与请求参数");
                postReviewError(job.method, job.requestId, job.epoch, message.left(512));
                it = reviewJobs.erase(it);
                continue;
            }
            if (state == "cancelled") {
                postReviewCancelled(job.method, job.requestId, job.epoch);
                it = reviewJobs.erase(it);
                continue;
            }
            if (state != "completed") {
                ++it;
                continue;
            }
            Json getResponse;
            try {
                getResponse = rpc(QStringLiteral("observation.get"),
                    Json{{"observation_id", job.observationId.toStdString()}});
            } catch (...) {
                postReviewError(job.method, job.requestId, job.epoch,
                                QStringLiteral("无法读取已完成的观察结果"));
                it = reviewJobs.erase(it);
                continue;
            }
            const QString getError = rpcErrorText(getResponse);
            if (!getError.isEmpty()) {
                postReviewError(job.method, job.requestId, job.epoch,
                    safeReviewError(getResponse, QStringLiteral("观察结果不可用")));
                it = reviewJobs.erase(it);
                continue;
            }
            const Json envelope = getResponse.value("result", Json::object());
            const Json output = envelope.value("result", Json::object());
            if (!output.is_object()) {
                postReviewError(job.method, job.requestId, job.epoch,
                                QStringLiteral("观察服务返回了无效结果"));
                it = reviewJobs.erase(it);
                continue;
            }
            job.result = toQJsonObject(output);
            rememberReviewArtifacts(job, job.result);
            job.completed = true;
            job.artifactExpiry = now + std::chrono::minutes(15);
            job.deadline = job.artifactExpiry;
            job.nextPoll = {};
            postReviewResult(job.method, job.requestId, job.epoch,
                             toQJsonObject(envelope));
            ++it;
        }
    }

    bool startTapCapture(TapJob& job, QString& error) {
        if (!session || !live || job.startParams.empty()) {
            error = QStringLiteral("Live采样请求状态无效");
            return false;
        }
        Json params = job.startParams;
        params["idempotency_key"] = ("studio.tap." + uuid()).toStdString();
        Json response;
        try {
            response = rpc(QStringLiteral("tap.start"), params);
        } catch (const std::exception&) {
            error = QStringLiteral("Live采样请求未能提交");
            return false;
        }
        if (!rpcErrorText(response).isEmpty()) {
            error = safeReviewError(response, QStringLiteral("Live实时采样请求未被接受"));
            return false;
        }
        const Json result = response.value("result", Json::object());
        job.tapId = qString(result.value("tap_id", std::string{}));
        if (job.tapId.isEmpty()) {
            error = QStringLiteral("Session未返回Live采样句柄");
            return false;
        }
        job.lastPage = toQJsonObject(result);
        job.startParams = Json::object();
        job.offset = 0;
        const auto now = std::chrono::steady_clock::now();
        // tap.start can trigger a private graph build after the handle is returned.
        job.preparationDeadline = now + std::chrono::seconds(30);
        const std::string initialState = result.value("state", std::string{"preparing"});
        job.captureClockStarted = initialState == "capturing" ||
            result.value("captured_frames", std::uint64_t{}) > 0;
        job.deadline = job.captureClockStarted
            ? now + std::chrono::milliseconds(job.durationMs) + std::chrono::seconds(5)
            : job.preparationDeadline;
        job.cancelPollFailures = 0;
        job.nextPoll = now;
        postTapProgress(job.requestId, job.epoch, 0.0, qString(initialState));
        return true;
    }

    void beginTap(const QString& requestId, std::uint64_t epoch, const QJsonObject& input) {
        if (epoch != projectEpoch) return;
        if (!session) {
            postTapError(requestId, epoch, QStringLiteral("工程服务当前不可用"));
            return;
        }
        if (!owner || owner->reviewBlind_.load(std::memory_order_acquire)) {
            postTapError(requestId, epoch, QStringLiteral("盲听期间实时采样不可用"));
            return;
        }
        if (!audioAvailable || !live || !session->hasLiveTapInspector() ||
            live->stats().pipewire.state != divisi::PipeWireState::streaming) {
            postTapError(requestId, epoch, QStringLiteral("当前没有可用的 Live 采样设备"));
            return;
        }
        try {
            Json params = fromQJsonObject(input);
            params.erase("request_id");
            const QString branch = qString(params.value("branch", std::string{}));
            const QString revision = qString(params.value("revision", std::string{}));
            const QString sourceId = qString(params.value("source_id", std::string{}));
            const std::uint32_t durationMs = params.value("duration_ms", 1000U);
            if (branch.isEmpty() || revision.isEmpty() || sourceId.isEmpty() ||
                durationMs == 0 || durationMs > 5000U) {
                postTapError(requestId, epoch, QStringLiteral("实时采样请求参数无效"));
                return;
            }
            const auto branches = session->branches(client);
            const auto selected = std::find_if(branches.begin(), branches.end(),
                [&](const divisi::BranchSnapshot& item) {
                    return item.name == branch.toStdString();
                });
            if (selected == branches.end() || selected->headRevision != revision.toStdString()) {
                postTapError(requestId, epoch, QStringLiteral("实时采样目标版本已变化，请重新选择"));
                return;
            }
            TapJob job;
            job.requestId = requestId;
            job.branch = branch;
            job.revision = revision;
            job.sourceId = sourceId;
            job.projectRoot = pathString(session->projectRoot());
            job.epoch = epoch;
            job.startParams = std::move(params);
            job.durationMs = durationMs;
            const auto now = std::chrono::steady_clock::now();
            job.deadline = now + std::chrono::seconds(30);
            job.preparationDeadline = job.deadline;
            job.nextPoll = now;
            const std::string seed = requestId.toStdString();
            job.reservoirState = static_cast<std::uint64_t>(
                std::hash<std::string>{}(seed)) | std::uint64_t{1};
            tapJobs.insert_or_assign(requestId.toStdString(), std::move(job));
            postTapProgress(requestId, epoch, 0.0, QStringLiteral("preparing"));
            pollTapJobs();
        } catch (const std::exception& error) {
            postTapError(requestId, epoch,
                QStringLiteral("无法启动Live采样：%1").arg(QString::fromUtf8(error.what())));
        }
    }

    void cancelTap(const QString& requestId, std::uint64_t epoch) {
        const auto found = tapJobs.find(requestId.toStdString());
        if (found == tapJobs.end() || found->second.epoch != epoch) return;
        TapJob& job = found->second;
        job.cancelledByUser = true;
        if (job.tapId.isEmpty()) {
            if (!job.suppressDelivery) postTapCancelled(job.requestId, job.epoch);
            tapJobs.erase(found);
            return;
        }
        job.cancelRequested = true;
        job.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        job.nextPoll = {};
        if (!session || job.cancelSent) return;
        try {
            Json response = rpc(QStringLiteral("tap.cancel"),
                Json{{"tap_id", job.tapId.toStdString()}});
            const QString error = rpcErrorText(response);
            if (!error.isEmpty() && tapCaptureInvalidated(response)) {
                if (!job.suppressDelivery)
                    postTapError(job.requestId, job.epoch,
                        tapInvalidationMessage(response));
                tapJobs.erase(found);
                return;
            }
            job.cancelAccepted = error.isEmpty();
            if (!error.isEmpty()) job.cancelError =
                safeReviewError(response, QStringLiteral("Live采样取消正在等待安全终态"));
        } catch (...) {
            job.cancelError = QStringLiteral("Live采样取消正在等待安全终态");
        }
        job.cancelSent = true;
    }

    static void retainTapSamples(TapJob& job, const QJsonArray& samples) {
        for (const auto& value : samples) {
            if (!value.isObject()) continue;
            QJsonObject sample = value.toObject();
            sample.remove(QStringLiteral("voice_token"));
            const std::uint64_t seen = job.sampleCount++;
            if (job.samplePreview.size() < 512U) {
                job.samplePreview.push_back(std::move(sample));
                continue;
            }
            std::uint64_t x = job.reservoirState;
            x ^= x << 13U;
            x ^= x >> 7U;
            x ^= x << 17U;
            job.reservoirState = x;
            const std::uint64_t slot = (seen == std::numeric_limits<std::uint64_t>::max())
                ? 0 : x % (seen + 1U);
            if (slot < job.samplePreview.size())
                job.samplePreview[static_cast<std::size_t>(slot)] = std::move(sample);
        }
    }

    static QJsonObject tapResultProjection(const TapJob& job) {
        QJsonObject result;
        static const QStringList metadata{
            QStringLiteral("state"), QStringLiteral("project_id"), QStringLiteral("branch"),
            QStringLiteral("revision"), QStringLiteral("source_id"), QStringLiteral("kind"),
            QStringLiteral("sample_rate"), QStringLiteral("first_timeline_frame"),
            QStringLiteral("first_monotonic_frame"), QStringLiteral("last_timeline_frame"),
            QStringLiteral("last_monotonic_frame"), QStringLiteral("loop_pass_start"),
            QStringLiteral("loop_pass_end"), QStringLiteral("requested_frames"),
            QStringLiteral("captured_frames"), QStringLiteral("lost_frames"),
            QStringLiteral("dropped_frames"), QStringLiteral("truncated"),
            QStringLiteral("end_reason"), QStringLiteral("active_overrides"),
            QStringLiteral("active_overrides_truncated")};
        for (const QString& key : metadata)
            if (job.lastPage.contains(key)) result.insert(key, job.lastPage.value(key));
        result.insert(QStringLiteral("tap_id"), job.tapId);
        QJsonArray preview;
        std::vector<QJsonObject> ordered = job.samplePreview;
        std::sort(ordered.begin(), ordered.end(), [](const QJsonObject& a, const QJsonObject& b) {
            return a.value(QStringLiteral("monotonic_frame")).toVariant().toULongLong() <
                   b.value(QStringLiteral("monotonic_frame")).toVariant().toULongLong();
        });
        for (const QJsonObject& sample : ordered) preview.append(sample);
        result.insert(QStringLiteral("sample_preview"), preview);
        const QString reason = result.value(QStringLiteral("end_reason")).toString();
        const bool partial = result.value(QStringLiteral("truncated")).toBool() ||
            result.value(QStringLiteral("lost_frames")).toVariant().toULongLong() != 0 ||
            result.value(QStringLiteral("dropped_frames")).toVariant().toULongLong() != 0 ||
            reason != QStringLiteral("duration_reached");
        result.insert(QStringLiteral("partial"), partial);
        result.insert(QStringLiteral("loss_reason"), partial ? reason : QString{});
        return result;
    }

    void pollTapJobs() {
        if (!session || tapJobs.empty()) return;
        for (auto it = tapJobs.begin(); it != tapJobs.end();) {
            TapJob& job = it->second;
            const auto now = std::chrono::steady_clock::now();
            if (job.epoch != projectEpoch) {
                job.epoch = projectEpoch;
                job.suppressDelivery = true;
                job.cancelRequested = true;
                job.cancelledByUser = false;
                if (job.tapId.isEmpty()) {
                    it = tapJobs.erase(it);
                    continue;
                }
                if (!job.cancelSent) {
                    try {
                        auto [accepted, cancelResponse] = rpcResult(QStringLiteral("tap.cancel"),
                            Json{{"tap_id", job.tapId.toStdString()}});
                        job.cancelAccepted = accepted;
                        if (!accepted && tapCaptureInvalidated(cancelResponse)) {
                            it = tapJobs.erase(it);
                            continue;
                        }
                    } catch (...) {}
                    job.cancelSent = true;
                }
                job.deadline = now + std::chrono::seconds(5);
                job.nextPoll = now;
            }
            if (job.tapId.isEmpty()) {
                if (job.cancelRequested) {
                    if (job.cancelledByUser && !job.suppressDelivery)
                        postTapCancelled(job.requestId, job.epoch);
                    it = tapJobs.erase(it);
                    continue;
                }
                if (now >= job.preparationDeadline) {
                    if (!job.suppressDelivery)
                        postTapError(job.requestId, job.epoch,
                            QStringLiteral("Live图编译等待超时；未开始采样"));
                    it = tapJobs.erase(it);
                    continue;
                }
                if (now < job.nextPoll) {
                    ++it;
                    continue;
                }
                job.nextPoll = now + std::chrono::milliseconds(100);
                try {
                    if (!audioAvailable || !live || !session->hasLiveTapInspector() ||
                        live->stats().pipewire.state != divisi::PipeWireState::streaming) {
                        if (!job.suppressDelivery)
                            postTapError(job.requestId, job.epoch,
                                QStringLiteral("PipeWire输出在采样开始前不可用"));
                        it = tapJobs.erase(it);
                        continue;
                    }
                    if (pathString(session->projectRoot()) != job.projectRoot) {
                        if (!job.suppressDelivery)
                            postTapError(job.requestId, job.epoch,
                                QStringLiteral("采样工程已变化；未开始采样"));
                        it = tapJobs.erase(it);
                        continue;
                    }
                    const auto branches = session->branches(client);
                    const auto target = std::find_if(branches.begin(), branches.end(),
                        [&](const divisi::BranchSnapshot& item) {
                            return item.name == job.branch.toStdString();
                        });
                    if (target == branches.end() ||
                        target->headRevision != job.revision.toStdString()) {
                        if (!job.suppressDelivery)
                            postTapError(job.requestId, job.epoch,
                                QStringLiteral("采样目标版本已变化；请重新选择"));
                        it = tapJobs.erase(it);
                        continue;
                    }
                    const auto service = session->state(client);
                    const auto graph = live->graph_status();
                    const bool activeMatches = graph.activeProjectId == service.projectId &&
                        graph.activeBranch == job.branch.toStdString() &&
                        graph.activeRevision == job.revision.toStdString();
                    const bool requestedMatches = graph.requestedProjectId == service.projectId &&
                        graph.requestedBranch == job.branch.toStdString() &&
                        graph.requestedRevision == job.revision.toStdString();
                    if (!graph.error.empty() && !graph.compiling) {
                        if (!job.suppressDelivery)
                            postTapError(job.requestId, job.epoch, qString(graph.error));
                        it = tapJobs.erase(it);
                        continue;
                    }
                    if (graph.error.empty() &&
                        ((graph.compiling && (requestedMatches || activeMatches ||
                                              graph.requestedProjectId.empty())) ||
                         graph.request == 0)) {
                        if (!job.suppressDelivery)
                            postTapProgress(job.requestId, job.epoch, 0.0,
                                            QStringLiteral("preparing"));
                        ++it;
                        continue;
                    }
                    if (graph.compiling) {
                        if (!job.suppressDelivery)
                            postTapError(job.requestId, job.epoch,
                                QStringLiteral("Live正在准备其他工程版本；未开始采样"));
                        it = tapJobs.erase(it);
                        continue;
                    }
                    if (!activeMatches || graph.request == 0 ||
                        graph.activeRequest != graph.request || !graph.error.empty()) {
                        if (!job.suppressDelivery)
                            postTapError(job.requestId, job.epoch,
                                QStringLiteral("Live实时图未在所选版本稳定；未开始采样"));
                        it = tapJobs.erase(it);
                        continue;
                    }
                    QString startError;
                    if (!startTapCapture(job, startError)) {
                        if (!job.suppressDelivery)
                            postTapError(job.requestId, job.epoch, startError);
                        it = tapJobs.erase(it);
                        continue;
                    }
                } catch (const std::exception& error) {
                    if (!job.suppressDelivery)
                        postTapError(job.requestId, job.epoch,
                            QStringLiteral("无法准备Live采样：%1")
                                .arg(QString::fromUtf8(error.what())));
                    it = tapJobs.erase(it);
                    continue;
                }
                ++it;
                continue;
            }

            if (now < job.nextPoll) {
                ++it;
                continue;
            }
            job.nextPoll = now + std::chrono::milliseconds(job.cancelRequested ? 80 : 40);
            Json response;
            try {
                response = rpc(QStringLiteral("tap.poll"),
                    Json{{"tap_id", job.tapId.toStdString()},
                         {"offset", job.offset}, {"limit", 4096}});
            } catch (...) {
                if (!job.cancelRequested) {
                    job.cancelRequested = true;
                    job.cancelError = QStringLiteral("无法读取Live采样页；正在取消");
                }
                if (job.cancelError.isEmpty())
                    job.cancelError = QStringLiteral("无法读取Live采样页；取消未能确认");
                if (!job.cancelSent) {
                    try {
                        auto [accepted, cancelResponse] = rpcResult(QStringLiteral("tap.cancel"),
                            Json{{"tap_id", job.tapId.toStdString()}});
                        job.cancelAccepted = accepted;
                        if (!accepted && tapCaptureInvalidated(cancelResponse)) {
                            if (!job.suppressDelivery)
                                postTapError(job.requestId, job.epoch,
                                    tapInvalidationMessage(cancelResponse));
                            it = tapJobs.erase(it);
                            continue;
                        }
                    } catch (...) {}
                    job.cancelSent = true;
                }
                if (++job.cancelPollFailures >= 5U) {
                    if (!job.suppressDelivery)
                        postTapError(job.requestId, job.epoch, job.cancelError);
                    it = tapJobs.erase(it);
                    continue;
                }
                ++it;
                continue;
            }
            const QString error = rpcErrorText(response);
            if (!error.isEmpty()) {
                if (tapCaptureInvalidated(response)) {
                    if (!job.suppressDelivery)
                        postTapError(job.requestId, job.epoch,
                            tapInvalidationMessage(response));
                    it = tapJobs.erase(it);
                    continue;
                }
                if (!job.cancelRequested) {
                    job.cancelRequested = true;
                    job.cancelError = safeReviewError(
                        response, QStringLiteral("Live采样已失效；正在取消"));
                } else if (job.cancelError.isEmpty()) {
                    job.cancelError = safeReviewError(
                        response, QStringLiteral("Live采样取消正在等待安全终态"));
                }
                if (!job.cancelSent) {
                    try {
                        auto [accepted, cancelResponse] = rpcResult(QStringLiteral("tap.cancel"),
                            Json{{"tap_id", job.tapId.toStdString()}});
                        job.cancelAccepted = accepted;
                        if (!accepted && tapCaptureInvalidated(cancelResponse)) {
                            if (!job.suppressDelivery)
                                postTapError(job.requestId, job.epoch,
                                    tapInvalidationMessage(cancelResponse));
                            it = tapJobs.erase(it);
                            continue;
                        }
                    } catch (...) {}
                    job.cancelSent = true;
                }
                if (++job.cancelPollFailures >= 5U) {
                    if (!job.suppressDelivery)
                        postTapError(job.requestId, job.epoch,
                            safeReviewError(response, job.cancelError));
                    it = tapJobs.erase(it);
                    continue;
                }
                ++it;
                continue;
            }
            const Json result = response.value("result", Json::object());
            job.lastPage = toQJsonObject(result);
            const std::uint64_t nextOffset = result.value("next_offset", job.offset);
            if (nextOffset < job.offset || nextOffset > 262144U) {
                if (!job.cancelRequested) {
                    job.cancelRequested = true;
                    job.cancelError = QStringLiteral("Live采样页游标无效；正在取消");
                    job.deadline = now + std::chrono::seconds(5);
                    if (!job.cancelSent) {
                        try {
                            auto [accepted, cancelResponse] = rpcResult(QStringLiteral("tap.cancel"),
                                Json{{"tap_id", job.tapId.toStdString()}});
                            job.cancelAccepted = accepted;
                            if (!accepted && tapCaptureInvalidated(cancelResponse)) {
                                if (!job.suppressDelivery)
                                    postTapError(job.requestId, job.epoch,
                                        tapInvalidationMessage(cancelResponse));
                                it = tapJobs.erase(it);
                                continue;
                            }
                        } catch (...) {}
                        job.cancelSent = true;
                    }
                }
                if (job.cancelError.isEmpty())
                    job.cancelError = QStringLiteral("Live采样页无效；取消未能确认");
                if (++job.cancelPollFailures >= 5U) {
                    if (!job.suppressDelivery)
                        postTapError(job.requestId, job.epoch, job.cancelError);
                    it = tapJobs.erase(it);
                    continue;
                }
                ++it;
                continue;
            }
            job.offset = nextOffset;
            job.cancelPollFailures = 0;
            const std::string state = result.value("state", std::string{});
            const std::uint64_t captured = result.value("captured_frames", std::uint64_t{});
            const bool done = result.value("done", false);
            const bool terminal = state == "complete" || state == "cancelled" || state == "failed";
            if (!job.captureClockStarted && (state == "capturing" || captured > 0)) {
                job.captureClockStarted = true;
                job.deadline = now + std::chrono::milliseconds(job.durationMs) +
                    std::chrono::seconds(5);
            }
            if (!job.cancelRequested && !terminal &&
                ((!job.captureClockStarted && now >= job.preparationDeadline) ||
                 (job.captureClockStarted && now >= job.deadline))) {
                job.cancelRequested = true;
                job.cancelError = job.captureClockStarted
                    ? QStringLiteral("Live采样超时；正在等待安全取消")
                    : QStringLiteral("Live采样准备超时；正在等待安全取消");
                job.deadline = now + std::chrono::seconds(5);
                if (!job.cancelSent) {
                    try {
                        auto [accepted, cancelResponse] = rpcResult(QStringLiteral("tap.cancel"),
                            Json{{"tap_id", job.tapId.toStdString()}});
                        job.cancelAccepted = accepted;
                        if (!accepted && tapCaptureInvalidated(cancelResponse)) {
                            if (!job.suppressDelivery)
                                postTapError(job.requestId, job.epoch,
                                    tapInvalidationMessage(cancelResponse));
                            it = tapJobs.erase(it);
                            continue;
                        }
                    } catch (...) {}
                    job.cancelSent = true;
                }
            }
            if (job.cancelRequested && !terminal && now >= job.deadline) {
                if (job.cancelError.isEmpty())
                    job.cancelError = QStringLiteral("Live采样取消未能在安全期限内结束");
                if (!job.suppressDelivery)
                    postTapError(job.requestId, job.epoch, job.cancelError);
                it = tapJobs.erase(it);
                continue;
            }
            if (!job.cancelRequested && !job.suppressDelivery &&
                result.contains("samples") && result["samples"].is_array())
                retainTapSamples(job, toQJsonArray(result["samples"]));
            if (terminal && done && job.offset == captured) {
                if (!job.suppressDelivery) {
                    if (!job.cancelError.isEmpty())
                        postTapError(job.requestId, job.epoch, job.cancelError);
                    else if (job.cancelledByUser || state == "cancelled")
                        postTapCancelled(job.requestId, job.epoch);
                    else if (state == "failed")
                        postTapError(job.requestId, job.epoch,
                            QStringLiteral("Live采样失败：%1").arg(
                                qString(result.value("end_reason", std::string{"failed"}))));
                    else
                        postTapResult(job.requestId, job.epoch, tapResultProjection(job));
                }
                it = tapJobs.erase(it);
                continue;
            }
            if (!job.cancelRequested && !job.suppressDelivery) {
                const double progress = result.value("requested_frames", std::uint64_t{}) == 0 ? 0.0
                    : std::clamp(static_cast<double>(captured) /
                        static_cast<double>(result.value("requested_frames", std::uint64_t{})),
                        0.0, 1.0);
                postTapProgress(job.requestId, job.epoch, progress, qString(state));
            }
            ++it;
        }
    }
    void postReviewImage(std::function<void(QImage, QString)> completion,
                         QImage image, QString error, std::uint64_t expectedEpoch,
                         const QString& expectedRoot) {
        if (!owner || owner->shuttingDown_.load(std::memory_order_acquire) || !completion) return;
        const QPointer<StudioController> guard(owner);
        QMetaObject::invokeMethod(owner,
            [guard, completion = std::move(completion), image = std::move(image),
             error = std::move(error), expectedEpoch, root = expectedRoot]() mutable {
                if (!guard || guard->shuttingDown_.load(std::memory_order_acquire) ||
                    !completion) return;
                if (guard->projectEpoch() != expectedEpoch ||
                    (!root.isEmpty() && guard->projectPath() != root)) {
                    completion({}, QStringLiteral("图像请求已过期"));
                    return;
                }
                if (guard->reviewBlind_.load(std::memory_order_acquire)) {
                    completion({}, QStringLiteral("盲听期间图像不可用"));
                    return;
                }
                completion(std::move(image), std::move(error));
            }, Qt::QueuedConnection);
    }


    void fetchReviewImage(const QString& jobId, const QString& artifactId,
                          std::uint64_t requestEpoch,
                          std::function<void(QImage, QString)> completion) {
        if (!completion) return;
        const QString requestRoot = session ? pathString(session->projectRoot()) : QString{};
        const auto failImage = [&](QString message) {
            postReviewImage(std::move(completion), {}, std::move(message),
                            requestEpoch, requestRoot);
        };
        if (requestEpoch != projectEpoch) {
            failImage(QStringLiteral("图像请求已过期"));
            return;
        }
        if (!session || owner->reviewBlind_.load(std::memory_order_acquire)) {
            failImage(QStringLiteral("当前状态不允许读取分析图像"));
            return;
        }
        ReviewJob* job = nullptr;
        for (auto& [requestId, candidate] : reviewJobs) {
            (void)requestId;
            if (candidate.providerJobId == jobId) {
                job = &candidate;
                break;
            }
        }
        if (!job || !job->completed || job->epoch != projectEpoch ||
            std::chrono::steady_clock::now() >= job->artifactExpiry ||
            job->projectRoot != pathString(session->projectRoot())) {
            failImage(QStringLiteral("分析图像已过期或不再属于当前工程"));
            return;
        }
        const auto descriptor = job->artifacts.find(artifactId.toStdString());
        if (descriptor == job->artifacts.end() ||
            !descriptor->second.mimeType.startsWith(QStringLiteral("image/"))) {
            failImage(QStringLiteral("图像工件未登记于此分析任务"));
            return;
        }
        const QString cacheKey = jobId + QLatin1Char('|') + artifactId;
        const auto cached = reviewImageCache.find(cacheKey.toStdString());
        if (cached != reviewImageCache.end() &&
            cached->second.projectRoot == job->projectRoot &&
            cached->second.expires > std::chrono::steady_clock::now()) {
            postReviewImage(std::move(completion), cached->second.image, {},
                            job->epoch, job->projectRoot);
            return;
        }
        const ReviewArtifact artifact = descriptor->second;
        if (artifact.byteCount == 0 || artifact.byteCount > 64ULL * 1024ULL * 1024ULL ||
            artifact.width < 0 || artifact.height < 0 ||
            artifact.width > 4096 || artifact.height > 4096 ||
            (artifact.width > 0 && artifact.height > 0 &&
             static_cast<std::uint64_t>(artifact.width) *
                 static_cast<std::uint64_t>(artifact.height) > 16'000'000ULL)) {
            failImage(QStringLiteral("图像工件超过宿主安全读取范围"));
            return;
        }
        QByteArray bytes;
        bytes.reserve(static_cast<qsizetype>(artifact.byteCount));
        QCryptographicHash hash(QCryptographicHash::Sha256);
        std::uint64_t offset = 0;
        while (offset < artifact.byteCount) {
            const std::uint64_t wanted = std::min<std::uint64_t>(
                524288ULL, artifact.byteCount - offset);
            Json response;
            try {
                response = rpc(QStringLiteral("media.chunk"), Json{
                    {"job_id", job->providerJobId.toStdString()},
                    {"artifact_id", artifactId.toStdString()},
                    {"offset", offset},
                    {"max_bytes", wanted},
                });
            } catch (...) {
                failImage(QStringLiteral("无法读取已授权图像数据"));
                return;
            }
            if (!rpcErrorText(response).isEmpty()) {
                failImage(safeReviewError(response, QStringLiteral("图像工件读取失败或已过期")));
                return;
            }
            const Json chunk = response.value("result", Json::object());
            if (chunk.value("job_id", std::string{}) != job->providerJobId.toStdString() ||
                chunk.value("artifact_id", std::string{}) != artifactId.toStdString() ||
                chunk.value("offset", std::uint64_t{}) != offset ||
                chunk.value("total_bytes", std::uint64_t{}) != artifact.byteCount ||
                chunk.value("sha256", std::string{}) != artifact.sha256.toStdString() ||
                chunk.value("mime_type", std::string{}) != artifact.mimeType.toStdString()) {
                failImage(QStringLiteral("图像分块元数据与登记工件不匹配"));
                return;
            }
            const std::string encodedText = chunk.value("data_base64", std::string{});
            if (encodedText.size() > 700000U) {
                failImage(QStringLiteral("图像分块编码超过安全范围"));
                return;
            }
            const QByteArray encoded(encodedText.data(),
                                     static_cast<qsizetype>(encodedText.size()));
            const auto decoded = QByteArray::fromBase64Encoding(
                encoded, QByteArray::AbortOnBase64DecodingErrors);
            if (!decoded) {
                failImage(QStringLiteral("图像分块不是有效的Base64数据"));
                return;
            }
            const QByteArray part = decoded.decoded;
            if (part.isEmpty() || static_cast<std::uint64_t>(part.size()) > wanted ||
                bytes.size() > static_cast<qsizetype>(artifact.byteCount) - part.size()) {
                failImage(QStringLiteral("图像分块长度超出登记范围"));
                return;
            }
            hash.addData(part);
            bytes.append(part);
            const std::uint64_t nextOffset = chunk.value("next_offset", offset);
            const bool done = chunk.value("done", false);
            if (nextOffset != offset + static_cast<std::uint64_t>(part.size()) ||
                nextOffset <= offset || nextOffset > artifact.byteCount ||
                (done && nextOffset != artifact.byteCount)) {
                failImage(QStringLiteral("图像分块游标无效"));
                return;
            }
            offset = nextOffset;
        }
        if (static_cast<std::uint64_t>(bytes.size()) != artifact.byteCount ||
            QString::fromLatin1(hash.result().toHex()) != artifact.sha256.toLower()) {
            failImage(QStringLiteral("图像工件SHA-256校验失败"));
            return;
        }
        QBuffer buffer(&bytes);
        if (!buffer.open(QIODevice::ReadOnly)) {
            failImage(QStringLiteral("无法打开图像解码缓冲区"));
            return;
        }
        QImageReader reader(&buffer);
        reader.setDecideFormatFromContent(true);
        const QSize size = reader.size();
        if (!size.isValid() || size.width() <= 0 || size.height() <= 0 ||
            size.width() > 4096 || size.height() > 4096 ||
            static_cast<std::uint64_t>(size.width()) *
                static_cast<std::uint64_t>(size.height()) > 16'000'000ULL ||
            (artifact.width > 0 && artifact.width != size.width()) ||
            (artifact.height > 0 && artifact.height != size.height())) {
            failImage(QStringLiteral("图像尺寸与安全限制或工件元数据不匹配"));
            return;
        }
        QImage image = reader.read();
        if (image.isNull()) {
            failImage(QStringLiteral("无法解码已授权图像工件"));
            return;
        }
        if (owner->reviewBlind_.load(std::memory_order_acquire)) {
            failImage(QStringLiteral("盲听期间图像不可用"));
            return;
        }
        const std::size_t imageBytes = static_cast<std::size_t>(image.sizeInBytes());
        const auto previousCache = reviewImageCache.find(cacheKey.toStdString());
        if (previousCache != reviewImageCache.end()) {
            reviewImageCacheBytes = reviewImageCacheBytes > previousCache->second.bytes
                ? reviewImageCacheBytes - previousCache->second.bytes : 0;
        }
        reviewImageCacheBytes += imageBytes;
        reviewImageCache.insert_or_assign(cacheKey.toStdString(), ImageCacheEntry{
            image, job->projectRoot, job->artifactExpiry, imageBytes});
        while (reviewImageCache.size() > 32U ||
               reviewImageCacheBytes > 128ULL * 1024ULL * 1024ULL) {
            auto oldest = reviewImageCache.begin();
            if (oldest == reviewImageCache.end()) break;
            reviewImageCacheBytes = reviewImageCacheBytes > oldest->second.bytes
                ? reviewImageCacheBytes - oldest->second.bytes : 0;
            reviewImageCache.erase(oldest);
        }
        postReviewImage(std::move(completion), std::move(image), {},
                        job->epoch, job->projectRoot);
    }
    void fetchReviewImageSafely(const QString& jobId, const QString& artifactId,
                                std::uint64_t requestEpoch,
                                std::function<void(QImage, QString)> completion) {
        if (!completion) return;
        const QString requestRoot = session ? pathString(session->projectRoot()) : QString{};
        auto callback = std::make_shared<std::function<void(QImage, QString)>>(
            std::move(completion));
        try {
            fetchReviewImage(jobId, artifactId, requestEpoch,
                [callback](QImage image, QString error) mutable {
                    if (!*callback) return;
                    auto deliver = std::move(*callback);
                    deliver(std::move(image), std::move(error));
                });
        } catch (...) {
            if (*callback) {
                auto deliver = std::move(*callback);
                postReviewImage(std::move(deliver), {},
                                QStringLiteral("读取授权图像失败"),
                                requestEpoch, requestRoot);
            }
        }
    }


    QJsonObject auditionReportProjection(const divisi::AuditionReport& report) const {
        return {
            {QStringLiteral("requested"), report.requested},
            {QStringLiteral("transportPlaying"), report.transportPlaying},
            {QStringLiteral("audible"), report.audible},
            {QStringLiteral("matchingEnabled"), report.matchingEnabled},
            {QStringLiteral("repeating"), report.repeating},
            {QStringLiteral("selectedMember"), report.selectedMember},
            {QStringLiteral("sampleRate"), static_cast<int>(report.sampleRate)},
            {QStringLiteral("cursor"), static_cast<qint64>(std::min<std::uint64_t>(
                report.cursor, static_cast<std::uint64_t>(std::numeric_limits<qint64>::max())))},
            {QStringLiteral("appliedGain"), report.appliedGain},
            {QStringLiteral("matchGain"), report.matchGain},
            {QStringLiteral("candidatePeak"), report.candidatePeak},
            {QStringLiteral("peakAfterGain"), report.peakAfterGain},
            {QStringLiteral("additionalHeadroomDb"), report.additionalHeadroomDb},
            {QStringLiteral("remainingHeadroomDb"), report.remainingHeadroomDb},
            {QStringLiteral("fadeProgress"), report.fadeProgress},
        };
    }
    QJsonObject terminalAuditionReportProjection(
        const divisi::LiveAuditionStatus& status) const {
        QJsonObject report = auditionReportProjection(status.report);
        report.insert(QStringLiteral("terminal"), true);
        report.insert(QStringLiteral("reportSequence"), static_cast<qint64>(
            std::min<std::uint64_t>(status.reportSequence,
                static_cast<std::uint64_t>(std::numeric_limits<qint64>::max()))));
        return report;
    }

    ReviewJob* reviewJobForProviderId(const QString& providerJobId) {
        for (auto& [requestId, job] : reviewJobs) {
            (void)requestId;
            if (job.providerJobId == providerJobId) return &job;
        }
        return nullptr;
    }

    ReviewJob* reviewJobForGroupId(const QString& groupId) {
        for (auto& [requestId, job] : reviewJobs) {
            (void)requestId;
            if (job.method == QStringLiteral("compare") &&
                job.groupId == groupId && job.completed) return &job;
        }
        return nullptr;
    }

    void publishMainAudibleIdentity() {
        if (!live || !session || !audioAvailable ||
            live->stats().pipewire.state != divisi::PipeWireState::streaming ||
            live->transport().state != divisi::LiveTransportSnapshot::State::playing) {
            postAudibleIdentity({}, {}, projectEpoch);
            return;
        }
        const divisi::LiveGraphStatus graph = live->graph_status();
        const auto service = session->state(client);
        if (graph.activeProjectId != service.projectId ||
            graph.activeBranch.empty() || graph.activeRevision.empty()) {
            postAudibleIdentity({}, {}, projectEpoch);
            return;
        }
        postAudibleIdentity(qString(graph.activeBranch), qString(graph.activeRevision),
                            projectEpoch);
    }

    void pollAuditionStatus() {
        if (!live) {
            postAudibleIdentity({}, {}, projectEpoch);
            return;
        }
        const divisi::LiveAuditionStatus status = live->audition_status();
        if (!auditionLease) {
            publishMainAudibleIdentity();
            return;
        }
        AuditionLease& lease = *auditionLease;
        const bool oldForProject = lease.epoch != projectEpoch;
        if (oldForProject && status.groupId.empty() && !lease.stopRequested) {
            lease.stopRequested = true;
            lease.stopFenceSequence = lease.startFenceSequence;
        }
        const bool groupMatches = status.groupId == lease.groupId.toStdString();
        const bool clearedByProjectStop =
            oldForProject && status.groupId.empty() && lease.stopRequested;
        const auto& report = status.report;
        const bool freshLeaseReport = groupMatches &&
            status.reportSequence > lease.startFenceSequence;
        const bool terminalAfterStop = (groupMatches || clearedByProjectStop) &&
            lease.stopRequested && status.reportSequence > lease.stopFenceSequence &&
            !report.requested && !report.audible && report.fadeProgress >= 1.0F;
        const bool naturalCompletion = freshLeaseReport && !lease.stopRequested &&
            !report.repeating && !report.requested && !report.audible &&
            report.fadeProgress >= 1.0F;
        if (terminalAfterStop || naturalCompletion) {
            postMonitorReport(lease.groupId, lease.epoch,
                              terminalAuditionReportProjection(status));
            const bool retiringLease = lease.epoch != projectEpoch;
            auditionLease.reset();
            postAudibleIdentity({}, {}, projectEpoch);
            if (!retiringLease) publishMainAudibleIdentity();
            return;
        }
        if (freshLeaseReport && lease.epoch == projectEpoch)
            postMonitorReport(lease.groupId, lease.epoch,
                              auditionReportProjection(report));
        if (!freshLeaseReport || lease.epoch != projectEpoch ||
            !report.audible ||
            report.fadeProgress < 1.0F || report.selectedMember < 0 ||
            static_cast<std::size_t>(report.selectedMember) >= lease.members.size()) {
            postAudibleIdentity({}, {}, projectEpoch);
            return;
        }
        const AudibleMember& member =
            lease.members[static_cast<std::size_t>(report.selectedMember)];
        if (member.branch.isEmpty() || member.revision.isEmpty())
            postAudibleIdentity({}, {}, projectEpoch);
        else
            postAudibleIdentity(member.branch, member.revision, projectEpoch);
    }

    bool startComparisonAudition(const QString& groupId, std::uint64_t epoch,
                                 int memberIndex, qint64 startFrame,
                                 bool matching, bool repeat) {
        if (epoch != projectEpoch) return false;
        if (audioRecordingActive()) {
            postMonitorError(groupId, epoch, QStringLiteral("音频录制期间不能开始 Compare 试听"));
            return false;
        }
        if (!owner) {
            postMonitorError(groupId, epoch, QStringLiteral("比较试听宿主不可用"));
            return false;
        }
        if (!session || !live || !audioAvailable ||
            live->stats().pipewire.state != divisi::PipeWireState::streaming) {
            postMonitorError(groupId, epoch, QStringLiteral("PipeWire输出当前不可用"));
            return false;
        }
        if (auditionLease) {
            postMonitorError(groupId, epoch, QStringLiteral("上一段试听仍在安全淡出"));
            return false;
        }
        ReviewJob* job = reviewJobForGroupId(groupId);
        if (!job || job->epoch != epoch || job->projectRoot != pathString(session->projectRoot()) ||
            job->providerJobId.isEmpty() ||
            !job->result.value(QStringLiteral("audition_group_available")).toBool(false)) {
            postMonitorError(groupId, epoch, QStringLiteral("比较音频组已过期或不可用"));
            return false;
        }
        const auto typedGroup = session->auditionGroup(
            job->providerJobId.toStdString(), client);
        if (!typedGroup) {
            postMonitorError(groupId, epoch, qString(typedGroup.error().message));
            return false;
        }
        const auto& group = *typedGroup;
        if (!group || group->member_count() == 0 ||
            static_cast<std::size_t>(memberIndex) >= group->member_count() ||
            startFrame < 0 || static_cast<std::uint64_t>(startFrame) >= group->frame_count()) {
            postMonitorError(groupId, epoch, QStringLiteral("比较成员或片段起点超出有效范围"));
            return false;
        }
        const auto stats = live->stats();
        if (group->sample_rate() != stats.pipewire.sample_rate) {
            postMonitorError(groupId, epoch, QStringLiteral("比较音频采样率与当前输出不匹配"));
            return false;
        }
        AuditionLease lease;
        lease.groupId = groupId;
        lease.providerJobId = job->providerJobId;
        lease.projectRoot = job->projectRoot;
        lease.kind = QStringLiteral("comparison");
        lease.epoch = epoch;
        lease.group = group;
        const QJsonArray memberMetadata = job->result.value(QStringLiteral("members")).toArray();
        lease.members.reserve(group->member_count());
        for (std::size_t index = 0; index < group->member_count(); ++index) {
            AudibleMember identity;
            if (index < static_cast<std::size_t>(memberMetadata.size())) {
                const QJsonObject item = memberMetadata.at(static_cast<qsizetype>(index)).toObject();
                identity.branch = item.value(QStringLiteral("branch")).toString();
                identity.revision = item.value(QStringLiteral("revision")).toString();
                identity.baseRevision = item.value(QStringLiteral("base_revision")).toString();
                identity.transactionId = item.value(QStringLiteral("transaction_id")).toString();
                identity.preview = item.value(QStringLiteral("preview")).toBool(false);
            }
            lease.members.push_back(std::move(identity));
        }
        lease.startFenceSequence = live->audition_status().reportSequence;
        divisi::LiveAuditionGroup liveGroup{groupId.toStdString(), group};
        if (!live->start_audition(std::move(liveGroup),
                                  static_cast<std::uint64_t>(startFrame),
                                  static_cast<std::size_t>(memberIndex), repeat, 5U)) {
            postMonitorError(groupId, epoch, QStringLiteral("Live拒绝开始试听；请确认主音频图已就绪"));
            return false;
        }
        auditionLease = std::move(lease);
        postMonitorPending(groupId, epoch, QStringLiteral("comparison"));
        if (!live->set_audition_matching(matching)) {
            const auto status = live->audition_status();
            auditionLease->stopFenceSequence = status.reportSequence;
            auditionLease->stopRequested = true;
            (void)live->stop_audition();
            postMonitorError(groupId, epoch, QStringLiteral("无法应用响度匹配设置，已请求停止试听"));
            return false;
        }
        return true;
    }

    void selectComparisonMember(const QString& groupId, std::uint64_t epoch, int member) {
        if (epoch != projectEpoch || !auditionLease ||
            auditionLease->epoch != epoch || auditionLease->groupId != groupId ||
            !live || member < 0 ||
            static_cast<std::size_t>(member) >= auditionLease->members.size()) return;
        if (!live->select_audition_member(static_cast<std::size_t>(member)))
            postMonitorError(groupId, epoch, QStringLiteral("Live无法切换到该比较成员"));
    }

    void setComparisonMatching(const QString& groupId, std::uint64_t epoch, bool enabled) {
        if (epoch != projectEpoch || !auditionLease ||
            auditionLease->epoch != epoch || auditionLease->groupId != groupId || !live) return;
        if (!live->set_audition_matching(enabled))
            postMonitorError(groupId, epoch, QStringLiteral("Live无法更改响度匹配设置"));
    }

    void setComparisonRepeating(const QString& groupId, std::uint64_t epoch, bool enabled) {
        if (epoch != projectEpoch || !auditionLease ||
            auditionLease->epoch != epoch || auditionLease->groupId != groupId || !live) return;
        if (!live->set_audition_repeat(enabled))
            postMonitorError(groupId, epoch, QStringLiteral("Live无法更改循环试听设置"));
    }

    void stopComparisonAudition(const QString& groupId, std::uint64_t epoch) {
        if (epoch != projectEpoch || !auditionLease ||
            auditionLease->epoch != epoch || auditionLease->groupId != groupId) return;
        if (!stopAuditionLease(false))
            postMonitorError(groupId, epoch, QStringLiteral("Live尚未接受停止试听命令"));
    }

    void setAuditionPaused(const QString& groupId, std::uint64_t epoch, bool paused) {
        if (epoch != projectEpoch || !auditionLease ||
            auditionLease->epoch != epoch || auditionLease->groupId != groupId || !live) return;
        if (!live->set_audition_paused(paused))
            postMonitorError(groupId, epoch, QStringLiteral("Live无法更改试听暂停状态"));
    }

    bool readReviewAudioArtifact(ReviewJob& job, const QString& artifactId,
                                 QByteArray& bytes, QString& error) {
        const auto descriptor = job.artifacts.find(artifactId.toStdString());
        if (descriptor == job.artifacts.end() ||
            !descriptor->second.mimeType.startsWith(QStringLiteral("audio/")) ||
            descriptor->second.byteCount == 0 ||
            descriptor->second.byteCount > 64ULL * 1024ULL * 1024ULL) {
            error = QStringLiteral("分析任务没有可安全读取的音频试听工件");
            return false;
        }
        const ReviewArtifact artifact = descriptor->second;
        bytes.clear();
        bytes.reserve(static_cast<qsizetype>(artifact.byteCount));
        QCryptographicHash hash(QCryptographicHash::Sha256);
        std::uint64_t offset = 0;
        while (offset < artifact.byteCount) {
            const std::uint64_t wanted = std::min<std::uint64_t>(
                524288ULL, artifact.byteCount - offset);
            Json response;
            try {
                response = rpc(QStringLiteral("media.chunk"), Json{
                    {"job_id", job.providerJobId.toStdString()},
                    {"artifact_id", artifactId.toStdString()},
                    {"offset", offset},
                    {"max_bytes", wanted},
                });
            } catch (...) {
                error = QStringLiteral("无法读取已授权音频数据");
                return false;
            }
            if (!rpcErrorText(response).isEmpty()) {
                error = safeReviewError(response, QStringLiteral("音频工件读取失败或已过期"));
                return false;
            }
            const Json chunk = response.value("result", Json::object());
            if (chunk.value("job_id", std::string{}) != job.providerJobId.toStdString() ||
                chunk.value("artifact_id", std::string{}) != artifactId.toStdString() ||
                chunk.value("offset", std::uint64_t{}) != offset ||
                chunk.value("total_bytes", std::uint64_t{}) != artifact.byteCount ||
                chunk.value("sha256", std::string{}) != artifact.sha256.toStdString() ||
                chunk.value("mime_type", std::string{}) != artifact.mimeType.toStdString()) {
                error = QStringLiteral("音频分块元数据与登记工件不匹配");
                return false;
            }
            const std::string encodedText = chunk.value("data_base64", std::string{});
            if (encodedText.size() > 700000U) {
                error = QStringLiteral("音频分块编码超过安全范围");
                return false;
            }
            const QByteArray encoded(encodedText.data(),
                                     static_cast<qsizetype>(encodedText.size()));
            const auto decoded = QByteArray::fromBase64Encoding(
                encoded, QByteArray::AbortOnBase64DecodingErrors);
            if (!decoded) {
                error = QStringLiteral("音频分块不是有效的Base64数据");
                return false;
            }
            const QByteArray part = decoded.decoded;
            if (part.isEmpty() || static_cast<std::uint64_t>(part.size()) > wanted ||
                bytes.size() > static_cast<qsizetype>(artifact.byteCount) - part.size()) {
                error = QStringLiteral("音频分块长度超出登记范围");
                return false;
            }
            hash.addData(part);
            bytes.append(part);
            const std::uint64_t nextOffset = chunk.value("next_offset", offset);
            const bool done = chunk.value("done", false);
            if (nextOffset != offset + static_cast<std::uint64_t>(part.size()) ||
                nextOffset <= offset || nextOffset > artifact.byteCount ||
                (done && nextOffset != artifact.byteCount)) {
                error = QStringLiteral("音频分块游标无效");
                return false;
            }
            offset = nextOffset;
        }
        if (static_cast<std::uint64_t>(bytes.size()) != artifact.byteCount ||
            QString::fromLatin1(hash.result().toHex()) != artifact.sha256.toLower()) {
            error = QStringLiteral("音频工件SHA-256校验失败");
            return false;
        }
        return true;
    }

    static bool decodeAuditionWav(const QByteArray& bytes, std::uint32_t& sampleRate,
                                  std::vector<divisi::Stereo>& samples, QString& error) {
        const auto u8 = [&bytes](std::size_t offset) {
            return static_cast<std::uint8_t>(bytes.at(static_cast<qsizetype>(offset)));
        };
        const auto u16 = [&u8](std::size_t offset) {
            return static_cast<std::uint16_t>(u8(offset)) |
                static_cast<std::uint16_t>(u8(offset + 1U) << 8U);
        };
        const auto u32 = [&u8](std::size_t offset) {
            return static_cast<std::uint32_t>(u8(offset)) |
                (static_cast<std::uint32_t>(u8(offset + 1U)) << 8U) |
                (static_cast<std::uint32_t>(u8(offset + 2U)) << 16U) |
                (static_cast<std::uint32_t>(u8(offset + 3U)) << 24U);
        };
        const auto tag = [&bytes](std::size_t offset, const char* value) {
            return bytes.mid(static_cast<qsizetype>(offset), 4) == QByteArray(value, 4);
        };
        if (bytes.size() < 44 || !tag(0, "RIFF") || !tag(8, "WAVE")) {
            error = QStringLiteral("试听工件不是受支持的WAV音频");
            return false;
        }
        std::uint16_t format = 0, channels = 0, bitsPerSample = 0, blockAlign = 0;
        std::uint32_t rate = 0;
        std::size_t dataOffset = 0;
        std::uint32_t dataSize = 0;
        bool haveFormat = false, haveData = false;
        const std::size_t total = static_cast<std::size_t>(bytes.size());
        for (std::size_t offset = 12; offset + 8U <= total;) {
            const std::uint32_t chunkSize = u32(offset + 4U);
            const std::size_t content = offset + 8U;
            if (chunkSize > total - content) break;
            if (tag(offset, "fmt ") && chunkSize >= 16U) {
                format = u16(content);
                channels = u16(content + 2U);
                rate = u32(content + 4U);
                blockAlign = u16(content + 12U);
                bitsPerSample = u16(content + 14U);
                haveFormat = true;
            } else if (tag(offset, "data")) {
                dataOffset = content;
                dataSize = chunkSize;
                haveData = true;
            }
            const std::size_t advance = static_cast<std::size_t>(chunkSize) +
                static_cast<std::size_t>(chunkSize & 1U);
            if (advance > total - content) break;
            offset = content + advance;
        }
        const bool supportedSamples = (format == 1U &&
            (bitsPerSample == 16U || bitsPerSample == 24U || bitsPerSample == 32U)) ||
            (format == 3U && bitsPerSample == 32U);
        if (!haveFormat || !haveData || channels != 2U ||
            rate < 8000U || rate > 96000U || !supportedSamples ||
            blockAlign != channels * (bitsPerSample / 8U) ||
            dataSize == 0U || dataSize % blockAlign != 0U) {
            error = QStringLiteral("试听WAV格式必须为双声道、8–96 kHz的PCM或float32");
            return false;
        }
        const std::uint64_t frames = dataSize / blockAlign;
        if (frames == 0 || frames > static_cast<std::uint64_t>(rate) * 30ULL ||
            dataOffset + dataSize > total) {
            error = QStringLiteral("试听WAV帧数超出30秒安全范围");
            return false;
        }
        samples.clear();
        samples.reserve(static_cast<std::size_t>(frames));
        const std::size_t bytesPerSample = bitsPerSample / 8U;
        const auto readSample = [&](std::size_t offset) -> float {
            if (format == 3U) {
                const std::uint32_t bits = u32(offset);
                return std::bit_cast<float>(bits);
            }
            if (bitsPerSample == 16U) {
                const auto value = static_cast<std::int16_t>(u16(offset));
                return static_cast<float>(value) / 32768.0F;
            }
            if (bitsPerSample == 24U) {
                std::int32_t value = static_cast<std::int32_t>(u8(offset)) |
                    (static_cast<std::int32_t>(u8(offset + 1U)) << 8U) |
                    (static_cast<std::int32_t>(u8(offset + 2U)) << 16U);
                if ((value & 0x00800000) != 0) value |= static_cast<std::int32_t>(0xff000000U);
                return static_cast<float>(value) / 8388608.0F;
            }
            const auto value = static_cast<std::int32_t>(u32(offset));
            return static_cast<float>(static_cast<double>(value) / 2147483648.0);
        };
        for (std::uint64_t frame = 0; frame < frames; ++frame) {
            const std::size_t base = dataOffset + static_cast<std::size_t>(frame) * blockAlign;
            const float left = readSample(base);
            const float right = readSample(base + bytesPerSample);
            if (!std::isfinite(left) || !std::isfinite(right)) {
                samples.clear();
                error = QStringLiteral("试听WAV包含非有限采样");
                return false;
            }
            samples.push_back({left, right});
        }
        sampleRate = rate;
        return true;
    }

    void startAnalysisAudition(const QString& providerJobId,
                               const QString& observationId, std::uint64_t epoch) {
        if (epoch != projectEpoch) return;
        if (audioRecordingActive()) {
            postMonitorError(providerJobId, epoch, QStringLiteral("音频录制期间不能开始 Analysis 试听"));
            return;
        }
        if (!owner) {
            postMonitorError(providerJobId, epoch, QStringLiteral("分析试听宿主不可用"));
            return;
        }
        if (owner->reviewBlind_.load(std::memory_order_acquire)) {
            postMonitorError(providerJobId, epoch, QStringLiteral("盲听期间分析试听不可用"));
            return;
        }
        if (!session || !live || !audioAvailable ||
            live->stats().pipewire.state != divisi::PipeWireState::streaming) {
            postMonitorError(providerJobId, epoch, QStringLiteral("PipeWire输出当前不可用"));
            return;
        }
        if (auditionLease) {
            postMonitorError(providerJobId, epoch, QStringLiteral("上一段试听仍在安全淡出"));
            return;
        }
        ReviewJob* job = reviewJobForProviderId(providerJobId);
        if (!job || !job->completed || job->epoch != epoch ||
            job->method != QStringLiteral("analyze") ||
            (!observationId.isEmpty() && job->observationId != observationId) ||
            job->projectRoot != pathString(session->projectRoot())) {
            postMonitorError(providerJobId, epoch, QStringLiteral("分析试听工件已过期或不属于当前工程"));
            return;
        }
        if (job->branch.isEmpty() || job->revision.isEmpty()) {
            postMonitorError(providerJobId, epoch,
                             QStringLiteral("分析任务缺少固定的分支或版本身份"));
            return;
        }
        QString audioArtifactId;
        for (const auto& [artifactId, artifact] : job->artifacts) {
            if (artifact.mimeType.startsWith(QStringLiteral("audio/"))) {
                audioArtifactId = QString::fromStdString(artifactId);
                break;
            }
        }
        if (audioArtifactId.isEmpty()) {
            postMonitorError(providerJobId, epoch, QStringLiteral("分析结果没有可试听的授权音频工件"));
            return;
        }
        QByteArray encodedAudio;
        QString readError;
        if (!readReviewAudioArtifact(*job, audioArtifactId, encodedAudio, readError)) {
            postMonitorError(providerJobId, epoch, readError);
            return;
        }
        std::uint32_t sampleRate = 0;
        std::vector<divisi::Stereo> pcm;
        if (!decodeAuditionWav(encodedAudio, sampleRate, pcm, readError)) {
            postMonitorError(providerJobId, epoch, readError);
            return;
        }
        if (sampleRate != live->stats().pipewire.sample_rate) {
            postMonitorError(providerJobId, epoch, QStringLiteral("试听音频采样率与当前输出不匹配"));
            return;
        }
        std::vector<divisi::AuditionMember> members;
        members.push_back({std::move(pcm), 1.0F});
        auto audioGroup = divisi::make_audition_group(sampleRate, std::move(members));
        if (!audioGroup) {
            postMonitorError(providerJobId, epoch, qString(audioGroup.error().message));
            return;
        }
        const QString& groupId = providerJobId;
        AuditionLease lease;
        lease.groupId = groupId;
        lease.providerJobId = providerJobId;
        lease.projectRoot = job->projectRoot;
        lease.kind = QStringLiteral("analysis");
        lease.epoch = epoch;
        lease.group = *audioGroup;
        // ReviewJob pins these at submission; do not substitute the current project head.
        AudibleMember audibleMember;
        audibleMember.branch = job->branch;
        audibleMember.revision = job->revision;
        lease.members.push_back(std::move(audibleMember));
        lease.startFenceSequence = live->audition_status().reportSequence;
        divisi::LiveAuditionGroup liveGroup{groupId.toStdString(), *audioGroup};
        const std::uint64_t startFrame = 0;
        if (startFrame >= (*audioGroup)->frame_count() ||
            !live->start_audition(std::move(liveGroup), startFrame, 0U, true, 5U)) {
            postMonitorError(providerJobId, epoch, QStringLiteral("Live无法开始分析结果试听"));
            return;
        }
        auditionLease = std::move(lease);
        postMonitorPending(groupId, epoch, QStringLiteral("analysis"));
        postAudibleIdentity({}, {}, projectEpoch);
    }

    void stopAnalysisAudition(const QString& providerJobId, std::uint64_t epoch) {
        if (epoch != projectEpoch || !auditionLease ||
            auditionLease->epoch != epoch || auditionLease->kind != QStringLiteral("analysis") ||
            auditionLease->providerJobId != providerJobId) return;
        if (!stopAuditionLease(false))
            postMonitorError(providerJobId, epoch, QStringLiteral("Live尚未接受停止试听命令"));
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
        const auto projectClock = clockFromJson(project);
        const auto clipStart = [&projectClock](const QJsonObject& clip) {
            if (clip.value(QStringLiteral("timebase")).toString() != QStringLiteral("absolute"))
                return quarterNotes(clip.value(QStringLiteral("start")));
            const auto anchor = unsignedJsonValue(clip.value(QStringLiteral("absolute_frame_anchor")));
            if (!anchor || !projectClock) return std::numeric_limits<double>::infinity();
            const auto time = projectClock->time_at_frame(*anchor);
            return time ? time->quarterNotes() : std::numeric_limits<double>::infinity();
        };
        std::sort(clips.begin(), clips.end(), [&clipStart](const QJsonObject& a, const QJsonObject& b) {
            const double aStart = clipStart(a);
            const double bStart = clipStart(b);
            if (aStart != bStart) return aStart < bStart;
            return a.value(QStringLiteral("id")).toString() <
                   b.value(QStringLiteral("id")).toString();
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
    QJsonArray takeStateArray() const {
        QJsonArray result;
        const auto slotsJson = [](const std::set<std::uint32_t>& inputSlots) {
            QJsonArray values;
            for (const auto slot : inputSlots) values.append(static_cast<int>(slot));
            return values;
        };
        if (activeTake) {
            const QString status = activeTake->stopRequested ? QStringLiteral("stopping")
                : activeTake->recorder ? QStringLiteral("recording") : QStringLiteral("starting");
            QJsonObject item{
                {QStringLiteral("id"), qString(activeTake->takeId)},
                {QStringLiteral("track_id"), qString(activeTake->trackId)},
                {QStringLiteral("status"), status},
                {QStringLiteral("branch"), qString(activeTake->branch)},
                {QStringLiteral("base_revision"), qString(activeTake->expectedHead)},
                {QStringLiteral("project_id"), qString(activeTake->projectId)},
                {QStringLiteral("note_count"), static_cast<qint64>(activeTake->observedNoteOns)},
                {QStringLiteral("control_count"), static_cast<qint64>(activeTake->observedControlCount)},
                {QStringLiteral("start_qn"), activeTake->startQuarterNotes
                    ? QJsonValue(*activeTake->startQuarterNotes) : QJsonValue(QJsonValue::Null)},
                {QStringLiteral("end_qn"), QJsonValue(QJsonValue::Null)},
                {QStringLiteral("reason"), activeTake->error},
                {QStringLiteral("input_slots"), slotsJson(activeTake->sourceSlots)},
                {QStringLiteral("overflowed"), activeTake->droppedEvents > 0 ||
                                               !activeTake->droppedEventsExact},
                {QStringLiteral("dropped_events"), static_cast<qint64>(activeTake->droppedEvents)},
                {QStringLiteral("rejected_events"), QJsonValue(QJsonValue::Null)},
                {QStringLiteral("partial"), activeTake->partial},
                {QStringLiteral("interrupted"), activeTake->interrupted},
                {QStringLiteral("source_terminal"), activeTake->sourceTerminated},
                {QStringLiteral("dropped_events_exact"), activeTake->droppedEventsExact},
                {QStringLiteral("loss_start_frame"), static_cast<qint64>(activeTake->lossStartFrame)},
                {QStringLiteral("loss_end_frame"), static_cast<qint64>(activeTake->lossEndFrame)},
                {QStringLiteral("loss_first_sequence"), static_cast<qint64>(activeTake->lossFirstSequence)},
                {QStringLiteral("loss_last_sequence"), static_cast<qint64>(activeTake->lossLastSequence)},
                {QStringLiteral("loss_reason"), activeTake->lossReason},
                {QStringLiteral("termination_reason"), activeTake->terminationReason},
            };
            result.append(item);
        }
        const auto timeQn = [](const Json& value) {
            if (value.is_number()) return value.get<double>();
            if (!value.is_object()) return 0.0;
            const double denominator = value.value("denominator", 1.0);
            return denominator == 0.0 ? 0.0 : value.value("numerator", 0.0) / denominator;
        };
        for (const auto& [takeId, retained] : retainedTakePlans) {
            const divisi::TakePlan& plan = retained.plan;
            QJsonValue start(QJsonValue::Null);
            QJsonValue end(QJsonValue::Null);
            for (const auto& operation : plan.operations) {
                if (!operation.is_object() || operation.value("op", std::string{}) != "clip.create") continue;
                const Json clip = operation.value("clip", Json::object());
                const double startQn = timeQn(clip.value("start", Json::object()));
                const double lengthQn = timeQn(clip.value("length", Json::object()));
                start = startQn;
                end = startQn + lengthQn;
                break;
            }
            QString status = retained.status;
            if (status.isEmpty()) {
                switch (plan.state) {
                case divisi::TakePlanState::ready: status = QStringLiteral("ready"); break;
                case divisi::TakePlanState::incomplete: status = QStringLiteral("incomplete"); break;
                case divisi::TakePlanState::empty: status = QStringLiteral("empty"); break;
                case divisi::TakePlanState::invalid: status = QStringLiteral("invalid"); break;
                }
            }
            QString reason = retained.lastError;
            if (reason.isEmpty()) reason = qString(plan.error);
            QJsonObject item{
                {QStringLiteral("id"), qString(takeId)},
                {QStringLiteral("track_id"), qString(plan.trackId)},
                {QStringLiteral("status"), status},
                {QStringLiteral("base_revision"), qString(plan.expectedHead)},
                {QStringLiteral("branch"), qString(plan.branch)},
                {QStringLiteral("overflowed"), plan.overflowed || retained.droppedEvents > 0 ||
                                               !retained.droppedEventsExact},
                {QStringLiteral("dropped_events"), static_cast<qint64>(retained.droppedEvents)},
                {QStringLiteral("rejected_events"), static_cast<qint64>(plan.rejectedEvents)},
                {QStringLiteral("partial"), retained.partial || plan.state == divisi::TakePlanState::incomplete},
                {QStringLiteral("interrupted"), retained.interrupted},
                {QStringLiteral("source_terminal"), retained.sourceTerminated},
                {QStringLiteral("dropped_events_exact"), retained.droppedEventsExact},
                {QStringLiteral("loss_start_frame"), static_cast<qint64>(retained.lossStartFrame)},
                {QStringLiteral("loss_end_frame"), static_cast<qint64>(retained.lossEndFrame)},
                {QStringLiteral("loss_first_sequence"), static_cast<qint64>(retained.lossFirstSequence)},
                {QStringLiteral("loss_last_sequence"), static_cast<qint64>(retained.lossLastSequence)},
                {QStringLiteral("loss_reason"), retained.lossReason},
                {QStringLiteral("termination_reason"), retained.terminationReason},
                {QStringLiteral("project_id"), qString(plan.projectId)},
                {QStringLiteral("note_count"), static_cast<qint64>(plan.notes.size())},
                {QStringLiteral("control_count"), static_cast<qint64>(plan.midiControls.size())},
                {QStringLiteral("start_qn"), start},
                {QStringLiteral("end_qn"), end},
                {QStringLiteral("reason"), reason},
                {QStringLiteral("input_slots"), slotsJson(retained.sourceSlots)},
                {QStringLiteral("partial_accepted"), retained.partialAccepted},
                {QStringLiteral("submission_attempted"), retained.submissionAttempted},
                {QStringLiteral("attempts"), static_cast<int>(retained.attempts)},
                {QStringLiteral("operations"), toQJsonArray(plan.operations)},
            };
            result.append(item);
        }
        return result;
    }

    void reloadAssetStatuses(std::string_view branch, std::string_view revision) {
        assetStatuses = {};
        if (!session) return;
        for (const auto& asset : session->assetStatuses(client, branch, revision)) {
            assetStatuses.append(QJsonObject{
                {QStringLiteral("asset_id"), qString(asset.assetId)},
                {QStringLiteral("sha256"), qString(asset.sha256)},
                {QStringLiteral("media_type"), qString(asset.mediaType)},
                {QStringLiteral("sample_rate"), static_cast<int>(asset.sampleRate)},
                {QStringLiteral("channels"), static_cast<int>(asset.channels)},
                {QStringLiteral("frames"), static_cast<qint64>(asset.frames)},
                {QStringLiteral("status"), qString(asset.status)},
                {QStringLiteral("message"), qString(asset.message)},
            });
        }
    }
    void invalidateStagedMergeIfStale(bool activeBranchChanged, bool activeHeadChanged,
                                      const QString& activeBranch) {
        if (!session || stagedMergeBusy || stagedMergeState.isEmpty()) return;
        bool stale = activeBranchChanged ||
            (activeHeadChanged && stagedMergeBranch == activeBranch);
        const auto headFor = [this](const QString& branch) {
            for (const auto& item : cachedBranches) {
                const QJsonObject entry = item.toObject();
                if (entry.value(QStringLiteral("name")).toString() == branch)
                    return entry.value(QStringLiteral("head_revision")).toString();
            }
            return QString{};
        };
        if (headFor(stagedMergeBranch) != stagedMergeExpectedHead) stale = true;
        const QJsonArray sources =
            stagedMergeState.value(QStringLiteral("sources")).toArray();
        for (const auto& sourceValue : sources) {
            const QJsonObject source = sourceValue.toObject();
            const QString branch = source.value(QStringLiteral("source_branch")).toString();
            const QString revision = source.value(QStringLiteral("source_revision")).toString();
            if (branch.isEmpty() || revision.isEmpty() || headFor(branch) != revision) {
                stale = true;
                break;
            }
        }
        if (stale) {
            discardStagedMergeQuietly();
            clearStagedMerge(QStringLiteral("分支切换或版本变化使合并预览失效"));
        }
    }

    QJsonObject observationStatsProjection() const {
        if (!observations) return {};
        const auto stats = observations->stats();
        return QJsonObject{
            {QStringLiteral("realtimePressure"), stats.realtimePressure},
            {QStringLiteral("configuredWorkers"), static_cast<qint64>(stats.configuredWorkers)},
            {QStringLiteral("effectiveConcurrency"), static_cast<qint64>(stats.effectiveConcurrency)},
            {QStringLiteral("queuedJobs"), static_cast<qint64>(stats.queuedJobs)},
            {QStringLiteral("activeJobs"), static_cast<qint64>(stats.activeJobs)},
            {QStringLiteral("runningJobs"), static_cast<qint64>(stats.runningJobs)},
            {QStringLiteral("pressureWaiters"), static_cast<qint64>(stats.pressureWaiters)},
            {QStringLiteral("pressureWaits"), static_cast<qint64>(stats.pressureWaits)},
            {QStringLiteral("pressureLimitedJobs"), static_cast<qint64>(stats.pressureLimitedJobs)},
        };
    }

    State captureState(bool resetSelection, bool refreshServiceState = false) {
        State state;
        state.projectEpoch = projectEpoch;
        state.loading = false;
        state.errorText = lastError;
        state.statusText = lastError.isEmpty() ? QStringLiteral("工程已就绪") : QStringLiteral("工程操作失败");
        state.resetSelection = resetSelection;
        state.loopStartQuarterNotes = loopSelectionStartQuarterNotes;
        state.loopEndQuarterNotes = loopSelectionEndQuarterNotes;
        state.parameterReadouts = {};
        state.engineStats = QJsonObject{{QStringLiteral("audio_available"), false},
                                        {QStringLiteral("pipewire_connected"), false}};
        const bool observationsAvailable = session && observations;
        const bool tapAvailable = observationsAvailable && live && audioAvailable &&
            session->hasLiveTapInspector() &&
            live->stats().pipewire.state == divisi::PipeWireState::streaming;
        state.engineStats.insert(QStringLiteral("observations_available"), observationsAvailable);
        state.engineStats.insert(QStringLiteral("media_chunk_available"), observationsAvailable);
        state.engineStats.insert(QStringLiteral("compare_available"), observationsAvailable);
        state.engineStats.insert(QStringLiteral("tap_available"), tapAvailable);
        state.engineStats.insert(QStringLiteral("observations"), observationStatsProjection());
        state.engineStats.insert(QStringLiteral("realtime_pressure"), realtimePressure);
        state.engineStats.insert(QStringLiteral("visual_refresh_backoff"), visualRefreshBackoff);
        state.engineStats.insert(QStringLiteral("callback_load_fraction"), callbackLoadFraction);
        state.engineStats.insert(QStringLiteral("pressure_high_ticks"), pressureHighTicks);
        state.engineStats.insert(QStringLiteral("pressure_low_ticks"), pressureLowTicks);
        state.trackPeaks = {};
        state.midiTakes = takeStateArray();
        state.audioRecording = audioWorkspace && audioWorkspaceAttached
            ? audioWorkspace->audioRecording() : emptyAudioRecordingState();
        state.audioBake = audioWorkspace && audioWorkspaceAttached
            ? audioWorkspace->audioBake() : emptyAudioBakeState();
        state.trackFreeze = freezeWorkspace && freezeWorkspaceAttached
            ? freezeWorkspace->trackFreeze() : emptyTrackFreezeState();
        state.liveGraphStatus = liveGraphStatusProjection();
        state.assetStatuses = assetStatuses;
        state.midiInputDevices = midiInputDevices;
        state.midiInputDeviceId = midiInputDeviceId;
        state.midiInputDeviceName = midiInputDeviceName;
        state.midiInputError = midiInputError;
        state.audioOutputDevices = audioOutputDevices;
        state.audioOutputDeviceId = audioOutputDeviceId;
        state.audioOutputError = audioOutputError;
        state.armedMidiTrackId = armedMidiTrackId;
        state.midiMonitorEnabled = midiMonitorEnabled;
        state.metronomeEnabled = metronomeEnabled;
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
        const QString previousCachedBranch = cachedBranch;
        const QString previousCachedRevision = cachedRevision;
        const bool refresh = refreshServiceState || cachedProject.isEmpty() ||
            cachedBranch != service.activeBranch || cachedRevision != service.headRevision;
        if (refresh && !previousCachedBranch.isEmpty() &&
            (previousCachedBranch != state.branchName ||
             previousCachedRevision != state.revisionId))
            cancelAllTrialJobs();
        if (refresh) {
            cachedProject = currentProject();
            const QJsonArray cachedDevices =
                cachedProject.value(QStringLiteral("devices")).toArray();
            const bool hasExternalDevice = std::any_of(
                cachedDevices.begin(), cachedDevices.end(), [](const QJsonValue& value) {
                    return value.toObject().value(QStringLiteral("kind")).toString() ==
                        QStringLiteral("external");
                });
            cachedExternalRecoveryStatus = {};
            cachedReadOnlyRecovery = false;
            if (hasExternalDevice) {
                try {
                    const divisi::Project semanticSnapshot =
                        session->snapshot(client, service.activeBranch, service.headRevision);
                    cachedExternalRecoveryStatus = externalRecoveryStatusFor(semanticSnapshot);
                    cachedReadOnlyRecovery =
                        cachedExternalRecoveryStatus.value(QStringLiteral("read_only")).toBool(false);
                } catch (const std::exception& error) {
                    cachedReadOnlyRecovery = true;
                    cachedExternalRecoveryStatus = {
                        {QStringLiteral("available"), false},
                        {QStringLiteral("read_only"), true},
                        {QStringLiteral("has_unresolved_external_devices"), true},
                        {QStringLiteral("devices"), QJsonArray{}},
                        {QStringLiteral("tracks"), QJsonArray{}},
                        {QStringLiteral("error"), QString::fromUtf8(error.what())},
                    };
                } catch (...) {
                    cachedReadOnlyRecovery = true;
                    cachedExternalRecoveryStatus = {
                        {QStringLiteral("available"), false},
                        {QStringLiteral("read_only"), true},
                        {QStringLiteral("has_unresolved_external_devices"), true},
                        {QStringLiteral("devices"), QJsonArray{}},
                        {QStringLiteral("tracks"), QJsonArray{}},
                        {QStringLiteral("error"), QStringLiteral("missing-device snapshot inspection failed")},
                    };
                }
            }
            cachedBranch = qString(service.activeBranch);
            cachedRevision = qString(service.headRevision);
            cachedCanUndo = session->canUndo(client, service.activeBranch);
            cachedCanRedo = session->canRedo(client, service.activeBranch);
            try {
                reloadAssetStatuses(service.activeBranch, service.headRevision);
            } catch (...) {
                assetStatuses = {};
            }
            cachedBranches = {};
            for (const auto& branch : session->branches(client)) {
                cachedBranches.append(QJsonObject{
                    {QStringLiteral("name"), qString(branch.name)},
                    {QStringLiteral("head_revision"), qString(branch.headRevision)},
                    {QStringLiteral("author"), qString(branch.author)},
                    {QStringLiteral("created_at_unix_ms"), static_cast<qint64>(branch.createdAtUnixMs)},
                });
            }
            invalidateStagedMergeIfStale(
                !previousCachedBranch.isEmpty() && previousCachedBranch != state.branchName,
                !previousCachedRevision.isEmpty() && previousCachedRevision != state.revisionId,
                state.branchName);
            cachedHistory = {};
            QString historyError;
            const auto [historyOk, historyResult] = rpcResult(QStringLiteral("history"),
                Json{{"branch", service.activeBranch}, {"limit", 100}}, &historyError);
            if (historyOk && historyResult.is_object() && historyResult.contains("revisions"))
                cachedHistory = toQJsonArray(historyResult.at("revisions"));
        }
        state.assetStatuses = assetStatuses;
        state.project = cachedProject;
        state.externalRecoveryStatus = cachedExternalRecoveryStatus;
        state.readOnlyRecovery = cachedReadOnlyRecovery;
        const QString jsonName = state.project.value(QStringLiteral("name")).toString();
        if (!jsonName.isEmpty()) state.projectName = jsonName;
        state.canUndo = cachedCanUndo;
        state.canRedo = cachedCanRedo;
        state.branches = cachedBranches;
        state.history = cachedHistory;
        const bool audioOutputStreaming = audioAvailable && live &&
            live->stats().pipewire.state == divisi::PipeWireState::streaming;
        const bool midiInputStreaming = midiInput &&
            midiInput->state() == divisi::MidiInputState::streaming;
        state.capabilities = QJsonObject{
            {QStringLiteral("project_service"), true},
            {QStringLiteral("history"), true},
            {QStringLiteral("branches"), true},
            {QStringLiteral("diff"), true},
            {QStringLiteral("merge"), true},
            {QStringLiteral("undo"), true},
            {QStringLiteral("redo"), true},
            {QStringLiteral("parameter_gestures"), true},
            {QStringLiteral("audio"), audioOutputStreaming},
            {QStringLiteral("midi_input"), midiInputStreaming},
            {QStringLiteral("midi_input_error"), midiInputError},
            {QStringLiteral("audio_output_error"), audioOutputError},
            {QStringLiteral("keyboard_audition"), audioOutputStreaming},
            {QStringLiteral("meters_available"), false},
            {QStringLiteral("asset_import"), true},
            {QStringLiteral("asset_waveforms"), true},
            {QStringLiteral("save_as"), true},
        };
        bool liveRevisionPending = false;
        divisi::LiveFaultDiagnostics currentFaultDiagnostics;
        if (live) {
            auto currentStats = live->stats();
            currentFaultDiagnostics = live->fault_diagnostics();
            if (currentFaultDiagnostics.total < lastEngineFaultNoticeSequence)
                lastEngineFaultNoticeSequence = 0;
            if (!currentFaultDiagnostics.recent.empty()) {
                const auto& latestFault = currentFaultDiagnostics.recent.back();
                if (latestFault.sequence > lastEngineFaultNoticeSequence) {
                    lastEngineFaultNoticeSequence = latestFault.sequence;
                    engineFaultNotice = QStringLiteral("%1 检测到 DSP 故障（代码 %2）")
                        .arg(latestFault.monitor ? QStringLiteral("Live 监听器")
                                                 : QStringLiteral("Live 引擎"))
                        .arg(static_cast<int>(latestFault.code));
                    engineFaultNoticeUntil = std::chrono::steady_clock::now() +
                                             std::chrono::seconds(5);
                }
            }
            const auto graph = live->graph_status();
            const auto graphTransport = live->transport();
            const bool requestedTargetMatches =
                graph.requestedProjectId == service.projectId &&
                graph.requestedBranch == service.activeBranch;
            liveRevisionPending =
                currentStats.pipewire.state == divisi::PipeWireState::streaming &&
                graphTransport.state == divisi::LiveTransportSnapshot::State::playing &&
                !graph.activeRevision.empty() &&
                graph.activeProjectId == service.projectId &&
                graph.activeBranch == service.activeBranch &&
                (service.headRevision != graph.activeRevision ||
                 (requestedTargetMatches && !graph.requestedRevision.empty() &&
                  graph.requestedRevision != graph.activeRevision));
            const bool activeProjectBranch = graph.activeProjectId == service.projectId &&
                graph.activeBranch == service.activeBranch && !graph.activeRevision.empty();
            const bool activeProjectGraph = activeProjectBranch &&
                graph.activeRevision == service.headRevision && graph.request != 0 &&
                graph.activeRequest == graph.request && !graph.compiling && graph.error.empty();
            const bool pipewireFailed = currentStats.pipewire.state == divisi::PipeWireState::error;
            const bool audioStreaming = audioAvailable && activeProjectBranch &&
                currentStats.pipewire.state == divisi::PipeWireState::streaming;
            state.capabilities.insert(QStringLiteral("meters_available"), audioStreaming);
            if (midiInput && midiInput->state() == divisi::MidiInputState::error) {
                midiInputError = qString(midiInput->last_error());
                if (midiInputError.isEmpty()) midiInputError = QStringLiteral("MIDI 输入设备已断开");
                if (midiMonitorEnabled) (void)live->set_midi_monitor_enabled(false);
                midiMonitorEnabled = false;
                state.midiInputError = midiInputError;
                state.midiMonitorEnabled = false;
                state.capabilities.insert(QStringLiteral("midi_input"), false);
                state.capabilities.insert(QStringLiteral("midi_input_error"), midiInputError);
                if (activeTake && !activeTake->stopRequested) {
                    activeTake->error = QStringLiteral("MIDI 输入设备已断开，录音内容不完整");
                    if (live->end_take(activeTake->numericId)) activeTake->stopRequested = true;
                }
            }
            if (pipewireFailed) {
                const QString disconnectedTakeId = activeTake ? qString(activeTake->takeId) : QString{};
                const bool disconnectedTakeWasPending =
                    activeTake && activeTake->awaitingTransportStart;
                bool disconnectedTakeRetained = false;
                audioOutputError = qString(live->pipewire_error());
                if (audioOutputError.isEmpty()) audioOutputError = QStringLiteral("音频设备不可用");
                if (midiInput) {
                    midiInput->stop();
                    midiInputError = QStringLiteral("音频输出断开，MIDI 输入已停止");
                }
                if (midiMonitorEnabled) (void)live->set_midi_monitor_enabled(false);
                if (metronomeEnabled) (void)live->set_metronome_enabled(false);
                midiMonitorEnabled = false;
                metronomeEnabled = false;
                (void)live->release_keyboard_notes();
                if (auditionLease) (void)stopAuditionLease(false);
                live->stop_pipewire();
                audioAvailable = false;
                const QString disconnectedTransportLabel = std::move(deferredTransportLabel);
                deferredTransportAction = {};
                deferredTransportLabel.clear();
                if (activeTake && activeTake->awaitingTransportStart) {
                    activeTake.reset();
                    fail(QStringLiteral("PipeWire 在录音开始前断开；MIDI Take 未开始且没有录音数据"));
                } else if (activeTake) {
                    activeTake->partial = true;
                    activeTake->interrupted = true;
                    activeTake->error = QStringLiteral("PipeWire 音频输出断开；Take 保留为不完整录音");
                    const bool finalized = live->finalize_interrupted_take(activeTake->numericId);
                    if (finalized) activeTake->stopRequested = true;
                    else activeTake->error += QStringLiteral("（Live 未能排入中断结束记录）");
                    drainTakeCapture();
                    disconnectedTakeRetained =
                        retainedTakePlans.contains(disconnectedTakeId.toStdString());
                }
                currentStats = live->stats();
                state.midiTakes = takeStateArray();
                state.capabilities.insert(QStringLiteral("audio"), false);
                state.capabilities.insert(QStringLiteral("midi_input"), false);
                state.capabilities.insert(QStringLiteral("midi_input_error"), midiInputError);
                state.capabilities.insert(QStringLiteral("audio_output_error"), audioOutputError);
                state.capabilities.insert(QStringLiteral("meters_available"), false);
                state.audioOutputError = audioOutputError;
                state.midiInputError = midiInputError;
                state.midiMonitorEnabled = false;
                state.metronomeEnabled = false;
                state.statusText = disconnectedTakeId.isEmpty()
                    ? QStringLiteral("PipeWire 音频连接已断开")
                    : disconnectedTakeRetained
                        ? QStringLiteral("PipeWire 断开；MIDI Take %1 已保留供选择").arg(disconnectedTakeId)
                        : disconnectedTakeWasPending
                            ? QStringLiteral("PipeWire 断开；MIDI Take %1 尚未开始，没有录音数据")
                                  .arg(disconnectedTakeId)
                            : QStringLiteral("PipeWire 断开；MIDI Take %1 尚未完成保留，请查看 Take 状态")
                                  .arg(disconnectedTakeId);
                if (!disconnectedTransportLabel.isEmpty())
                    state.statusText += QStringLiteral("；音频断开，未执行%1").arg(disconnectedTransportLabel);
                state.errorText = audioOutputError;
            }
            if (demoTransportPending && (!audioAvailable || pipewireFailed)) {
                demoTransportPending = false;
            } else if (demoTransportPending && !graph.error.empty()) {
                demoTransportPending = false;
            } else if (demoTransportPending && !graph.compiling &&
                       graph.activeRevision == service.headRevision) {
                const auto transport = live->transport();
                const auto* clock = clockForProject(state.project, transport.sampleRate);
                if (!clock) {
                    demoTransportPending = false;
                } else {
                    const auto startFrame = clock->frame_at_qn(64.0L);
                    const auto endFrame = clock->frame_at_qn(96.0L);
                    const bool loopMatches = transport.loop &&
                        transport.loop->startFrame == startFrame && transport.loop->endFrame == endFrame;
                    if (!loopMatches || !demoTransportRequestSent) {
                        const bool loopAccepted = live->set_musical_loop(
                            divisi::MusicalTime{64, 1}, divisi::MusicalTime{96, 1},
                            divisi::LoopMode::restartFromPreRoll);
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
            }
            if (audioStreaming) {
            const auto transport = live->transport();
            state.playing = transport.state == divisi::LiveTransportSnapshot::State::playing;
            const auto* playbackClock = clockForProject(state.project, transport.sampleRate);
            state.playheadQuarterNotes = playbackClock
                ? static_cast<double>(playbackClock->at_frame(transport.timelineFrame).qn) : 0.0;
            state.loopEnabled = transport.loop.has_value();
            state.loopStartQuarterNotes = loopSelectionStartQuarterNotes;
            state.loopEndQuarterNotes = loopSelectionEndQuarterNotes;
            if (audioStreaming) {
            QSet<QString> currentTrackIds;
            for (const auto& value : state.project.value(QStringLiteral("tracks")).toArray()) {
                const QString id = value.toObject().value(QStringLiteral("id")).toString();
                if (!id.isEmpty()) currentTrackIds.insert(id);
            }
            QJsonObject trackPeaks;
            for (const auto& meter : live->track_meters()) {
                const QString trackId = qString(meter.trackId);
                if (!currentTrackIds.contains(trackId)) continue;
                trackPeaks.insert(trackId, QJsonArray{meter.peakLeft, meter.peakRight});
                for (const auto& track : state.project.value(QStringLiteral("tracks")).toArray()) {
                    const auto object = track.toObject();
                    if (object.value(QStringLiteral("id")).toString() == trackId &&
                        object.value(QStringLiteral("kind")).toString() == QStringLiteral("master")) {
                        state.masterPeakLeft = meter.peakLeft;
                        state.masterPeakRight = meter.peakRight;
                    }
                }
            }
            state.trackPeaks = std::move(trackPeaks);
            }
            if (activeProjectGraph) {
            const QJsonObject parameterCatalog = createDeviceCatalog();
            const QChar addressSeparator(0x1f);
            QSet<QString> currentParameterAddresses;
            for (const auto& value : state.project.value(QStringLiteral("devices")).toArray()) {
                const QJsonObject device = value.toObject();
                const QString deviceId = device.value(QStringLiteral("id")).toString();
                const QString kind = device.value(QStringLiteral("kind")).toString();
                if (deviceId.isEmpty()) continue;
                const auto addKey = [&](const QString& key) {
                    if (!key.isEmpty()) currentParameterAddresses.insert(deviceId + addressSeparator + key);
                };
                for (const auto& spec : parameterCatalog.value(kind).toArray())
                    addKey(spec.toObject().value(QStringLiteral("key")).toString());
                const QJsonObject storedParameters = device.value(QStringLiteral("parameters")).toObject();
                for (const QString& key : storedParameters.keys()) addKey(key);
            }
            QJsonObject readouts;
            for (const auto& parameter : live->parameter_snapshots()) {
                if (parameter.target.branch != service.activeBranch) continue;
                const QString deviceId = qString(parameter.target.address.deviceId);
                const QString key = qString(parameter.target.address.key);
                if (!currentParameterAddresses.contains(deviceId + addressSeparator + key)) continue;
                const QString address = qString(divisi::formatParameterAddress(parameter.target.address));
                QJsonValue automationValue(QJsonValue::Null);
                if (const auto value = automationAt(
                        scheduledAutomation, deviceId, key, transport.timelineFrame))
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
            const divisi::MidiInputStats midiDeviceStats = midiInput
                ? midiInput->stats() : divisi::MidiInputStats{};
            const QString midiDeviceState = [&] {
                switch (midiDeviceStats.state) {
                case divisi::MidiInputState::connecting: return QStringLiteral("connecting");
                case divisi::MidiInputState::streaming: return QStringLiteral("streaming");
                case divisi::MidiInputState::error: return QStringLiteral("error");
                case divisi::MidiInputState::stopped: return QStringLiteral("stopped");
                }
                return QStringLiteral("unknown");
            }();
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
                    {QStringLiteral("midi_input_events"), count(currentStats.midiInputEvents)},
                    {QStringLiteral("midi_input_rejected_events"), count(currentStats.midiInputRejectedEvents)},
                    {QStringLiteral("midi_input_dropped_events"), count(currentStats.midiInputDroppedEvents)},
                    {QStringLiteral("midi_late_events"), count(currentStats.midiLateEvents)},
                    {QStringLiteral("midi_panic_releases"), count(currentStats.midiPanicReleases)},
                    {QStringLiteral("midi_active_notes"), count(currentStats.midiActiveNotes)},
                    {QStringLiteral("midi_monitor_blocks"), count(currentStats.midiMonitorBlocks)},
                    {QStringLiteral("metronome_clicks"), count(currentStats.metronomeClicks)},
                    {QStringLiteral("take_captured_events"), count(currentStats.takeCapturedEvents)},
                    {QStringLiteral("take_dropped_events"), count(currentStats.takeDroppedEvents)},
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
                    {QStringLiteral("midi_input_events"), count(previousValue(currentStats.midiInputEvents, previousLiveStats.midiInputEvents))},
                    {QStringLiteral("midi_input_rejected_events"), count(previousValue(currentStats.midiInputRejectedEvents, previousLiveStats.midiInputRejectedEvents))},
                    {QStringLiteral("midi_input_dropped_events"), count(previousValue(currentStats.midiInputDroppedEvents, previousLiveStats.midiInputDroppedEvents))},
                    {QStringLiteral("midi_late_events"), count(previousValue(currentStats.midiLateEvents, previousLiveStats.midiLateEvents))},
                    {QStringLiteral("midi_panic_releases"), count(previousValue(currentStats.midiPanicReleases, previousLiveStats.midiPanicReleases))},
                    {QStringLiteral("midi_monitor_blocks"), count(previousValue(currentStats.midiMonitorBlocks, previousLiveStats.midiMonitorBlocks))},
                    {QStringLiteral("metronome_clicks"), count(previousValue(currentStats.metronomeClicks, previousLiveStats.metronomeClicks))},
                    {QStringLiteral("take_captured_events"), count(previousValue(currentStats.takeCapturedEvents, previousLiveStats.takeCapturedEvents))},
                    {QStringLiteral("take_dropped_events"), count(previousValue(currentStats.takeDroppedEvents, previousLiveStats.takeDroppedEvents))},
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
                {QStringLiteral("take_capture_active"), currentStats.takeCaptureActive},
                {QStringLiteral("midi_input"), QJsonObject{
                    {QStringLiteral("state"), midiDeviceState},
                    {QStringLiteral("device_id"), midiInputDeviceId},
                    {QStringLiteral("source_slot"), static_cast<int>(midiInputSourceSlot)},
                    {QStringLiteral("error"), midiInputError},
                    {QStringLiteral("events"), count(midiDeviceStats.events)},
                    {QStringLiteral("rejected_events"), count(midiDeviceStats.rejected_events)},
                    {QStringLiteral("malformed_packets"), count(midiDeviceStats.malformed_packets)},
                    {QStringLiteral("unsupported_packets"), count(midiDeviceStats.unsupported_packets)},
                    {QStringLiteral("input_overflows"), count(midiDeviceStats.input_overflows)},
                    {QStringLiteral("unavailable_buffers"), count(midiDeviceStats.unavailable_buffers)},
                    {QStringLiteral("source_sample_rate"), static_cast<int>(midiDeviceStats.source_sample_rate)},
                }},
            };
            QJsonArray recentFaults;
            for (const auto& fault : currentFaultDiagnostics.recent) {
                recentFaults.append(QJsonObject{
                    {QStringLiteral("device_id"), qString(fault.deviceId)},
                    {QStringLiteral("code"), static_cast<int>(fault.code)},
                    {QStringLiteral("engine"), fault.monitor
                        ? QStringLiteral("monitor") : QStringLiteral("main")},
                    {QStringLiteral("graph_request"), count(fault.graphRequest)},
                    {QStringLiteral("sequence"), count(fault.sequence)},
                });
            }
            state.engineStats.insert(QStringLiteral("dsp_faults"), QJsonObject{
                {QStringLiteral("total"), count(currentFaultDiagnostics.total)},
                {QStringLiteral("main_queue_overflows"),
                    count(currentFaultDiagnostics.mainQueueOverflows)},
                {QStringLiteral("monitor_queue_overflows"),
                    count(currentFaultDiagnostics.monitorQueueOverflows)},
                {QStringLiteral("history_overflows"),
                    count(currentFaultDiagnostics.historyOverflows)},
                {QStringLiteral("diagnostic_drops"),
                    count(currentFaultDiagnostics.diagnosticDrops)},
                {QStringLiteral("recent"), recentFaults},
            });
            state.engineStats.insert(QStringLiteral("observations_available"),
                                     observationsAvailable);
            state.engineStats.insert(QStringLiteral("media_chunk_available"),
                                     observationsAvailable);
            state.engineStats.insert(QStringLiteral("compare_available"),
                                     observationsAvailable);
            state.engineStats.insert(QStringLiteral("tap_available"),
                observationsAvailable && session->hasLiveTapInspector() &&
                audioAvailable && currentStats.pipewire.state == divisi::PipeWireState::streaming);
            state.engineStats.insert(QStringLiteral("observations"), observationStatsProjection());
            state.engineStats.insert(QStringLiteral("realtime_pressure"), realtimePressure);
            state.engineStats.insert(QStringLiteral("visual_refresh_backoff"), visualRefreshBackoff);
            state.engineStats.insert(QStringLiteral("callback_load_fraction"), callbackLoadFraction);
            state.engineStats.insert(QStringLiteral("pressure_high_ticks"), pressureHighTicks);
            state.engineStats.insert(QStringLiteral("pressure_low_ticks"), pressureLowTicks);
            previousLiveStats = currentStats;
            havePreviousLiveStats = true;
            const bool graphTargetsCurrent =
                graph.requestedProjectId == service.projectId &&
                graph.requestedBranch == service.activeBranch &&
                graph.requestedRevision == service.headRevision;
            if (graphTargetsCurrent && graph.compiling)
                state.statusText = QStringLiteral("正在准备实时音频图…");
            else if (graphTargetsCurrent && !graph.error.empty()) {
                state.statusText = QStringLiteral("实时音频图准备失败");
                state.errorText = qString(graph.error);
            }
            if (pipewireFailed) {
                const QString detail = qString(live->pipewire_error());
                state.statusText = QStringLiteral("PipeWire 音频连接已断开");
                state.errorText = detail.isEmpty() ? QStringLiteral("音频设备不可用") : detail;
            }
        }
        const auto applyDeferredRevisionNotice = [&] {
            if (liveRevisionPending && state.errorText.isEmpty())
                state.statusText = QStringLiteral("新版本待生效 · 仍在播放先前版本，停止后可安全切换");
        };
        const auto applyPressureNotice = [&] {
            if (!realtimePressure || state.loading || activeTake || !state.errorText.isEmpty()) return;
            state.statusText = visualRefreshBackoff
                ? QStringLiteral("实时音频负载持续偏高，后台分析已受限且界面刷新已降速；建议冻结高负载轨道")
                : QStringLiteral("实时音频负载偏高，后台分析并发已受限；建议冻结高负载轨道");
        };
        const auto applyEngineFaultNotice = [&] {
            if (state.errorText.isEmpty() && !engineFaultNotice.isEmpty() &&
                std::chrono::steady_clock::now() < engineFaultNoticeUntil)
                state.statusText = engineFaultNotice;
        };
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
            applyDeferredRevisionNotice();
            applyPressureNotice();
            applyEngineFaultNotice();
            return state;
        }
        if (resetSelection || demoSelectionPending) {
            const auto [trackId, clipId] = defaultSelection(state.project);
            state.suggestedTrackId = trackId;
            state.suggestedClipId = clipId;
            state.resetSelection = true;
            demoSelectionPending = false;
        }
        applyDeferredRevisionNotice();
        applyPressureNotice();
        applyEngineFaultNotice();
        return state;
    }

    void publishState(bool resetSelection, bool refreshServiceState = false) {
        try {
            postState(captureState(resetSelection, refreshServiceState));
        } catch (const std::exception& error) {
            lastError = QString::fromUtf8(error.what());
            postStateFailure(lastError);
        } catch (...) {
            lastError = QStringLiteral("工程状态刷新失败");
            postStateFailure(lastError);
        }
    }
    void updateRealtimePressure() {
        if (!live || !audioAvailable) {
            pressureHighTicks = 0;
            pressureLowTicks = 0;
            pressureHoldTicks = 0;
            visualRefreshBackoff = false;
            if (realtimePressure) {
                realtimePressure = false;
                if (observations) observations->setRealtimePressure(false);
            }
            havePressurePreviousLiveStats = false;
            return;
        }
        const divisi::LiveStats current = live->stats();
        const bool newXrun = havePressurePreviousLiveStats
            ? (current.pipewire.xruns > pressurePreviousLiveStats.pipewire.xruns ||
               current.pipewire.callback_overruns > pressurePreviousLiveStats.pipewire.callback_overruns ||
               current.pipewire.pipewire_xruns > pressurePreviousLiveStats.pipewire.pipewire_xruns)
            : (current.pipewire.xruns != 0 || current.pipewire.callback_overruns != 0 ||
               current.pipewire.pipewire_xruns != 0);
        const bool haveBlockBudget = current.pipewire.sample_rate != 0 &&
            current.pipewire.last_block_frames != 0;
        const double blockBudgetNs = haveBlockBudget
            ? 1'000'000'000.0 * static_cast<double>(current.pipewire.last_block_frames) /
                static_cast<double>(current.pipewire.sample_rate)
            : 0.0;
        const double callbackLoad = blockBudgetNs > 0.0
            ? static_cast<double>(current.pipewire.p99_callback_ns) / blockBudgetNs : 0.0;
        callbackLoadFraction = std::isfinite(callbackLoad) ? callbackLoad : 0.0;
        const std::uint64_t scaledBlockBudget =
            static_cast<std::uint64_t>(current.pipewire.last_block_frames) * 1'000'000'000ULL;
        const std::uint64_t highThresholdDenominator =
            static_cast<std::uint64_t>(current.pipewire.sample_rate) * 5U;
        const std::uint64_t highThresholdFloorNs = haveBlockBudget
            ? (scaledBlockBudget * 4U) / highThresholdDenominator : 0U;
        const std::uint64_t lowThresholdNumerator = scaledBlockBudget * 3U;
        const std::uint64_t lowThresholdCeilNs = haveBlockBudget
            ? lowThresholdNumerator / highThresholdDenominator +
                (lowThresholdNumerator % highThresholdDenominator == 0 ? 0U : 1U)
            : 0U;
        const bool highLoad = haveBlockBudget &&
            current.pipewire.p99_callback_ns > highThresholdFloorNs;
        const bool lowLoad = haveBlockBudget &&
            current.pipewire.p99_callback_ns < lowThresholdCeilNs;
        const bool wasPressured = realtimePressure;
        if (newXrun) {
            realtimePressure = true;
            pressureHighTicks = 0;
            pressureLowTicks = 0;
        } else if (!realtimePressure) {
            pressureHighTicks = highLoad ? pressureHighTicks + 1 : 0;
            if (pressureHighTicks >= 3) {
                realtimePressure = true;
                pressureLowTicks = 0;
            }
        } else {
            pressureLowTicks = lowLoad ? pressureLowTicks + 1 : 0;
            if (pressureLowTicks >= 10) {
                realtimePressure = false;
                pressureHighTicks = 0;
                pressureLowTicks = 0;
            }
        }
        if (realtimePressure) {
            if (pressureHoldTicks < std::numeric_limits<int>::max()) ++pressureHoldTicks;
            visualRefreshBackoff = pressureHoldTicks >= 25;
        } else {
            pressureHoldTicks = 0;
            visualRefreshBackoff = false;
        }
        if (wasPressured != realtimePressure && observations)
            observations->setRealtimePressure(realtimePressure);
        pressurePreviousLiveStats = current;
        havePressurePreviousLiveStats = true;
    }

    bool shouldPublishVisualState() {
        const auto now = std::chrono::steady_clock::now();
        const auto interval = visualRefreshBackoff ? std::chrono::milliseconds(120)
                                                   : std::chrono::milliseconds(40);
        if (lastVisualPublish.time_since_epoch().count() != 0 &&
            now - lastVisualPublish < interval) return false;
        lastVisualPublish = now;
        return true;
    }

    void controlTick() {
        drainTakeCapture();
        pollReviewJobs();
        pollTapJobs();
        pollAuditionStatus();
        updateRealtimePressure();
        bool workspaceProjectChanged = false;
        bool workspaceUserVisibleChanged = false;
        if (audioWorkspace && audioWorkspaceAttached) {
            updateAudioWorkspaceContext();
            const AudioWorkspaceResult result = audioWorkspace->tick();
            updateAudioWorkspaceContext();
            workspaceProjectChanged = workspaceProjectChanged || result.projectChanged;
            workspaceUserVisibleChanged = workspaceUserVisibleChanged ||
                                          result.userVisibleChanged;
        }
        if (freezeWorkspace && freezeWorkspaceAttached) {
            updateFreezeWorkspaceContext();
            const AudioWorkspaceResult result = freezeWorkspace->tick();
            updateFreezeWorkspaceContext();
            workspaceProjectChanged = workspaceProjectChanged || result.projectChanged;
            workspaceUserVisibleChanged = workspaceUserVisibleChanged ||
                                          result.userVisibleChanged;
        }
        if (workspaceProjectChanged || workspaceUserVisibleChanged)
            publishState(false, workspaceProjectChanged);
        else if (shouldPublishVisualState())
            publishState(false);
    }

    void subscribeSession() {
        if (!session) return;
        subscription = session->subscribe([this](const divisi::SessionEvent& event) {
            if (event.kind == divisi::SessionEventKind::requestFailed &&
                !event.message.empty() &&
                (event.clientId.empty() || event.clientId == client.clientId))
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
                if (refreshProject && deferredLiveActivationPending)
                    (void)activateDeferredSessionLive();
                publishState(false, refreshProject);
            }, Qt::QueuedConnection);
        });
    }

    QString repositoryIdentity() const {
        if (!session) return {};
        const auto root = session->projectRoot();
        std::error_code error;
        auto canonical = std::filesystem::weakly_canonical(root, error);
        if (error) {
            error.clear();
            canonical = std::filesystem::absolute(root, error);
        }
        if (error) canonical = root;
        return pathString(canonical.lexically_normal());
    }

    void clearMidiArm() {
        armedMidiTrackId.clear();
        armedMidiRepositoryRoot.clear();
        midiMonitorEnabled = false;
        if (live) {
            (void)live->release_keyboard_notes();
            (void)live->set_midi_monitor_enabled(false);
        }
    }

    bool rejectProjectSwitchDuringTake(const QString& operation) {
        if (audioRecordingActive()) {
            fail(QStringLiteral("音频录制期间不能%1；请先使用录音停止操作").arg(operation));
            return true;
        }
        if (!activeTake) return false;
        const QString phase = activeTake->stopRequested ? QStringLiteral("正在结束")
            : activeTake->awaitingTransportStart ? QStringLiteral("正在等待播放启动")
            : QStringLiteral("正在录制");
        fail(QStringLiteral("MIDI Take %1；请先结束录制后再%2工程").arg(phase, operation));
        return true;
    }

    double safeFirstLoopEndQuarterNotes(const QJsonObject& project) const {
        // Four actual bars can span several meter segments.
        const auto clock = clockFromJson(project);
        if (clock) {
            try {
                const long double end = clock->qn_at_bar(5.0L);
                if (std::isfinite(end) && end > 0.0L) return static_cast<double>(end);
            } catch (...) {
            }
        }
        return 16.0;
    }

    QString resetTransportForProject(const QJsonObject& project) {
        demoTransportPending = false;
        demoTransportRequestSent = false;
        demoSeekReissued = false;
        loopSelectionStartQuarterNotes = 0.0;
        loopSelectionEndQuarterNotes = safeFirstLoopEndQuarterNotes(project);
        if (!live) return {};
        const bool stopAccepted = live->stop(false);
        const bool loopCleared = live->clear_loop();
        const bool seekAccepted = live->seek(0);
        QStringList failures;
        if (!stopAccepted) failures.append(QStringLiteral("停止旧工程走带未被实时引擎接受"));
        if (!loopCleared) failures.append(QStringLiteral("无法清除旧工程循环"));
        if (!seekAccepted) failures.append(QStringLiteral("无法将新工程定位到第 1 小节"));
        return failures.join(QStringLiteral("；"));
    }

    bool cancelTapCaptureAndDrain(TapJob& tap,
                                 std::chrono::steady_clock::time_point deadline,
                                 QString& error) {
        if (tap.tapId.isEmpty()) return true;
        tap.cancelRequested = true;
        tap.suppressDelivery = true;
        if (!tap.cancelSent) {
            try {
                auto [accepted, cancelResponse] = rpcResult(QStringLiteral("tap.cancel"),
                    Json{{"tap_id", tap.tapId.toStdString()}});
                tap.cancelAccepted = accepted;
                if (!accepted) {
                    error = tapCaptureInvalidated(cancelResponse)
                        ? tapInvalidationMessage(cancelResponse)
                        : safeReviewError(cancelResponse,
                            QStringLiteral("Live 采样取消命令未被接受"));
                    if (tapCaptureInvalidated(cancelResponse)) return true;
                }
            } catch (const std::exception& exception) {
                error = QStringLiteral("Live 采样取消命令失败：%1")
                    .arg(QString::fromUtf8(exception.what()));
            } catch (...) {
                error = QStringLiteral("Live 采样取消命令失败");
            }
            tap.cancelSent = true;
        }
        unsigned pollFailures = 0;
        while (std::chrono::steady_clock::now() < deadline) {
            Json response;
            try {
                response = rpc(QStringLiteral("tap.poll"),
                    Json{{"tap_id", tap.tapId.toStdString()},
                         {"offset", tap.offset}, {"limit", 4096}});
            } catch (const std::exception& exception) {
                error = QStringLiteral("无法确认 Live 采样已释放：%1")
                    .arg(QString::fromUtf8(exception.what()));
                if (++pollFailures >= 5U) return tap.cancelAccepted;
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                continue;
            }
            if (!rpcErrorText(response).isEmpty()) {
                error = tapCaptureInvalidated(response)
                    ? tapInvalidationMessage(response)
                    : safeReviewError(response,
                        QStringLiteral("Live 采样取消尚未达到终态"));
                if (tapCaptureInvalidated(response)) return true;
                if (++pollFailures >= 5U) return tap.cancelAccepted;
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                continue;
            }
            pollFailures = 0;
            const Json page = response.value("result", Json::object());
            const std::uint64_t nextOffset = page.value("next_offset", tap.offset);
            const std::uint64_t capturedFrames = page.value("captured_frames", std::uint64_t{});
            const std::string state = page.value("state", std::string{});
            const bool done = page.value("done", false);
            if (nextOffset < tap.offset || nextOffset > 262144U) {
                error = QStringLiteral("Live 采样取消页游标无效");
                return tap.cancelAccepted;
            }
            tap.offset = nextOffset;
            const bool terminal = state == "cancelled" || state == "complete" ||
                                  state == "failed";
            if (terminal && done && tap.offset == capturedFrames) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        error = QStringLiteral("Live 采样仍在安全取消；工程切换将由 Live/Session 负责清理");
        return tap.cancelAccepted;
    }

    QString cancelOldReviewWork() {
        const auto drainDeadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(5);
        if (session) {
            for (const auto& [key, job] : reviewJobs) {
                (void)key;
                if (job.completed || job.observationId.isEmpty()) continue;
                try {
                    (void)rpcResult(QStringLiteral("observation.cancel"),
                        Json{{"observation_id", job.observationId.toStdString()}});
                } catch (...) {}
            }
            for (auto it = tapJobs.begin(); it != tapJobs.end();) {
                TapJob& tap = it->second;
                tap.suppressDelivery = true;
                tap.cancelledByUser = false;
                tap.cancelRequested = true;
                if (tap.tapId.isEmpty()) {
                    it = tapJobs.erase(it);
                    continue;
                }
                QString error;
                if (!cancelTapCaptureAndDrain(tap, drainDeadline, error)) {
                    tap.cancelError = error;
                    for (auto remaining = it; remaining != tapJobs.end(); ++remaining) {
                        TapJob& pending = remaining->second;
                        pending.epoch = projectEpoch;
                        pending.suppressDelivery = true;
                        pending.cancelledByUser = false;
                        pending.cancelRequested = true;
                        if (!pending.tapId.isEmpty() && !pending.cancelSent) {
                            try {
                                auto [accepted, cancelResponse] = rpcResult(QStringLiteral("tap.cancel"),
                                    Json{{"tap_id", pending.tapId.toStdString()}});
                                pending.cancelAccepted = accepted;
                                if (!accepted && tapCaptureInvalidated(cancelResponse))
                                    pending.cancelError = safeReviewError(
                                        cancelResponse, QStringLiteral("Live采样已失效"));
                            } catch (...) {}
                            pending.cancelSent = true;
                        }
                    }
                    reviewJobs.clear();
                    reviewImageCache.clear();
                    reviewImageCacheBytes = 0;
                    return error;
                }
                it = tapJobs.erase(it);
            }
        }
        reviewJobs.clear();
        tapJobs.clear();
        reviewImageCache.clear();
        reviewImageCacheBytes = 0;
        return {};
    }

    bool stopAuditionLease(bool waitForFade) {
        if (!auditionLease) return true;
        if (!live) {
            const QString groupId = auditionLease->groupId;
            const std::uint64_t epoch = auditionLease->epoch;
            postMonitorTerminalUnavailable(groupId, epoch, QStringLiteral("host_shutdown"));
            auditionLease.reset();
            return true;
        }

        const auto outputStreaming = [this] {
            return audioAvailable &&
                live->stats().pipewire.state == divisi::PipeWireState::streaming;
        };
        LiveAuditionStatus status = live->audition_status();
        const QString groupId = auditionLease->groupId;
        const std::uint64_t epoch = auditionLease->epoch;
        const bool oldForProject = epoch != projectEpoch;
        bool groupMatches = status.groupId == groupId.toStdString();
        bool groupClearedForProject = oldForProject && status.groupId.empty();
        if (!auditionLease->stopRequested) {
            if (!groupMatches && !groupClearedForProject && outputStreaming()) return false;
            if (groupClearedForProject) {
                // Live already queued its project-change stop and cleared the public group id.
                auditionLease->stopFenceSequence = auditionLease->startFenceSequence;
                auditionLease->stopRequested = true;
            } else {
                auditionLease->stopFenceSequence = status.reportSequence;
                auditionLease->stopRequested = true;
                if (groupMatches && !live->stop_audition()) {
                    status = live->audition_status();
                    groupMatches = status.groupId == groupId.toStdString();
                    groupClearedForProject = oldForProject && status.groupId.empty();
                    const bool terminalNow = (groupMatches || groupClearedForProject) &&
                        status.reportSequence > auditionLease->stopFenceSequence &&
                        !status.report.requested && !status.report.audible &&
                        status.report.fadeProgress >= 1.0F;
                    if (terminalNow) {
                        postMonitorReport(groupId, epoch,
                                          terminalAuditionReportProjection(status));
                        auditionLease.reset();
                        postAudibleIdentity({}, {}, projectEpoch);
                        return true;
                    }
                    if (outputStreaming()) return false;
                }
            }
        }
        if (!outputStreaming()) {
            postMonitorTerminalUnavailable(groupId, epoch,
                                           QStringLiteral("output_unavailable"));
            auditionLease.reset();
            postAudibleIdentity({}, {}, projectEpoch);
            return true;
        }
        if (!waitForFade) return true;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        while (std::chrono::steady_clock::now() < deadline) {
            status = live->audition_status();
            groupMatches = status.groupId == groupId.toStdString();
            groupClearedForProject = oldForProject && status.groupId.empty();
            if ((groupMatches || groupClearedForProject) &&
                status.reportSequence > auditionLease->stopFenceSequence &&
                !status.report.requested && !status.report.audible &&
                status.report.fadeProgress >= 1.0F) {
                postMonitorReport(groupId, epoch, terminalAuditionReportProjection(status));
                auditionLease.reset();
                postAudibleIdentity({}, {}, projectEpoch);
                return true;
            }
            if (!outputStreaming()) {
                postMonitorTerminalUnavailable(groupId, epoch,
                                               QStringLiteral("output_unavailable"));
                auditionLease.reset();
                postAudibleIdentity({}, {}, projectEpoch);
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return false;
    }

    bool stopAuditionForProjectReplacement() {
        return stopAuditionLease(true);
    }
    QString activateDeferredSessionLive(std::string_view expectedBranch = {},
                                        std::string_view expectedRevision = {}) {
        if (!session) return QStringLiteral("工程服务当前不可用");
        if (!live) {
            deferredLiveActivationPending = true;
            deferredLiveActivationError = QStringLiteral("Live音频引擎不可用");
            lastError = QStringLiteral("工程已加载并可编辑；Live音频引擎不可用");
            return lastError;
        }
        divisi::SessionResult result;
        try {
            result = session->activateDeferredLivePublication(client);
        } catch (const std::exception& error) {
            result.code = "LIVE_PUBLICATION_FAILED";
            result.message = error.what();
        } catch (...) {
            result.code = "LIVE_PUBLICATION_FAILED";
            result.message = "Live initial publication failed";
        }
        if (!result.ok) {
            deferredLiveActivationPending = true;
            deferredLiveActivationError = errorMessage(result);
            lastError = QStringLiteral("工程已加载并可编辑；Live图未能激活，可修复素材后重试：%1")
                .arg(deferredLiveActivationError);
            return lastError;
        }
        const divisi::SessionState active = session->state(client);
        const bool sessionIdentityMatches =
            result.branch == active.activeBranch &&
            result.revisionId == active.headRevision;
        const bool requiredIdentityMatches =
            (expectedBranch.empty() || result.branch == expectedBranch) &&
            (expectedRevision.empty() || result.revisionId == expectedRevision);
        if (!sessionIdentityMatches || !requiredIdentityMatches) {
            deferredLiveActivationPending = true;
            deferredLiveActivationError =
                QStringLiteral("Session激活的分支/版本与已验证目标不一致");
            lastError = QStringLiteral("工程服务可继续编辑，但拒绝发布不匹配的Live版本");
            return lastError;
        }
        if (options.audio && !audioAvailable)
            startAudioIfRequested(false);
        deferredLiveActivationPending = false;
        deferredLiveActivationError.clear();
        if (lastError.startsWith(QStringLiteral("工程已加载并可编辑；Live")) ||
            lastError.startsWith(QStringLiteral("工程服务可继续编辑，但拒绝发布")))
            lastError.clear();
        return {};
    }

    QString replaceSession(std::unique_ptr<divisi::Session> candidate,
                           std::shared_ptr<divisi::IndependentObservationProvider> candidateObservations,
                           bool resetSelection) {
        if (!candidate) return QStringLiteral("候选工程服务为空");
        if (audioRecordingActive())
            return QStringLiteral("音频录制期间不能替换工程；请先使用录音停止操作");
        bool sameContent = false;
        std::filesystem::path previousRoot;
        const std::filesystem::path incomingRoot = candidate->projectRoot();
        if (session) {
            previousRoot = session->projectRoot();
            try {
                const auto previous = session->state(client);
                const auto incoming = candidate->state(client);
                if (previous.activeBranch == incoming.activeBranch &&
                    previous.headRevision == incoming.headRevision) {
                    const auto previousProject = session->snapshot(
                        client, previous.activeBranch, previous.headRevision);
                    const auto incomingProject = candidate->snapshot(
                        client, incoming.activeBranch, incoming.headRevision);
                    sameContent = previousProject.id == incomingProject.id;
                }
            } catch (...) {
                sameContent = false;
            }
        }
        const bool rootChanged = !session ||
            previousRoot.lexically_normal() != incomingRoot.lexically_normal();
        if (!candidateObservations)
            candidateObservations = std::make_shared<divisi::IndependentObservationProvider>();
        if (rootChanged) {
            const std::uint64_t nextEpoch = session ? projectEpoch + 1U : projectEpoch;
            if (nextEpoch == 0 || (session && nextEpoch <= projectEpoch)) {
                candidateObservations->shutdown();
                return QStringLiteral("工程 epoch 已耗尽，拒绝切换工程");
            }
            const std::optional<std::vector<std::pair<QString, bool>>> prepared = owner
                ? owner->prepareProjectReplacement(nextEpoch, session != nullptr)
                : std::optional<std::vector<std::pair<QString, bool>>>{
                      std::vector<std::pair<QString, bool>>{}};
            if (!prepared) {
                candidateObservations->shutdown();
                return QStringLiteral("工程切换已因宿主关闭而取消");
            }
            const auto& releaseClients = *prepared;
            cancelAllTrialJobs();
            projectEpoch = nextEpoch;
            discardStagedMergeQuietly();
            clearStagedMerge();
            if (session) {
                const QString tapDrainError = cancelOldReviewWork();
                if (!tapDrainError.isEmpty()) {
                    (void)stopAuditionForProjectReplacement();
                    for (const auto& cleanup : releaseClients) {
                        cleanupProjectClient(*session, cleanup);
                    }
                    candidateObservations->shutdown();
                    publishState(false, true);
                    return QStringLiteral("工程切换已阻止：%1").arg(tapDrainError);
                }
                if (!stopAuditionForProjectReplacement()) {
                    for (const auto& cleanup : releaseClients) {
                        cleanupProjectClient(*session, cleanup);
                    }
                    candidateObservations->shutdown();
                    publishState(false, true);
                    return QStringLiteral("试听仍在淡出；已取消工程切换以避免旧音频继续播放");
                }
                for (const auto& cleanup : releaseClients) {
                    cleanupProjectClient(*session, cleanup);
                }
                if (observations && observations != candidateObservations)
                    observations->shutdown();
            }
            observations = std::move(candidateObservations);
        }
        cancelEditGesture();
        if (session && subscription) session->unsubscribe(subscription);
        subscription = 0;
        mountAudioWorkspace(candidate.get());
        mountFreezeWorkspace(candidate.get());
        session = std::move(candidate);
        if (!sameContent && live) {
            if (live->transport().state == divisi::LiveTransportSnapshot::State::playing &&
                !live->stop(false)) {
                live->stop_pipewire();
                audioAvailable = false;
                audioOutputError = QStringLiteral("旧工程走带无法确认停止；已断开音频输出以防旧声继续");
            }
            (void)live->clear_loop();
        }
        clearMidiArm();
        cachedProject = {};
        cachedHistory = {};
        cachedBranches = {};
        cachedBranch.clear();
        cachedRevision.clear();
        cachedCanUndo = false;
        cachedCanRedo = false;
        lastError.clear();
        parameterGestureActive = false;
        parameterGestureAutomationWriting = false;
        parameterGestureToken.clear();
        parameterGestureAutomationLaneId.clear();
        parameterGestureBranch.clear();
        parameterGestureProjectEpoch = 0;
        parameterGestureLoopPass = 0;
        parameterGestureTransportGeneration = 0;
        parameterGestureTimeMap.clear();
        parameterGestureSampleRate = 0;
        gestureKind.clear();
        const QString activationError = activateDeferredSessionLive();
        if (!activationError.isEmpty()) {
            if (!sameContent && live && audioAvailable) {
                live->stop_pipewire();
                audioAvailable = false;
                audioOutputError =
                    QStringLiteral("新工程 Live 图未激活；已断开旧音频输出：%1")
                        .arg(activationError);
            }
            demoTransportPending = false;
            demoTransportRequestSent = false;
            demoSeekReissued = false;
            publishState(sameContent ? false : resetSelection, true);
            return activationError;
        }
        QString transportError;
        if (!sameContent && !demoTransportPending)
            transportError = resetTransportForProject(currentProject());
        if (!transportError.isEmpty()) lastError = transportError;
        subscribeSession();
        publishState(sameContent ? false : resetSelection, true);
        return transportError;
    }

    std::unique_ptr<divisi::Session> openSession(
        const QString& path,
        const std::shared_ptr<divisi::IndependentObservationProvider>& provider,
        ProjectBranchPreference preference = {}) {
        const std::filesystem::path root = fsPath(path);
        if (preference.branch.isEmpty() || preference.projectId.isEmpty())
            preference = loadProjectBranchPreference(root);
        divisi::SessionOptions sessionOptions;
        sessionOptions.observations = provider;
        sessionOptions.live = live.get();
        sessionOptions.liveInspector = live.get();
        sessionOptions.deferInitialLivePublication = true;
        sessionOptions.preferredBranch = preference.branch.toStdString();
        sessionOptions.preferredProjectId = preference.projectId.toStdString();
        return divisi::Session::open(root, std::move(sessionOptions));
    }

    void openPath(const QString& path, bool resetSelection = true, bool demoStartup = false) {
        if (rejectProjectSwitchDuringTake(QStringLiteral("打开"))) return;
        if (path.trimmed().isEmpty()) { fail(QStringLiteral("工程路径为空")); return; }
        if (parameterGestureActive && parameterGestureAutomationWriting)
            finishParameterGesture(false);
        clearAutomationWriteArm();
        std::shared_ptr<divisi::IndependentObservationProvider> candidateObservations;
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
                publishState(demoStartup && resetSelection, true);
                succeed(QStringLiteral("工程已打开"));
                return;
            }
            candidateObservations = std::make_shared<divisi::IndependentObservationProvider>();
            auto candidate = openSession(path, candidateObservations);
            if (demoStartup) {
                const auto text = candidate->snapshotJson(client);
                const QJsonDocument doc = QJsonDocument::fromJson(QByteArray::fromStdString(text));
                if (doc.isObject()) primeDemoTransport(doc.object());
            }
            const QString transportError = replaceSession(
                std::move(candidate), candidateObservations, resetSelection);
            if (!transportError.isEmpty()) {
                if (candidateObservations != observations) candidateObservations->shutdown();
                fail(transportError);
                return;
            }
            if (options.audio && live && !audioAvailable) {
                startAudioIfRequested(true);
                if (!audioAvailable) return;
            }
            succeed(QStringLiteral("已打开工程"));
        } catch (const std::exception& error) {
            if (candidateObservations && candidateObservations != observations)
                candidateObservations->shutdown();
            fail(QStringLiteral("无法打开工程：%1").arg(QString::fromUtf8(error.what())));
        }
    }

    void primeDemoTransport(const QJsonObject& project) {
        Q_UNUSED(project);
        loopSelectionStartQuarterNotes = 64.0;
        loopSelectionEndQuarterNotes = 96.0;
        if (!live || !options.audio) {
            demoTransportPending = false;
            demoTransportRequestSent = false;
            demoSeekReissued = false;
            return;
        }
        // The candidate is deferred; captureState queues its loop/seek after activation.
        demoTransportPending = true;
        demoTransportRequestSent = false;
        demoSeekReissued = false;
    }

    void createDemoProject() {
        if (rejectProjectSwitchDuringTake(QStringLiteral("加载示例工程"))) return;
        const QString path = demoProjectPath();
        std::shared_ptr<divisi::IndependentObservationProvider> candidateObservations;
        try {
            demoSelectionPending = true;
            if (std::filesystem::exists(fsPath(path))) {
                openPath(path, true, true);
                return;
            }
            candidateObservations = std::make_shared<divisi::IndependentObservationProvider>();
            divisi::SessionOptions sessionOptions;
            sessionOptions.observations = candidateObservations;
            sessionOptions.live = live.get();
            sessionOptions.liveInspector = live.get();
            sessionOptions.deferInitialLivePublication = true;
            auto candidate = divisi::Session::createDemo(fsPath(path), std::move(sessionOptions));
            const auto text = candidate->snapshotJson(client);
            const QJsonDocument doc = QJsonDocument::fromJson(QByteArray::fromStdString(text));
            if (doc.isObject()) primeDemoTransport(doc.object());
            startAudioIfRequested(false);
            const QString transportError = replaceSession(
                std::move(candidate), candidateObservations, true);
            if (!transportError.isEmpty()) {
                if (candidateObservations != observations) candidateObservations->shutdown();
                fail(transportError);
                return;
            }
            if (options.audio && live && !audioAvailable) {
                startAudioIfRequested(true);
                if (!audioAvailable) return;
            }
            succeed(QStringLiteral("已载入示例工程"));
        } catch (const std::exception& error) {
            if (candidateObservations && candidateObservations != observations)
                candidateObservations->shutdown();
            fail(QStringLiteral("无法创建示例工程：%1").arg(QString::fromUtf8(error.what())));
        }
    }

    void createNewProject() {
        if (rejectProjectSwitchDuringTake(QStringLiteral("创建新工程"))) return;
        std::shared_ptr<divisi::IndependentObservationProvider> candidateObservations;
        try {
            demoTransportPending = false;
            demoTransportRequestSent = false;
            demoSeekReissued = false;
            demoSelectionPending = false;
            divisi::Project project;
            project.id = generatedId(QStringLiteral("project")).toStdString();
            project.name = "新建工程";
            candidateObservations = std::make_shared<divisi::IndependentObservationProvider>();
            divisi::SessionOptions sessionOptions;
            sessionOptions.observations = candidateObservations;
            sessionOptions.live = live.get();
            sessionOptions.liveInspector = live.get();
            sessionOptions.deferInitialLivePublication = true;
            auto candidate = divisi::Session::createNew(fsPath(newProjectPath()), std::move(project),
                                                        std::move(sessionOptions));
            startAudioIfRequested(false);
            const QString transportError = replaceSession(
                std::move(candidate), candidateObservations, true);
            if (!transportError.isEmpty()) {
                if (candidateObservations != observations) candidateObservations->shutdown();
                fail(transportError);
                return;
            }
            if (options.audio && live && !audioAvailable) {
                startAudioIfRequested(true);
                if (!audioAvailable) return;
            }
            succeed(QStringLiteral("已创建新工程"));
        } catch (const std::exception& error) {
            if (candidateObservations && candidateObservations != observations)
                candidateObservations->shutdown();
            fail(QStringLiteral("无法创建新工程：%1").arg(QString::fromUtf8(error.what())));
        }
    }

    void initialize() {
        try {
            observations = std::make_shared<divisi::IndependentObservationProvider>();
            live = std::make_unique<divisi::LiveRuntime>();
            audioWorkspace = std::make_unique<AudioWorkspace>();
            freezeWorkspace = std::make_unique<TrackFreezeWorkspace>();
            if (!options.projectPath.isEmpty()) openPath(options.projectPath, true);
            else createDemoProject();
            refreshAudioOutputDevices();
            refreshMidiInputDevices();
        } catch (const std::exception& error) {
            fail(QStringLiteral("桌面宿主初始化失败：%1").arg(QString::fromUtf8(error.what())));
        }
    }

    bool ensureMidiInput() {
        if (!options.audio || !live || !audioAvailable) {
            midiInputError = QStringLiteral("音频引擎不可用");
            return false;
        }
        if (!midiInput) midiInput = std::make_unique<divisi::MidiInput>();
        if (midiInput->state() == divisi::MidiInputState::streaming) {
            midiInputError.clear();
            return true;
        }
        divisi::MidiInputConfig config;
        config.source_id = midiInputDeviceId.toStdString();
        config.source_slot = midiInputSourceSlot;
        if (!midiInput->start(config, &divisi::LiveRuntime::midi_input_callback, live.get())) {
            midiInputError = qString(midiInput->last_error());
            if (midiInputError.isEmpty()) midiInputError = QStringLiteral("未连接可用的 MIDI 输入设备");
            return false;
        }
        midiInputError.clear();
        return true;
    }

    void refreshMidiInputDevices() {
        try {
            QJsonArray devices;
            const auto sources = divisi::MidiInput::enumerate_sources();
            std::uint32_t slot = 0;
            midiInputDeviceName.clear();
            if (midiInputError == QStringLiteral("MIDI 输入设备数量超过实时引擎可用槽位"))
                midiInputError.clear();
            for (const auto& source : sources) {
                if (slot > divisi::midiInputMaxSourceSlot) {
                    midiInputError = QStringLiteral("MIDI 输入设备数量超过实时引擎可用槽位");
                    break;
                }
                const QString id = qString(source.id.empty() ? source.name : source.id);
                const QString name = qString(source.name);
                devices.append(QJsonObject{
                    {QStringLiteral("id"), id},
                    {QStringLiteral("name"), name},
                    {QStringLiteral("description"), qString(source.description)},
                    {QStringLiteral("source_slot"), static_cast<qint64>(slot)},
                });
                if (!midiInputDeviceId.isEmpty() && midiInputDeviceId == id)
                    midiInputDeviceName = name;
                ++slot;
            }
            midiInputDevices = std::move(devices);
            if (!midiInputDeviceId.isEmpty() && midiInputDeviceName.isEmpty()) {
                midiInputError = QStringLiteral("所选 MIDI 输入设备当前不可用");
            } else if (midiInputError == QStringLiteral("所选 MIDI 输入设备当前不可用")) {
                midiInputError.clear();
            }
        } catch (const std::exception& error) {
            midiInputDevices = {};
            midiInputDeviceName.clear();
            midiInputError = QString::fromUtf8(error.what());
        }
        publishState(false);
    }

    void refreshAudioOutputDevices() {
        try {
            QJsonArray devices;
            for (const auto& device : divisi::PipeWireOutput::enumerate_devices()) {
                devices.append(QJsonObject{
                    {QStringLiteral("id"), qString(device.id.empty() ? device.name : device.id)},
                    {QStringLiteral("name"), qString(device.name)},
                    {QStringLiteral("description"), qString(device.description)},
                });
            }
            audioOutputDevices = std::move(devices);
            if (audioAvailable && live &&
                live->stats().pipewire.state == divisi::PipeWireState::streaming)
                audioOutputError.clear();
        } catch (const std::exception& error) {
            audioOutputDevices = {};
            audioOutputError = QString::fromUtf8(error.what());
        }
        publishState(false);
    }

    void selectMidiInputDevice(const QString& sourceId, int sourceSlot) {
        if (activeTake) { fail(QStringLiteral("录制期间不能切换 MIDI 输入设备")); return; }
        if (sourceSlot < 0 ||
            static_cast<std::uint32_t>(sourceSlot) > divisi::midiInputMaxSourceSlot ||
            (sourceId.isEmpty() && sourceSlot != 0)) {
            fail(QStringLiteral("MIDI 输入源编号无效"));
            return;
        }
        if (!sourceId.isEmpty()) {
            bool found = false;
            bool slotMatches = false;
            for (const auto& item : midiInputDevices) {
                const QJsonObject device = item.toObject();
                if (device.value(QStringLiteral("id")).toString() == sourceId) {
                    found = true;
                    slotMatches = device.value(QStringLiteral("source_slot")).toInt(-1) == sourceSlot;
                    break;
                }
            }
            if (!found) {
                refreshMidiInputDevices();
                for (const auto& item : midiInputDevices) {
                    const QJsonObject device = item.toObject();
                    if (device.value(QStringLiteral("id")).toString() == sourceId) {
                        found = true;
                        slotMatches = device.value(QStringLiteral("source_slot")).toInt(-1) == sourceSlot;
                        break;
                    }
                }
            }
            if (!found) { fail(QStringLiteral("MIDI 输入设备已不可用，请刷新设备列表")); return; }
            if (!slotMatches) { fail(QStringLiteral("MIDI 输入 source_slot 与设备列表不匹配")); return; }
        }
        if (midiInput) midiInput->stop();
        midiInputDeviceId = sourceId;
        midiInputSourceSlot = static_cast<std::uint32_t>(sourceSlot);
        midiInputDeviceName.clear();
        for (const auto& item : midiInputDevices) {
            const QJsonObject device = item.toObject();
            if (device.value(QStringLiteral("id")).toString() == sourceId)
                midiInputDeviceName = device.value(QStringLiteral("name")).toString();
        }
        if (audioAvailable && !ensureMidiInput()) {
            fail(QStringLiteral("无法连接 MIDI 输入设备：%1").arg(midiInputError));
            return;
        }
        succeed(sourceId.isEmpty() ? QStringLiteral("已选择系统默认 MIDI 输入")
                                   : QStringLiteral("已选择 MIDI 输入：%1").arg(midiInputDeviceName));
    }

    void selectAudioOutputDevice(const QString& deviceId) {
        if (activeTake) { fail(QStringLiteral("录制期间不能切换音频输出设备")); return; }
        if (audioRecordingActive()) {
            fail(QStringLiteral("音频录制期间不能切换输出设备；请先使用录音停止操作"));
            return;
        }
        if (!deviceId.isEmpty()) {
            bool found = false;
            for (const auto& item : audioOutputDevices) {
                if (item.toObject().value(QStringLiteral("id")).toString() == deviceId) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                refreshAudioOutputDevices();
                for (const auto& item : audioOutputDevices) {
                    if (item.toObject().value(QStringLiteral("id")).toString() == deviceId) {
                        found = true;
                        break;
                    }
                }
            }
            if (!found) { fail(QStringLiteral("音频输出设备已不可用，请刷新设备列表")); return; }
        }
        if (deviceId == audioOutputDeviceId && audioAvailable) {
            succeed(QStringLiteral("音频输出设备未更改"));
            return;
        }
        if (!options.audio || !live) {
            audioOutputDeviceId = deviceId;
            succeed(QStringLiteral("已保存音频输出设备选择；当前以无音频模式运行"));
            return;
        }
        (void)live->release_keyboard_notes();
        if (midiInput) midiInput->stop();
        if (live) {
            (void)live->set_midi_monitor_enabled(false);
            (void)live->set_metronome_enabled(false);
            live->stop_pipewire();
        }
        midiMonitorEnabled = false;
        metronomeEnabled = false;
        audioAvailable = false;
        audioOutputDeviceId = deviceId;
        audioOutputError.clear();
        startAudioIfRequested(true);
        if (!audioAvailable) {
            audioOutputError = lastError;
            publishState(false);
            fail(QStringLiteral("无法启动所选音频设备：%1").arg(audioOutputError));
            return;
        }
        succeed(deviceId.isEmpty() ? QStringLiteral("已连接系统默认音频输出")
                                   : QStringLiteral("已连接所选音频输出设备"));
    }

    void armMidiTrack(const QString& trackId) {
        if (activeTake) {
            fail(QStringLiteral("MIDI Take 录制或结束处理中，不能更改布置轨道"));
            return;
        }
        if (!session || !live || !audioAvailable) {
            fail(QStringLiteral("布置 MIDI 输入需要可用的实时音频引擎"));
            return;
        }
        if (trackId.isEmpty()) { fail(QStringLiteral("请先选择乐器轨道")); return; }
        if (!ensureMidiInput()) {
            fail(QStringLiteral("MIDI 输入不可用：%1").arg(midiInputError));
            return;
        }
        try {
            const QString repository = repositoryIdentity();
            const auto service = session->state(client);
            const divisi::Project project =
                session->snapshot(client, service.activeBranch, service.headRevision);
            const auto track = std::find_if(project.tracks.begin(), project.tracks.end(),
                [&](const divisi::Track& item) { return item.id == trackId.toStdString(); });
            if (track == project.tracks.end() || track->kind != divisi::TrackKind::instrument) {
                fail(QStringLiteral("MIDI 输入只能布置到现有乐器轨道"));
                return;
            }
            if (!live->set_active_input_track(trackId.toStdString())) {
                fail(QStringLiteral("实时引擎未接受 MIDI 输入目标轨道"));
                return;
            }
            armedMidiTrackId = trackId;
            armedMidiRepositoryRoot = repository;
            succeed(QStringLiteral("MIDI 输入已布置到轨道：%1").arg(qString(track->name)));
        } catch (const std::exception& error) {
            fail(QStringLiteral("布置 MIDI 输入失败：%1").arg(QString::fromUtf8(error.what())));
        }
    }

    void beginMidiTake() {
        startMidiTake(armedMidiTrackId);
    }

    void endMidiTake() {
        stopMidiTake();
    }

    void setMidiMonitorEnabled(bool enabled) {
        if (!live || !audioAvailable) {
            fail(QStringLiteral("MIDI 监听需要可用的实时音频引擎"));
            return;
        }
        if (enabled && armedMidiTrackId.isEmpty()) {
            fail(QStringLiteral("请先将 MIDI 输入布置到乐器轨道"));
            return;
        }
        if (enabled && !ensureMidiInput()) {
            fail(QStringLiteral("MIDI 输入不可用：%1").arg(midiInputError));
            return;
        }
        if (!live->set_midi_monitor_enabled(enabled)) {
            fail(QStringLiteral("实时引擎未接受 MIDI 监听设置"));
            return;
        }
        midiMonitorEnabled = enabled;
        succeed(enabled ? QStringLiteral("已开启 MIDI 监听") : QStringLiteral("已关闭 MIDI 监听"));
    }

    void setMetronomeEnabled(bool enabled) {
        if (!live || !audioAvailable) {
            fail(QStringLiteral("节拍器需要可用的实时音频引擎"));
            return;
        }
        if (!live->set_metronome_enabled(enabled)) {
            fail(QStringLiteral("实时引擎未接受节拍器设置"));
            return;
        }
        metronomeEnabled = enabled;
        succeed(enabled ? QStringLiteral("已开启节拍器") : QStringLiteral("已关闭节拍器"));
    }

    void auditionMidiNote(const QString& trackId, int pitch, int velocity, bool pressed) {
        if (!session || !live || !audioAvailable) {
            fail(QStringLiteral("键盘试听需要可用的实时音频引擎"));
            return;
        }
        if (trackId.isEmpty() || pitch < 0 || pitch > 127 || velocity < 0 || velocity > 127) {
            fail(QStringLiteral("键盘试听轨道或 MIDI 音符参数无效"));
            return;
        }
        try {
            const auto service = session->state(client);
            const auto graph = live->graph_status();
            if (graph.activeBranch != service.activeBranch || graph.activeRevision != service.headRevision ||
                graph.compiling || !graph.error.empty()) {
                fail(QStringLiteral("实时音频图尚未与当前工程版本同步"));
                return;
            }
            const QJsonArray tracks = currentProject().value(QStringLiteral("tracks")).toArray();
            const auto track = std::find_if(tracks.begin(), tracks.end(), [&](const QJsonValue& value) {
                const QJsonObject item = value.toObject();
                return item.value(QStringLiteral("id")).toString() == trackId &&
                       item.value(QStringLiteral("kind")).toString() == QStringLiteral("instrument");
            });
            if (track == tracks.end()) { fail(QStringLiteral("键盘试听只能发送到现有乐器轨道")); return; }
            if (!live->submit_keyboard_note(trackId.toStdString(),
                    static_cast<std::uint8_t>(pitch), static_cast<std::uint8_t>(velocity), pressed)) {
                fail(QStringLiteral("实时引擎键盘队列已满或未接受音符"));
                return;
            }
            succeed(pressed ? QStringLiteral("键盘试听已触发") : QStringLiteral("键盘试听音符已释放"));
        } catch (const std::exception& error) {
            fail(QStringLiteral("键盘试听失败：%1").arg(QString::fromUtf8(error.what())));
        }
    }

    void keyboardMidiNote(int pitch, int velocity, bool pressed) {
        if (armedMidiTrackId.isEmpty()) {
            fail(QStringLiteral("请先将 MIDI 输入布置到乐器轨道"));
            return;
        }
        auditionMidiNote(armedMidiTrackId, pitch, velocity, pressed);
    }

    void releaseKeyboardMidiNotes() {
        if (live && !live->release_keyboard_notes()) {
            fail(QStringLiteral("实时引擎未接受键盘音符清理请求"));
            return;
        }
        succeed(QStringLiteral("键盘试听音符已全部释放"));
    }
    bool beginTakeAtCurrentTransport(ActiveTake& take) {
        try {
            const auto service = session->state(client);
            if (repositoryIdentity() != take.repositoryRoot ||
                service.activeBranch != take.branch || service.headRevision != take.expectedHead) {
                fail(QStringLiteral("MIDI Take 启动期间工程库或基线已变化，未开始录制"));
                return false;
            }
            const auto graph = live->graph_status();
            if (graph.activeBranch != service.activeBranch ||
                graph.activeRevision != service.headRevision || graph.compiling || !graph.error.empty()) {
                fail(QStringLiteral("实时音频图尚未与当前工程版本同步"));
                return false;
            }
            const auto liveStats = live->stats();
            if (liveStats.pipewire.state != divisi::PipeWireState::streaming) {
                fail(QStringLiteral("MIDI Take 需要正在流式传输的 PipeWire 音频设备"));
                return false;
            }
            const auto transport = live->transport();
            if (transport.state != divisi::LiveTransportSnapshot::State::playing) {
                fail(QStringLiteral("实时播放尚未启动；MIDI Take 未开始"));
                return false;
            }
            take.start.monotonicStartFrame = transport.monotonicFrame;
            take.start.timelineStartFrame = transport.timelineFrame;
            take.start.loopPassStart = transport.loopPass;
            take.start.loop = transport.loop;
            take.start.sampleRate = static_cast<double>(liveStats.pipewire.sample_rate);
            if (!live->begin_take(take.numericId)) {
                fail(QStringLiteral("实时引擎未接受 MIDI Take 开始标记"));
                return false;
            }
            take.awaitingTransportStart = false;
            take.startedTransportForTake = false;
            return true;
        } catch (const std::exception& error) {
            fail(QStringLiteral("无法开始 MIDI Take：%1").arg(QString::fromUtf8(error.what())));
            return false;
        }
    }

    void startMidiTake(const QString& trackId) {
        if (audioRecordingActive()) {
            fail(QStringLiteral("音频录制期间不能开始 MIDI Take；请先停止音频录制"));
            return;
        }
        if (!session || !live || !audioAvailable) {
            fail(QStringLiteral("MIDI Take 需要已连接的音频引擎"));
            return;
        }
        if (activeTake) { fail(QStringLiteral("当前已有正在录制的 MIDI Take")); return; }
        if (trackId.isEmpty()) { fail(QStringLiteral("请先选择乐器轨道")); return; }
        try {
            const QString repository = repositoryIdentity();
            if (repository.isEmpty()) {
                fail(QStringLiteral("无法确定当前工程库身份，不能安全开始 MIDI Take"));
                return;
            }
            if (trackId == armedMidiTrackId && !armedMidiRepositoryRoot.isEmpty() &&
                armedMidiRepositoryRoot != repository) {
                fail(QStringLiteral("MIDI 布置目标属于另一工程库；请重新布置轨道"));
                return;
            }
            const auto service = session->state(client);
            const auto graph = live->graph_status();
            const auto liveStats = live->stats();
            if (liveStats.pipewire.state != divisi::PipeWireState::streaming) {
                fail(QStringLiteral("MIDI Take 需要正在流式传输的 PipeWire 音频设备"));
                return;
            }
            if (graph.activeBranch != service.activeBranch || graph.activeRevision != service.headRevision ||
                graph.compiling || !graph.error.empty()) {
                fail(QStringLiteral("实时音频图尚未与当前工程版本同步"));
                return;
            }
            if (!ensureMidiInput()) {
                fail(QStringLiteral("MIDI 输入不可用：%1").arg(midiInputError));
                return;
            }
            divisi::Project frozenProject =
                session->snapshot(client, service.activeBranch, service.headRevision);
            const auto track = std::find_if(frozenProject.tracks.begin(), frozenProject.tracks.end(),
                [&](const divisi::Track& item) { return item.id == trackId.toStdString(); });
            if (track == frozenProject.tracks.end() || track->kind != divisi::TrackKind::instrument) {
                fail(QStringLiteral("MIDI Take 只能录制到现有乐器轨道"));
                return;
            }
            if (nextTakeId == 0 || nextTakeId == std::numeric_limits<std::uint64_t>::max()) {
                fail(QStringLiteral("MIDI Take 编号空间已耗尽"));
                return;
            }
            const std::uint64_t id = nextTakeId++;
            const std::string idText = std::to_string(id);
            if (!live->set_active_input_track(trackId.toStdString())) {
                fail(QStringLiteral("实时引擎未接受 MIDI 输入目标轨道"));
                return;
            }
            armedMidiTrackId = trackId;
            armedMidiRepositoryRoot = repository;
            ActiveTake take;
            take.numericId = id;
            take.takeId = idText;
            take.projectId = frozenProject.id;
            take.repositoryRoot = repository;
            take.branch = service.activeBranch;
            take.expectedHead = service.headRevision;
            take.trackId = trackId.toStdString();
            take.start.takeId = idText;
            take.start.branch = take.branch;
            take.start.headRevision = take.expectedHead;
            take.start.trackId = take.trackId;
            take.start.project = std::move(frozenProject);
            if (live->transport().state == divisi::LiveTransportSnapshot::State::playing) {
                if (!beginTakeAtCurrentTransport(take)) return;
                activeTake = std::move(take);
                succeed(QStringLiteral("正在录制 MIDI Take"));
                return;
            }
            if (!live->play()) {
                fail(QStringLiteral("实时引擎未接受播放请求；MIDI Take 未开始"));
                return;
            }
            take.awaitingTransportStart = true;
            take.startedTransportForTake = true;
            take.startDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            activeTake = std::move(take);
            succeed(QStringLiteral("正在启动播放；等待实时引擎就绪后开始 MIDI Take"));
        } catch (const std::exception& error) {
            fail(QStringLiteral("无法开始 MIDI Take：%1").arg(QString::fromUtf8(error.what())));
        }
    }

    void stopMidiTake() {
        if (!activeTake) { fail(QStringLiteral("当前没有正在录制的 MIDI Take")); return; }
        if (activeTake->awaitingTransportStart) {
            activeTake.reset();
            succeed(QStringLiteral("实时播放启动前已取消 MIDI Take；没有录音数据"));
            return;
        }
        if (!live) { fail(QStringLiteral("实时引擎不可用")); return; }
        if (activeTake->stopRequested) { fail(QStringLiteral("MIDI Take 已在结束处理中")); return; }
        if (!live->end_take(activeTake->numericId)) {
            fail(QStringLiteral("实时引擎未接受 MIDI Take 结束标记"));
            return;
        }
        activeTake->stopRequested = true;
        succeed(QStringLiteral("正在完成 MIDI Take"));
    }

    void acceptTake(const QString& takeId) {
        submitTakePlan(takeId, true, false);
    }

    void retryTake(const QString& takeId) {
        submitTakePlan(takeId, false, true);
    }

    void discardTake(const QString& takeId) {
        const auto found = retainedTakePlans.find(takeId.toStdString());
        if (found == retainedTakePlans.end()) {
            fail(QStringLiteral("找不到保留的 MIDI Take"));
            return;
        }
        retainedTakePlans.erase(found);
        succeed(QStringLiteral("已丢弃保留的 MIDI Take"));
    }

    void startAudioIfRequested(bool reportStatus = true) {
        if (!options.audio || !live || audioAvailable) return;
        divisi::PipeWireConfig config;
        config.device_id = audioOutputDeviceId.toStdString();
        audioAvailable = live->start_pipewire(config);
        if (!audioAvailable) {
            demoTransportPending = false;
            const QString detail = qString(live->pipewire_error());
            lastError = detail.isEmpty() ? QStringLiteral("无法连接 PipeWire 音频设备") : detail;
            audioOutputError = lastError;
            if (reportStatus) {
                State state = captureState(false, false);
                state.errorText = lastError;
                state.statusText = QStringLiteral("工程已打开，音频设备不可用");
                postState(std::move(state));
            }
        } else {
            audioOutputError.clear();
            lastError.clear();
            (void)ensureMidiInput();
            if (reportStatus) publishState(false, false);
        }
    }



    void save() {
        if (!session) { fail(QStringLiteral("没有打开的工程")); return; }
        const auto result = session->save(client);
        if (!result.ok) { fail(errorMessage(result)); return; }
        const auto state = session->state(client);
        saveProjectBranchPreference(session->projectRoot(),
                                    qString(state.projectId), qString(state.activeBranch));
        succeed(QStringLiteral("所有已提交更改均已保存"));
    }

    void saveAs(const QString& path, bool confirmed) {
        if (rejectProjectSwitchDuringTake(QStringLiteral("另存为"))) return;
        if (!session) { fail(QStringLiteral("没有打开的工程")); return; }
        std::filesystem::path destination;
        try {
            destination = fsPath(path);
        } catch (const std::exception& error) {
            fail(QStringLiteral("另存为路径无效：%1").arg(QString::fromUtf8(error.what())));
            return;
        }
        const std::filesystem::path source = session->projectRoot();
        if (destination.lexically_normal() == source.lexically_normal()) {
            fail(QStringLiteral("另存为目标与当前工程相同"));
            return;
        }
        if (!confirmed) {
            const auto result = session->saveAs(destination, client, false);
            fail(errorMessage(result));
            return;
        }
        if (projectEpoch == std::numeric_limits<std::uint64_t>::max()) {
            fail(QStringLiteral("工程 epoch 已耗尽，拒绝另存为"));
            return;
        }
        const std::uint64_t nextEpoch = projectEpoch + 1U;
        const std::optional<std::vector<std::pair<QString, bool>>> prepared = owner
            ? owner->prepareProjectReplacement(nextEpoch, true)
            : std::optional<std::vector<std::pair<QString, bool>>>{
                  std::vector<std::pair<QString, bool>>{}};
        if (!prepared) {
            fail(QStringLiteral("另存为已因宿主关闭而取消"));
            return;
        }
        const auto& releaseClients = *prepared;
        cancelEditGesture();
        projectEpoch = nextEpoch;
        discardStagedMergeQuietly();
        clearStagedMerge();
        const QString tapDrainError = cancelOldReviewWork();
        if (!tapDrainError.isEmpty()) {
            (void)stopAuditionForProjectReplacement();
            for (const auto& cleanup : releaseClients) {
                cleanupProjectClient(*session, cleanup);
            }
            fail(QStringLiteral("另存为已取消：%1").arg(tapDrainError));
            publishState(false, true);
            return;
        }
        if (!stopAuditionForProjectReplacement()) {
            for (const auto& cleanup : releaseClients) {
                cleanupProjectClient(*session, cleanup);
            }
            const QString message = QStringLiteral("试听仍在淡出；已取消另存为以避免旧音频继续播放");
            fail(message);
            publishState(false, true);
            return;
        }
        for (const auto& cleanup : releaseClients) {
            cleanupProjectClient(*session, cleanup);
        }

        if (subscription) session->unsubscribe(subscription);
        subscription = 0;
        divisi::SessionResult saveResult;
        try {
            saveResult = session->saveAs(destination, client, true);
        } catch (const std::exception& error) {
            subscribeSession();
            fail(QStringLiteral("另存为失败：%1").arg(QString::fromUtf8(error.what())));
            publishState(false, true);
            return;
        }
        if (!saveResult.ok) {
            subscribeSession();
            fail(errorMessage(saveResult));
            publishState(false, true);
            return;
        }

        const divisi::SessionState savedState = session->state(client);
        const QString savedBranch = qString(saveResult.branch);
        const QString savedRevision = qString(saveResult.revisionId);
        const QString savedProjectId = qString(savedState.projectId);
        if (savedBranch.isEmpty() || savedRevision.isEmpty() || savedProjectId.isEmpty() ||
            savedBranch != qString(savedState.activeBranch) ||
            savedRevision != qString(savedState.headRevision)) {
            mountAudioWorkspace(session.get());
            mountFreezeWorkspace(session.get());
            subscribeSession();
            fail(QStringLiteral("另存为已完成，但Session返回的分支/版本与保存结果不一致"));
            publishState(false, true);
            return;
        }
        const std::filesystem::path savedRoot = session->projectRoot();
        const auto previousObservations = observations;
        const ProjectBranchPreference savedPreference{savedProjectId, savedBranch};
        const auto openVerifiedSaveAs = [this, &savedRoot, &savedPreference,
                                         &savedState, &savedBranch, &savedRevision](
            const std::shared_ptr<divisi::IndependentObservationProvider>& provider) {
            auto reopened = openSession(pathString(savedRoot), provider, savedPreference);
            const divisi::SessionState reopenedState = reopened->state(client);
            if (reopenedState.projectId != savedState.projectId ||
                reopenedState.activeBranch != savedBranch.toStdString() ||
                reopenedState.headRevision != savedRevision.toStdString())
                throw std::runtime_error("另存为重开未恢复Session确认的分支与版本");
            return reopened;
        };
        unmountFreezeWorkspace();
        unmountAudioWorkspace();
        session.reset(); // Release the single repository writer before reopening with a fresh provider.
        std::shared_ptr<divisi::IndependentObservationProvider> nextObservations;
        QString reopenError;
        bool usingFallbackObservations = false;
        try {
            nextObservations = std::make_shared<divisi::IndependentObservationProvider>();
            session = openVerifiedSaveAs(nextObservations);
            observations = nextObservations;
        } catch (const std::exception& error) {
            reopenError = QString::fromUtf8(error.what());
            if (nextObservations) nextObservations->shutdown();
            nextObservations.reset();
            session.reset();
            try {
                if (!previousObservations)
                    throw std::runtime_error("没有可复用的观察服务");
                session = openVerifiedSaveAs(previousObservations);
                observations = previousObservations;
                usingFallbackObservations = true;
            } catch (const std::exception& fallbackError) {
                if (previousObservations) previousObservations->shutdown();
                observations.reset();
                fail(QStringLiteral("另存为已完成，但无法在已保存分支/版本恢复工程服务：%1；恢复失败：%2")
                    .arg(reopenError, QString::fromUtf8(fallbackError.what())));
                publishState(false, true);
                return;
            }
        }
        if (previousObservations && !usingFallbackObservations &&
            previousObservations != observations)
            previousObservations->shutdown();
        mountAudioWorkspace(session.get());
        mountFreezeWorkspace(session.get());
        subscribeSession();
        clearMidiArm();
        cachedProject = {};
        cachedHistory = {};
        cachedBranches = {};
        cachedBranch.clear();
        cachedRevision.clear();
        cachedCanUndo = false;
        cachedCanRedo = false;
        saveProjectBranchPreference(savedRoot, savedProjectId, savedBranch);
        const QString activationError =
            activateDeferredSessionLive(saveResult.branch, saveResult.revisionId);
        if (!activationError.isEmpty()) {
            fail(QStringLiteral("另存为已完成并已恢复分支/版本，但Live未激活：%1")
                .arg(activationError));
            publishState(false, true);
            return;
        }
        lastError.clear();
        publishState(false, true);
        succeed(QStringLiteral("工程已另存为"));
    }

    void refreshAssetStatuses() {
        if (!session) { fail(QStringLiteral("没有打开的工程")); return; }
        try {
            const auto service = session->state(client);
            reloadAssetStatuses(service.activeBranch, service.headRevision);
            succeed(QStringLiteral("素材状态已刷新"), QStringLiteral("assetStatuses"),
                    Json{{"assets", fromQJsonObject(QJsonObject{{"assets", assetStatuses}}).at("assets")}});
        } catch (const std::exception& error) {
            fail(QStringLiteral("无法读取素材状态：%1").arg(QString::fromUtf8(error.what())),
                 QStringLiteral("assetStatuses"));
        }
    }

    void requestAssetWaveformPeaks(const QString& assetId, const QString& requestId,
                                   std::uint64_t startFrame, std::uint64_t endFrame,
                                   int bins) {
        if (!session) {
            postWaveformPeaksFailed(assetId, requestId, QStringLiteral("没有打开的工程"), {}, {}, {});
            return;
        }
        if (assetId.isEmpty() || requestId.isEmpty()) {
            postWaveformPeaksFailed(assetId, requestId, QStringLiteral("波形请求缺少素材 ID 或 requestId"), {}, {}, {});
            return;
        }
        try {
            const auto service = session->state(client);
            const QString root = pathString(service.projectRoot);
            const QString branch = qString(service.activeBranch);
            const QString revision = qString(service.headRevision);
            const auto statuses = session->assetStatuses(client, service.activeBranch, service.headRevision);
            const auto status = std::find_if(statuses.begin(), statuses.end(), [&](const auto& item) {
                return item.assetId == assetId.toStdString();
            });
            if (status == statuses.end()) {
                postWaveformPeaksFailed(assetId, requestId, QStringLiteral("工程中找不到该素材"), root, branch, revision);
                return;
            }
            if (status->status != "available") {
                QString reason = qString(status->message);
                if (reason.isEmpty()) reason = QStringLiteral("素材状态为 %1").arg(qString(status->status));
                postWaveformPeaksFailed(assetId, requestId, reason, root, branch, revision);
                return;
            }
            divisi::Project project = session->snapshot(client, service.activeBranch, service.headRevision);
            const auto assetIt = std::find_if(project.assets.begin(), project.assets.end(),
                [&](const divisi::Asset& item) { return item.id == assetId.toStdString(); });
            if (assetIt == project.assets.end()) {
                postWaveformPeaksFailed(assetId, requestId, QStringLiteral("素材元数据已从工程移除"), root, branch, revision);
                return;
            }
            divisi::Asset asset = std::move(*assetIt);
            if (endFrame <= startFrame || endFrame > asset.frames) {
                postWaveformPeaksFailed(assetId, requestId, QStringLiteral("波形源帧范围必须是有效的半开区间"), root, branch, revision);
                return;
            }
            const std::uint64_t rangeFrames = endFrame - startFrame;
            const int actualBins = static_cast<int>(std::min<std::uint64_t>(
                static_cast<std::uint64_t>(std::clamp(bins, 1, 4096)), rangeFrames));
            const QString cacheKeyText = root + QLatin1Char('|') + qString(asset.id) +
                QLatin1Char('|') + qString(asset.contentHash) + QLatin1Char('|') +
                qString(asset.uri) + QLatin1Char('|') + QString::number(startFrame) +
                QLatin1Char('|') + QString::number(endFrame) + QLatin1Char('|') +
                QString::number(actualBins);
            const std::string cacheKey = cacheKeyText.toUtf8().toStdString();
            const auto cache = owner->waveformCache_;
            if (!asset.contentHash.empty()) {
                std::lock_guard lock(cache->mutex);
                const auto cached = cache->entries.find(cacheKey);
                if (cached != cache->entries.end()) {
                    postWaveformPeaksReady(assetId, requestId, cached->second, root, branch, revision);
                    return;
                }
            }

            project.assets.clear();
            project.assets.push_back(asset);
            const std::filesystem::path projectRoot = fsPath(root);
            const QPointer<StudioController> lifetime(owner);
            const std::uint64_t sourceStart = startFrame;
            const std::uint64_t sourceEnd = endFrame;
            const bool verified = !asset.contentHash.empty();
            Worker* const worker = this;
            owner->waveformPool_.start(QRunnable::create(
                [worker, cache, cacheKey, project = std::move(project), projectRoot,
                 asset = std::move(asset), sourceId = assetId, request = requestId, root,
                 branch, revision, sourceStart, sourceEnd, actualBins, verified, lifetime]() mutable {
                    try {
                        divisi::AssetLoadOptions options;
                        options.targetSampleRate = 0;
                        const auto decoded = divisi::load_project_assets(project, projectRoot, options);
                        if (!decoded) {
                            worker->postWaveformPeaksFailed(sourceId, request,
                                qString(decoded.error().message), root, branch, revision);
                            return;
                        }
                        const auto audio = decoded->find(asset.id);
                        if (audio == decoded->end()) {
                            worker->postWaveformPeaksFailed(sourceId, request,
                                QStringLiteral("媒体层未返回素材音频"), root, branch, revision);
                            return;
                        }
                        const divisi::AudioBuffer& buffer = audio->second;
                        const std::uint64_t actualFrames = buffer.sourceFrames;
                        const std::uint32_t actualRate = buffer.sourceSampleRate;
                        if ((asset.frames != 0 && actualFrames != asset.frames) ||
                            (asset.sampleRate != 0 && actualRate != asset.sampleRate) ||
                            sourceEnd > buffer.samples.size() || sourceStart >= sourceEnd) {
                            worker->postWaveformPeaksFailed(sourceId, request,
                                QStringLiteral("解码素材与工程记录的源帧元数据不一致"), root, branch, revision);
                            return;
                        }
                        const auto* firstSample = buffer.samples.data() + static_cast<std::size_t>(sourceStart);
                        const auto sampleCount = static_cast<std::size_t>(sourceEnd - sourceStart);
                        const QJsonArray peaks = waveformPeakArray(
                            std::span<const divisi::Stereo>(firstSample, sampleCount),
                            sourceStart, actualBins);
                        StudioController::WaveformCache::Entry entry{
                            peaks, static_cast<qint64>(sourceStart),
                            static_cast<qint64>(sourceEnd - sourceStart),
                            static_cast<int>(actualRate), static_cast<qint64>(actualFrames)};
                        if (verified) {
                            std::lock_guard lock(cache->mutex);
                            cache->entries[cacheKey] = entry;
                            while (cache->entries.size() > 128U) cache->entries.erase(cache->entries.begin());
                        }
                        if (lifetime)
                            worker->postWaveformPeaksReady(sourceId, request, entry, root, branch, revision);
                    } catch (const std::exception& error) {
                        worker->postWaveformPeaksFailed(sourceId, request,
                            QStringLiteral("无法生成素材波形：%1").arg(QString::fromUtf8(error.what())),
                            root, branch, revision);
                    } catch (...) {
                        worker->postWaveformPeaksFailed(sourceId, request,
                            QStringLiteral("无法生成素材波形"), root, branch, revision);
                    }
                }));
        } catch (const std::exception& error) {
            postWaveformPeaksFailed(assetId, requestId,
                QStringLiteral("波形请求失败：%1").arg(QString::fromUtf8(error.what())), {}, {}, {});
        }
    }

    void requestWaveformPeaks(const QString& sourceId, const QString& requestId, int bins) {
        if (!session || sourceId.isEmpty() || requestId.isEmpty()) {
            postWaveformPeaksFailed(sourceId, requestId,
                QStringLiteral("波形请求缺少工程、来源 ID 或 requestId"), {}, {}, {});
            return;
        }
        try {
            const auto service = session->state(client);
            const QString root = pathString(service.projectRoot);
            const QString branch = qString(service.activeBranch);
            const QString revision = qString(service.headRevision);
            const divisi::Project project = session->snapshot(client, service.activeBranch, service.headRevision);
            const auto asset = std::find_if(project.assets.begin(), project.assets.end(),
                [&](const divisi::Asset& item) { return item.id == sourceId.toStdString(); });
            if (asset != project.assets.end()) {
                if (asset->frames == 0) {
                    postWaveformPeaksFailed(sourceId, requestId, QStringLiteral("素材源帧数为零"), root, branch, revision);
                    return;
                }
                requestAssetWaveformPeaks(sourceId, requestId, 0, asset->frames, bins);
                return;
            }
            if (!live || !audioAvailable) {
                postWaveformPeaksFailed(sourceId, requestId, QStringLiteral("音频引擎不可用，无法读取实时波形"), root, branch, revision);
                return;
            }
            const auto stats = live->stats();
            if (stats.pipewire.state != divisi::PipeWireState::streaming || stats.pipewire.sample_rate == 0) {
                postWaveformPeaksFailed(sourceId, requestId, QStringLiteral("PipeWire 音频输出未流式传输"), root, branch, revision);
                return;
            }
            const auto tap = live->tap_snapshot(sourceId.toStdString());
            if (!tap || tap->samples.empty()) {
                postWaveformPeaksFailed(sourceId, requestId, QStringLiteral("找不到该来源的实时波形 tap"), root, branch, revision);
                return;
            }
            const QJsonArray peaks = waveformPeakArray(
                std::span<const divisi::Stereo>(tap->samples.data(), tap->samples.size()),
                tap->firstFrame, bins);
            const StudioController::WaveformCache::Entry entry{
                peaks, static_cast<qint64>(tap->firstFrame),
                static_cast<qint64>(tap->samples.size()), static_cast<int>(stats.pipewire.sample_rate),
                static_cast<qint64>(tap->samples.size())};
            postWaveformPeaksReady(sourceId, requestId, entry, root, branch, revision);
        } catch (const std::exception& error) {
            postWaveformPeaksFailed(sourceId, requestId,
                QStringLiteral("实时波形请求失败：%1").arg(QString::fromUtf8(error.what())), {}, {}, {});
        }
    }

    void importAudioClip(const QString& sourcePath, const QString& branch,
                         const QString& expectedHead, const QString& trackId,
                         double startQuarterNotes, std::uint64_t sourceStartFrame,
                         std::uint64_t sourceEndFrame, bool referenceTrack) {
        const QString method = QStringLiteral("importAudioClip");
        if (!session) { fail(QStringLiteral("没有打开的工程"), method); return; }
        try {
            const Json start = rationalTime(startQuarterNotes);
            divisi::AudioClipImportRequest request;
            request.sourcePath = fsPath(sourcePath);
            request.branch = branch.toStdString();
            request.expectedHead = expectedHead.toStdString();
            request.trackId = trackId.toStdString();
            request.referenceTrack = referenceTrack;
            request.start = divisi::MusicalTime(start.at("numerator").get<std::int64_t>(),
                                                start.at("denominator").get<std::int64_t>());
            request.sourceStartFrame = sourceStartFrame;
            request.sourceEndFrame = sourceEndFrame;
            request.label = referenceTrack ? "导入参考音频" : "导入音频片段";
            const auto result = session->importAudioClip(client, request);
            if (!result.ok) { fail(errorMessage(result), method); return; }
            succeed(QStringLiteral("音频已导入"), method, sessionResultJson(result));
        } catch (const std::exception& error) {
            fail(QStringLiteral("导入音频失败：%1").arg(QString::fromUtf8(error.what())), method);
        }
    }

    void importSamplerPad(const QString& sourcePath, const QString& branch,
                          const QString& expectedHead, const QString& deviceId,
                          const QString& trackId, const QString& deviceKind,
                          int key, int rootKey, std::uint64_t sourceStartFrame,
                          std::uint64_t sourceEndFrame, double gain,
                          const QString& chokeGroup, const QString& label) {
        const QString method = QStringLiteral("importSamplerPad");
        if (!session) { fail(QStringLiteral("没有打开的工程"), method); return; }
        if (key < 0 || key > 127 || rootKey < 0 || rootKey > 127 ||
            !std::isfinite(gain) || gain < 0.0) {
            fail(QStringLiteral("采样 Pad 的音高、根音或增益无效"), method);
            return;
        }
        try {
            divisi::SamplerPadImportRequest request;
            request.sourcePath = fsPath(sourcePath);
            request.branch = branch.toStdString();
            request.expectedHead = expectedHead.toStdString();
            request.deviceId = deviceId.toStdString();
            request.trackId = trackId.toStdString();
            request.deviceKind = deviceKind.toStdString();
            request.key = static_cast<std::uint8_t>(key);
            request.rootKey = static_cast<std::uint8_t>(rootKey);
            request.sourceStartFrame = sourceStartFrame;
            request.sourceEndFrame = sourceEndFrame;
            request.gain = gain;
            request.chokeGroup = chokeGroup.toStdString();
            request.label = label.isEmpty() ? "导入采样 Pad" : label.toStdString();
            const auto result = session->importSamplerPad(client, request);
            if (!result.ok) { fail(errorMessage(result), method); return; }
            succeed(QStringLiteral("采样 Pad 已导入"), method, sessionResultJson(result));
        } catch (const std::exception& error) {
            fail(QStringLiteral("导入采样 Pad 失败：%1").arg(QString::fromUtf8(error.what())), method);
        }
    }

    void importWavetableAsset(const QString& sourcePath, const QString& branch,
                              const QString& expectedHead, const QString& deviceId,
                              int assetIndex) {
        const QString method = QStringLiteral("importWavetableAsset");
        if (!session) { fail(QStringLiteral("没有打开的工程"), method); return; }
        if (assetIndex < -1) { fail(QStringLiteral("波表槽位无效"), method); return; }
        try {
            divisi::WavetableImportRequest request;
            request.sourcePath = fsPath(sourcePath);
            request.branch = branch.toStdString();
            request.expectedHead = expectedHead.toStdString();
            request.deviceId = deviceId.toStdString();
            if (assetIndex >= 0) request.assetIndex = static_cast<std::size_t>(assetIndex);
            request.label = "导入波表";
            const auto result = session->importWavetableAsset(client, request);
            if (!result.ok) { fail(errorMessage(result), method); return; }
            succeed(QStringLiteral("波表已导入"), method, sessionResultJson(result));
        } catch (const std::exception& error) {
            fail(QStringLiteral("导入波表失败：%1").arg(QString::fromUtf8(error.what())), method);
        }
    }

    void instantiateBuiltInKit(const QString& kitId, const QString& branch,
                               const QString& expectedHead, const QString& trackId,
                               std::uint64_t seed) {
        const QString method = QStringLiteral("instantiateBuiltInKit");
        if (!session) { fail(QStringLiteral("没有打开的工程"), method); return; }
        try {
            divisi::BuiltInKitRequest request;
            request.kitId = kitId.isEmpty() ? "builtin.drop" : kitId.toStdString();
            request.branch = branch.toStdString();
            request.expectedHead = expectedHead.toStdString();
            request.trackId = trackId.toStdString();
            request.seed = seed;
            request.label = "生成并安装鼓组";
            const auto result = session->instantiateBuiltInKit(client, request);
            if (!result.ok) { fail(errorMessage(result), method); return; }
            succeed(QStringLiteral("鼓组已安装"), method, sessionResultJson(result));
        } catch (const std::exception& error) {
            fail(QStringLiteral("安装鼓组失败：%1").arg(QString::fromUtf8(error.what())), method);
        }
    }

    void relinkAssetSource(const QString& assetId, const QString& sourcePath,
                           const QString& expectedSha256, const QString& branch,
                           const QString& expectedHead) {
        const QString method = QStringLiteral("relinkAssetSource");
        if (!session) { fail(QStringLiteral("没有打开的工程"), method); return; }
        try {
            divisi::AssetRelinkRequest request;
            request.assetId = assetId.toStdString();
            request.sourcePath = fsPath(sourcePath);
            request.expectedSha256 = expectedSha256.toStdString();
            request.branch = branch.toStdString();
            request.expectedHead = expectedHead.toStdString();
            request.label = "重新连接素材";
            const auto result = session->relinkAssetSource(client, request);
            if (!result.ok) { fail(errorMessage(result), method); return; }
            succeed(QStringLiteral("素材已重新连接"), method, sessionResultJson(result));
        } catch (const std::exception& error) {
            fail(QStringLiteral("重新连接素材失败：%1").arg(QString::fromUtf8(error.what())), method);
        }
    }

    void replaceAsset(const QString& assetId, const QString& sourcePath,
                      bool confirmed, const QString& branch,
                      const QString& expectedHead) {
        const QString method = QStringLiteral("replaceAsset");
        if (!session) { fail(QStringLiteral("没有打开的工程"), method); return; }
        try {
            divisi::AssetReplacementRequest request;
            request.assetId = assetId.toStdString();
            request.sourcePath = fsPath(sourcePath);
            request.confirmed = confirmed;
            request.branch = branch.toStdString();
            request.expectedHead = expectedHead.toStdString();
            request.label = "替换素材";
            const auto result = session->replaceAsset(client, request);
            if (!result.ok) { fail(errorMessage(result), method); return; }
            succeed(QStringLiteral("素材已替换"), method, sessionResultJson(result));
        } catch (const std::exception& error) {
            fail(QStringLiteral("替换素材失败：%1").arg(QString::fromUtf8(error.what())), method);
        }
    }

    void selectBranchNamed(const QString& name) {
        if (!session) { fail(QStringLiteral("没有打开的工程")); return; }
        if (audioRecordingActive()) {
            fail(QStringLiteral("音频录制期间不能切换分支；请先使用录音停止操作"));
            return;
        }
        cancelEditGesture();
        if (parameterGestureActive && parameterGestureAutomationWriting)
            finishParameterGesture(false);
        clearAutomationWriteArm();
        const bool changingBranch = session->state(client).activeBranch != name.toStdString();
        const auto result = session->selectBranch(name.toStdString(), client);
        if (!result.ok) { fail(errorMessage(result)); return; }
        if (changingBranch) cancelAllTrialJobs();
        updateAudioWorkspaceContext();
        updateFreezeWorkspaceContext();
        if (audioWorkspace && audioWorkspaceAttached) {
            (void)audioWorkspace->dispatch(QStringLiteral("recording.refreshTakes"), QJsonObject{});
            updateAudioWorkspaceContext();
        }
        publishState(true, true);
        succeed(QStringLiteral("已切换分支：%1").arg(name));
    }

    void executeTransportAction(const std::function<bool(divisi::LiveRuntime&)>& action,
                                const QString& label) {
        if (!action(*live)) { fail(QStringLiteral("%1 请求未被实时引擎接受").arg(label)); return; }
        State state = captureState(false);
        state.statusText = label;
        state.errorText.clear();
        postState(std::move(state));
        postResult(true, {});
    }

    void applyDeferredTransportAction() {
        if (!deferredTransportAction) return;
        auto action = std::move(deferredTransportAction);
        const QString label = std::move(deferredTransportLabel);
        deferredTransportAction = {};
        deferredTransportLabel.clear();
        if (!audioAvailable || !live) {
            fail(QStringLiteral("MIDI Take 已结束，但音频连接中断，未执行%1").arg(label));
            return;
        }
        executeTransportAction(action, label);
    }

    void setTransport(const std::function<bool(divisi::LiveRuntime&)>& action,
                      const QString& label, bool closeTakeFirst = false) {
        if (audioRecordingActive()) {
            fail(QStringLiteral("音频录制期间不能操作传输；请先使用录音停止操作"));
            return;
        }
        if (!audioAvailable || !live) {
            fail(QStringLiteral("音频设备不可用；请检查 PipeWire 或使用正常音频启动"));
            return;
        }
        if (deferredTransportAction) {
            fail(QStringLiteral("已有传输操作等待 MIDI Take 结束"));
            return;
        }
        if (label != QStringLiteral("播放") &&
            parameterGestureActive && parameterGestureAutomationWriting)
            finishParameterGesture(false);
        if (closeTakeFirst && activeTake) {
            if (activeTake->awaitingTransportStart) {
                activeTake.reset();
            } else {
                if (!activeTake->stopRequested && !live->end_take(activeTake->numericId)) {
                    fail(QStringLiteral("实时引擎未接受 MIDI Take 结束标记；未执行%1").arg(label));
                    return;
                }
                activeTake->stopRequested = true;
                deferredTransportAction = action;
                deferredTransportLabel = label;
                succeed(QStringLiteral("MIDI Take 结束后将执行：%1").arg(label));
                return;
            }
        }
        executeTransportAction(action, label);
    }

    void seek(double qn) {
        if (audioRecordingActive()) {
            fail(QStringLiteral("音频录制期间不能定位；请先使用录音停止操作"));
            return;
        }
        if (!audioAvailable || !live || !session) { fail(QStringLiteral("音频设备不可用")); return; }
        if (!std::isfinite(qn) || qn < 0.0) { fail(QStringLiteral("播放位置无效")); return; }
        if (parameterGestureActive && parameterGestureAutomationWriting)
            finishParameterGesture(false);
        const auto project = currentProject();
        const auto transport = live->transport();
        const auto clock = clockFromJson(project, transport.sampleRate);
        if (!clock) { fail(QStringLiteral("工程音乐时钟无效，未执行定位")); return; }
        std::uint64_t frame = 0;
        try {
            frame = clock->frame_at_qn(static_cast<long double>(qn));
        } catch (...) {
            fail(QStringLiteral("播放位置超出实时引擎范围"));
            return;
        }
        const bool ok = live->seek(frame);
        if (!ok) { fail(QStringLiteral("实时引擎未接受定位请求")); return; }
        succeed(QStringLiteral("正在定位"));
    }

    void loop(bool enabled, double startQn, double endQn) {
        if (audioRecordingActive()) {
            fail(QStringLiteral("音频录制期间不能更改循环；请先使用录音停止操作"));
            return;
        }
        if (!session) { fail(QStringLiteral("没有打开的工程")); return; }
        const bool validRange = std::isfinite(startQn) && std::isfinite(endQn) &&
            startQn >= 0.0 && endQn > startQn;
        if (enabled && !validRange) {
            fail(QStringLiteral("循环范围无效"));
            return;
        }
        if (parameterGestureActive && parameterGestureAutomationWriting)
            finishParameterGesture(false);
        const auto startTime = musicalTimeFromQuarterNotes(startQn);
        const auto endTime = musicalTimeFromQuarterNotes(endQn);
        if (enabled && (!startTime || !endTime || *endTime <= *startTime)) {
            fail(QStringLiteral("循环范围无法精确表示"));
            return;
        }
        if (validRange && startTime && endTime) {
            loopSelectionStartQuarterNotes = startTime->quarterNotes();
            loopSelectionEndQuarterNotes = endTime->quarterNotes();
        }
        if (!live || !audioAvailable) {
            if (!enabled) {
                succeed(QStringLiteral("循环已关闭；选择范围已保留，无音频时不会走带"));
                return;
            }
            fail(QStringLiteral("音频设备不可用；循环范围已保留但未启用"));
            return;
        }
        const bool ok = enabled
            ? live->set_musical_loop(*startTime, *endTime,
                                     divisi::LoopMode::restartFromPreRoll)
            : live->clear_loop();
        if (!ok) { fail(QStringLiteral("实时引擎未接受循环设置")); return; }
        succeed(enabled ? QStringLiteral("循环已启用")
                        : QStringLiteral("循环已关闭；所选范围已保留"));
    }

    void runUndo(bool redo) {
        if (!session) { fail(QStringLiteral("没有打开的工程")); return; }
        const auto result = redo ? session->redo(client) : session->undo(client);
        if (!result.ok) { fail(errorMessage(result)); return; }
        publishState(false, true);
        succeed(redo ? QStringLiteral("已重做") : QStringLiteral("已撤销"));
    }
    QJsonObject stagedProjectProjection(const Json& project) const {
        const auto selected = [](const Json& source, std::initializer_list<const char*> fields) {
            Json result = Json::object();
            if (!source.is_object()) return result;
            for (const char* field : fields)
                if (source.contains(field)) result[field] = source.at(field);
            return result;
        };
        Json projection{
            {"sample_rate", project.value("sample_rate", 48'000)},
            {"tracks", Json::array()}, {"assets", Json::array()},
            {"patterns", Json::array()}, {"clips", Json::array()},
            {"automation", Json::array()},
            {"tempo_map", project.value("tempo_map", Json::array())},
            {"time_signature_map", project.value("time_signature_map", Json::array())},
        };
        for (const auto& track : project.value("tracks", Json::array()))
            projection["tracks"].push_back(selected(track, {"id", "name", "kind", "color", "order"}));
        for (const auto& asset : project.value("assets", Json::array()))
            projection["assets"].push_back(selected(asset, {"id", "sample_rate", "frames"}));
        for (const auto& pattern : project.value("patterns", Json::array())) {
            Json visual = selected(pattern, {"id", "loop_duration"});
            visual["notes"] = Json::array();
            for (const auto& note : pattern.value("notes", Json::array()))
                visual["notes"].push_back(selected(note, {"id", "start", "length", "pitch", "velocity"}));
            projection["patterns"].push_back(std::move(visual));
        }
        for (const auto& clip : project.value("clips", Json::array()))
            projection["clips"].push_back(selected(clip, {
                "id", "track_id", "pattern_id", "asset_id", "timebase", "start", "length",
                "source_offset", "source_start_frame", "source_end_frame", "absolute_frame_anchor",
                "absolute_duration_frames", "transpose", "gain", "loop"}));
        for (const auto& lane : project.value("automation", Json::array())) {
            Json visual = selected(lane, {"id", "target", "unit", "interpolation"});
            visual["points"] = Json::array();
            for (const auto& point : lane.value("points", Json::array()))
                visual["points"].push_back(selected(point, {"at", "value"}));
            projection["automation"].push_back(std::move(visual));
        }
        return toQJsonObject(projection);
    }

    bool refreshStagedMergePreviewProjection() {
        if (!session || stagedMergeTransactionId.isEmpty() || stagedMergeBranch.isEmpty()) {
            stagedMergePreviewData = {};
            return false;
        }
        Json response = rpc(QStringLiteral("inspect"), Json{
            {"branch", stagedMergeBranch.toStdString()},
            {"transaction_id", stagedMergeTransactionId.toStdString()},
            {"base_revision", stagedMergeBaseRevision.toStdString()},
            {"object", "project"},
        });
        const QString inspectError = rpcErrorText(response);
        const Json result = response.value("result", Json::object());
        if (!inspectError.isEmpty() ||
            !result.value("preview", false) ||
            qString(result.value("transaction_id", std::string{})) != stagedMergeTransactionId ||
            qString(result.value("base_revision", std::string{})) != stagedMergeBaseRevision) {
            const QString message = inspectError.isEmpty()
                ? QStringLiteral("暂存预览基线已失效，已清除可视提案")
                : safeReviewError(response, QStringLiteral("无法读取固定基线的合并预览"));
            discardStagedMergeQuietly();
            clearStagedMerge(message);
            fail(message);
            return false;
        }
        const QJsonObject previewProject = stagedProjectProjection(result.value("data", Json::object()));
        if (previewProject.isEmpty()) {
            const QString message = QStringLiteral("暂存预览没有可显示的音符、片段或自动化快照");
            discardStagedMergeQuietly();
            clearStagedMerge(message);
            fail(message);
            return false;
        }
        QJsonArray sources;
        for (const auto& sourceValue : stagedMergeState.value(QStringLiteral("sources")).toArray()) {
            const QJsonObject source = sourceValue.toObject();
            const QString branch = source.value(QStringLiteral("source_branch")).toString();
            const QString revision = source.value(QStringLiteral("source_revision")).toString();
            QString operatorName;
            if (!branch.isEmpty() && !revision.isEmpty()) {
                try {
                    const Json history = rpc(QStringLiteral("history"), Json{
                        {"branch", branch.toStdString()}, {"offset", 0}, {"limit", 1}});
                    const auto revisions = history.value("result", Json::object())
                        .value("revisions", Json::array());
                    if (!revisions.empty() &&
                        revisions.front().value("revision", std::string{}) == revision.toStdString())
                        operatorName = qString(revisions.front().value("author", std::string{}));
                } catch (...) {}
            }
            if (operatorName.isEmpty()) {
                const auto branches = session->branches(client);
                const auto found = std::find_if(branches.begin(), branches.end(),
                    [&](const divisi::BranchSnapshot& item) {
                        return item.name == branch.toStdString();
                    });
                if (found != branches.end()) operatorName = qString(found->author);
            }
            sources.append(QJsonObject{
                {QStringLiteral("source_branch"), branch},
                {QStringLiteral("operator"), operatorName.isEmpty()
                    ? QStringLiteral("未知操作者") : operatorName},
            });
        }
        stagedMergePreviewData = QJsonObject{
            {QStringLiteral("valid"), true},
            {QStringLiteral("project"), previewProject},
            {QStringLiteral("branch"), stagedMergeBranch},
            {QStringLiteral("base_revision"), stagedMergeExpectedHead},
            {QStringLiteral("sources"), sources},
            {QStringLiteral("label"), QStringLiteral("组合合并提案")},
        };
        return true;
    }
    void postStagedMergeState() {
        if (!owner || owner->shuttingDown_.load(std::memory_order_acquire)) return;
        const QJsonObject stage = stagedMergeState;
        const bool busy = stagedMergeBusy;
        const QString error = stagedMergeError;
        const std::uint64_t epoch = projectEpoch;
        QJsonObject preview = stagedMergePreviewData;
        if (stage.isEmpty() || owner->reviewBlind_.load(std::memory_order_acquire) ||
            preview.value(QStringLiteral("branch")).toString() != cachedBranch ||
            preview.value(QStringLiteral("base_revision")).toString() != cachedRevision)
            preview = {};
        QJsonArray previews;
        if (!stage.isEmpty()) {
            previews.append(QJsonObject{
                {QStringLiteral("branch"), stage.value(QStringLiteral("branch"))},
                {QStringLiteral("base_revision"), stage.value(QStringLiteral("base_revision"))},
                {QStringLiteral("transaction_id"), stage.value(QStringLiteral("transaction_id"))},
                {QStringLiteral("label"), stage.value(QStringLiteral("label"))},
            });
        }
        const QPointer<StudioController> guard(owner);
        QMetaObject::invokeMethod(owner, [guard, stage, busy, error, epoch, previews, preview] {
            if (!guard || guard->projectEpoch() != epoch) return;
            guard->applyStagedMergeState(stage, busy, error);
            if (guard->reviewBlind_.load(std::memory_order_acquire) ||
                guard->branchName_ != preview.value(QStringLiteral("branch")).toString() ||
                guard->revisionId_ != preview.value(QStringLiteral("base_revision")).toString())
                guard->applyStagedMergePreview({});
            else
                guard->applyStagedMergePreview(preview);
            guard->publishTrustedPreviews(previews);
        }, Qt::QueuedConnection);
    }

    void clearStagedMerge(QString error = {}) {
        stagedMergeState = {};
        stagedMergePreviewData = {};
        stagedMergeTransactionId.clear();
        stagedMergeBranch.clear();
        stagedMergeBaseRevision.clear();
        stagedMergeExpectedHead.clear();
        stagedMergeBusy = false;
        stagedMergeError = std::move(error);
        postStagedMergeState();
    }
    void stagedMergeFailure(const QString& error, bool preserveBusy = false) {
        stagedMergeError = error;
        if (!preserveBusy) stagedMergeBusy = false;
        postStagedMergeState();
        fail(error);
    }

    void discardStagedMergeQuietly() {
        if (!session || stagedMergeTransactionId.isEmpty() || stagedMergeBranch.isEmpty()) return;
        try {
            (void)rpcResult(QStringLiteral("discard"), Json{
                {"branch", stagedMergeBranch.toStdString()},
                {"transaction_id", stagedMergeTransactionId.toStdString()},
                {"base_revision", stagedMergeBaseRevision.toStdString()},
                {"idempotency_key", ("studio.staged.discard." + uuid()).toStdString()},
            });
        } catch (...) {}
    }

    void previewStagedMerge(const QString& targetBranch, const QString& expectedHead,
                            const QJsonArray& sourceArray) {
        if (!session) {
            stagedMergeFailure(QStringLiteral("没有打开的工程"));
            return;
        }
        if (stagedMergeBusy) {
            stagedMergeFailure(QStringLiteral("已有合并预览正在生成"), true);
            return;
        }
        if (targetBranch.isEmpty() || expectedHead.isEmpty() ||
            sourceArray.isEmpty() || sourceArray.size() > 2) {
            stagedMergeFailure(QStringLiteral("合并预览需要目标分支、准确版本和一到两个来源"));
            return;
        }
        try {
            const auto branches = session->branches(client);
            const auto target = std::find_if(branches.begin(), branches.end(),
                [&](const divisi::BranchSnapshot& branch) {
                    return branch.name == targetBranch.toStdString();
                });
            if (target == branches.end()) {
                stagedMergeFailure(QStringLiteral("合并目标分支不存在"));
                return;
            }
            if (target->headRevision != expectedHead.toStdString()) {
                discardStagedMergeQuietly();
                const QString message = QStringLiteral("目标分支版本已变化，请刷新后重新预览");
                clearStagedMerge(message);
                fail(message);
                return;
            }
            discardStagedMergeQuietly();
            clearStagedMerge();
            stagedMergeBusy = true;
            stagedMergeError.clear();
            postStagedMergeState();
            const QString idempotencyKey = QStringLiteral("studio.staged.preview.") + uuid();
            Json params{
                {"target_branch", targetBranch.toStdString()},
                {"expected_head", expectedHead.toStdString()},
                {"preview", true},
                {"sources", fromQJsonObject(
                    QJsonObject{{QStringLiteral("sources"), sourceArray}}).at("sources")},
                {"idempotency_key", idempotencyKey.toStdString()},
            };
            Json response = rpc(QStringLiteral("merge"), params);
            const QString error = rpcErrorText(response);
            if (!error.isEmpty()) {
                stagedMergeFailure(safeReviewError(
                    response, QStringLiteral("组合合并预览失败；请检查显式选择与分支版本")));
                return;
            }
            const Json result = response.value("result", Json::object());
            const std::string transaction = result.value("transaction_id", std::string{});
            const std::string branch = result.value("branch", std::string{});
            const std::string base = result.value("base_revision", std::string{});
            if (transaction.empty() || branch.empty() || base.empty() ||
                !result.value("preview", false)) {
                stagedMergeFailure(QStringLiteral("Session未返回有效的暂存合并事务"));
                return;
            }
            stagedMergeTransactionId = qString(transaction);
            stagedMergeBranch = qString(branch);
            stagedMergeBaseRevision = qString(base);
            stagedMergeExpectedHead = expectedHead;
            stagedMergeBusy = false;
            stagedMergeError.clear();
            stagedMergeState = QJsonObject{
                {QStringLiteral("branch"), stagedMergeBranch},
                {QStringLiteral("base_revision"), stagedMergeBaseRevision},
                {QStringLiteral("transaction_id"), stagedMergeTransactionId},
                {QStringLiteral("label"), QStringLiteral("组合合并提案")},
                {QStringLiteral("expected_head"), stagedMergeExpectedHead},
                {QStringLiteral("sources"), toQJsonArray(result.value("sources", Json::array()))},
                {QStringLiteral("project_epoch"), static_cast<double>(projectEpoch)},
                {QStringLiteral("preview"), true},
            };
            if (!refreshStagedMergePreviewProjection()) return;
            postStagedMergeState();
            succeed(QStringLiteral("组合合并预览已生成"));
        } catch (const std::exception& error) {
            stagedMergeFailure(QStringLiteral("无法生成组合合并预览：%1")
                .arg(QString::fromUtf8(error.what())));
        }
    }

    void commitStagedMerge(const QString& transactionId, const QString& expectedHead) {
        if (!session || stagedMergeTransactionId.isEmpty()) {
            stagedMergeFailure(QStringLiteral("当前没有可提交的合并预览"));
            return;
        }
        if (transactionId != stagedMergeTransactionId ||
            expectedHead != stagedMergeExpectedHead) {
            stagedMergeFailure(QStringLiteral("合并事务或目标基线已变化，拒绝提交"));
            return;
        }
        const auto branches = session->branches(client);
        const auto target = std::find_if(branches.begin(), branches.end(),
            [&](const divisi::BranchSnapshot& branch) {
                return branch.name == stagedMergeBranch.toStdString();
            });
        if (target == branches.end() || target->headRevision != expectedHead.toStdString()) {
            discardStagedMergeQuietly();
            const QString message = QStringLiteral("目标分支版本已变化，合并预览已失效");
            clearStagedMerge(message);
            fail(message);
            return;
        }
        try {
            Json response = rpc(QStringLiteral("commit"), Json{
                {"branch", stagedMergeBranch.toStdString()},
                {"transaction_id", transactionId.toStdString()},
                {"expected_head", expectedHead.toStdString()},
                {"idempotency_key",
                    (QStringLiteral("studio.staged.commit.") + uuid()).toStdString()},
            });
            const QString error = rpcErrorText(response);
            if (!error.isEmpty()) {
                const Json rpcError = response.value("error", Json::object());
                const Json data = rpcError.contains("data") && rpcError["data"].is_object()
                    ? rpcError["data"] : Json::object();
                const std::string code = data.value("code", std::string{});
                const QString message = safeReviewError(
                    response, QStringLiteral("无法提交组合合并预览"));
                if (code == "STALE_REVISION" || code == "HUMAN_OVERRIDE") {
                    discardStagedMergeQuietly();
                    clearStagedMerge(message);
                    fail(message);
                } else {
                    stagedMergeFailure(message);
                }
                return;
            }
            const Json result = response.value("result", Json::object());
            clearStagedMerge();
            publishState(false, true);
            succeed(QStringLiteral("组合合并提案已提交"), QStringLiteral("commit"), result);
        } catch (const std::exception& error) {
            stagedMergeFailure(QStringLiteral("提交组合合并预览失败：%1")
                .arg(QString::fromUtf8(error.what())));
        }
    }

    void discardStagedMerge(const QString& transactionId) {
        if (!session || stagedMergeTransactionId.isEmpty()) {
            stagedMergeFailure(QStringLiteral("当前没有可丢弃的合并预览"));
            return;
        }
        if (transactionId != stagedMergeTransactionId) {
            stagedMergeFailure(QStringLiteral("合并事务已变化，拒绝丢弃"));
            return;
        }
        try {
            Json response = rpc(QStringLiteral("discard"), Json{
                {"branch", stagedMergeBranch.toStdString()},
                {"transaction_id", transactionId.toStdString()},
                {"base_revision", stagedMergeBaseRevision.toStdString()},
                {"idempotency_key",
                    (QStringLiteral("studio.staged.discard.") + uuid()).toStdString()},
            });
            const QString error = rpcErrorText(response);
            if (!error.isEmpty()) {
                const Json rpcError = response.value("error", Json::object());
                const Json data = rpcError.contains("data") && rpcError["data"].is_object()
                    ? rpcError["data"] : Json::object();
                if (data.value("code", std::string{}) == "NOT_FOUND") {
                    const QString message = QStringLiteral("合并事务已过期");
                    clearStagedMerge(message);
                    fail(message);
                } else {
                    stagedMergeFailure(safeReviewError(
                        response, QStringLiteral("无法丢弃合并预览")));
                }
                return;
            }
            clearStagedMerge();
            succeed(QStringLiteral("合并预览已丢弃"));
        } catch (const std::exception& error) {
            stagedMergeFailure(QStringLiteral("丢弃组合合并预览失败：%1")
                .arg(QString::fromUtf8(error.what())));
        }
    }


    void runServiceRequest(const QString& method, const QJsonObject& input) {
        if (!session) { fail(QStringLiteral("没有打开的工程"), method); return; }
        const bool readOnlyRequest =
            method == QStringLiteral("branches") || method == QStringLiteral("history") ||
            method == QStringLiteral("diff") || method == QStringLiteral("inspect");
        if (cachedReadOnlyRecovery && !readOnlyRequest) {
            fail(QStringLiteral(
                "当前工程含未解析的外部设备，处于只读恢复状态；此操作未执行。"),
                method);
            return;
        }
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
        const bool targetedReverse = method == QStringLiteral("rewind") &&
            params.contains("reverse_revision");
        const bool mutating = method == QStringLiteral("branch") || method == QStringLiteral("merge") || method == QStringLiteral("rewind");
        if (mutating && !params.contains("idempotency_key")) params["idempotency_key"] = "studio." + uuid().toStdString();
        if (method == QStringLiteral("branch") && !params.contains("from_revision")) params["from_revision"] = service.headRevision;
        if (method == QStringLiteral("merge") && !params.contains("expected_head")) {
            const std::string target = params.value("target_branch", service.activeBranch);
            for (const auto& branch : session->branches(client)) {
                if (branch.name == target) { params["expected_head"] = branch.headRevision; break; }
            }
        }
        if (method == QStringLiteral("rewind") && !params.contains("target_branch") &&
            !(targetedReverse && params.contains("branch")))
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

    bool dispatchBatch(const QJsonArray& operations, const QString& label,
                       const QString& expectedHead, const QString& branch,
                       const QString& requestId = {}) {
        if (!session) { fail(QStringLiteral("没有打开的工程"), {}, requestId); return false; }
        if (operations.isEmpty()) { fail(QStringLiteral("批量编辑没有任何操作"), {}, requestId); return false; }
        if (expectedHead.isEmpty() || branch.isEmpty()) {
            fail(QStringLiteral("批量编辑缺少分支或 expected head"), {}, requestId);
            return false;
        }
        try {
            const auto service = session->state(client);
            if (service.activeBranch != branch.toStdString() ||
                service.headRevision != expectedHead.toStdString()) {
                fail(QStringLiteral("工程版本已变化；批量编辑已拒绝，未自动重基"), {}, requestId);
                return false;
            }
            const Json operationList =
                fromQJsonObject(QJsonObject{{QStringLiteral("operations"), operations}}).at("operations");
            Json editParams{{"branch", branch.toStdString()},
                            {"base_revision", expectedHead.toStdString()},
                            {"idempotency_key", "studio.batch.edit." + uuid().toStdString()},
                            {"label", label.isEmpty() ? "批量编辑" : label.toStdString()},
                            {"ops", operationList}};
            QString error;
            const auto [editOk, editResult] = rpcResult(QStringLiteral("edit"), editParams, &error);
            if (!editOk) { fail(error, {}, requestId); return false; }
            const std::string transactionId = editResult.value("transaction_id", std::string{});
            if (transactionId.empty()) {
                fail(QStringLiteral("Session 未返回批量编辑事务标识"), {}, requestId);
                return false;
            }
            Json commitParams{{"branch", branch.toStdString()},
                              {"transaction_id", transactionId},
                              {"expected_head", expectedHead.toStdString()},
                              {"idempotency_key", "studio.batch.commit." + uuid().toStdString()}};
            const auto [commitOk, commitResult] = rpcResult(QStringLiteral("commit"), commitParams, &error);
            if (!commitOk) { fail(error, {}, requestId); return false; }
            lastError.clear();
            publishState(false, true);
            postResult(true, {}, requestId);
            postServiceResult(QStringLiteral("commit"), commitResult);
            return true;
        } catch (const std::exception& error) {
            fail(QStringLiteral("批量编辑事务失败：%1").arg(QString::fromUtf8(error.what())),
                 {}, requestId);
            return false;
        }
    }
    bool applyTakeOperationsAtBase(const RetainedTakePlan& retained, const QString& label) {
        const divisi::TakePlan& plan = retained.plan;
        if (repositoryIdentity() != retained.repositoryRoot) {
            fail(QStringLiteral("MIDI Take 基线工程库身份已变化；计划保留，未提交到其他工程"));
            return false;
        }
        if (!session) { fail(QStringLiteral("没有打开的工程")); return false; }
        if (plan.takeId.empty() || !plan.operations.is_array() || plan.operations.empty()) {
            fail(QStringLiteral("MIDI Take 计划没有可提交的操作"));
            return false;
        }
        try {
            const auto service = session->state(client);
            const QJsonObject project = currentProject();
            const std::string projectId = project.value(QStringLiteral("id")).toString().toStdString();
            if (!plan.matchesBase(projectId, service.activeBranch, service.headRevision)) {
                fail(QStringLiteral("MIDI Take 基线已变化；计划已保留，未按新版本重建"));
                return false;
            }
            const std::string takeId = plan.takeId;
            Json editParams{{"branch", plan.branch}, {"base_revision", plan.expectedHead},
                            {"idempotency_key", "studio.take.edit." + takeId},
                            {"label", label.toStdString()}, {"ops", plan.operations}};
            QString error;
            const auto [editOk, editResult] = rpcResult(QStringLiteral("edit"), editParams, &error);
            if (!editOk) { fail(error); return false; }
            const std::string transactionId = editResult.value("transaction_id", std::string{});
            if (transactionId.empty()) {
                fail(QStringLiteral("Session 未返回 MIDI Take 事务标识"));
                return false;
            }
            Json commitParams{{"branch", plan.branch}, {"transaction_id", transactionId},
                              {"expected_head", plan.expectedHead},
                              {"idempotency_key", "studio.take.commit." + takeId}};
            const auto [commitOk, commitResult] = rpcResult(QStringLiteral("commit"), commitParams, &error);
            if (!commitOk) { fail(error); return false; }
            lastError.clear();
            if (editScope == QStringLiteral("this_copy")) editScope = QStringLiteral("shared");
            publishState(false, true);
            postResult(true, {});
            postServiceResult(QStringLiteral("commit"), commitResult);
            return true;
        } catch (const std::exception& error) {
            fail(QStringLiteral("提交 MIDI Take 失败：%1").arg(QString::fromUtf8(error.what())));
            return false;
        }
    }
    void submitTakePlan(const QString& takeId, bool acceptPartial, bool explicitRetry) {
        const auto found = retainedTakePlans.find(takeId.toStdString());
        if (found == retainedTakePlans.end()) {
            fail(QStringLiteral("找不到保留的 MIDI Take"));
            return;
        }
        RetainedTakePlan& retained = found->second;
        if (repositoryIdentity() != retained.repositoryRoot) {
            const QString message =
                QStringLiteral("MIDI Take 基线工程库身份已变化；计划保留，未提交到其他工程");
            retained.status = QStringLiteral("stale");
            retained.lastError = message;
            fail(message);
            publishState(false);
            return;
        }
        if (explicitRetry && !retained.submissionAttempted) {
            fail(QStringLiteral("该 MIDI Take 尚未提交；不需要重试"));
            return;
        }
        if (!explicitRetry && retained.submissionAttempted) {
            fail(QStringLiteral("该 MIDI Take 已尝试提交；不会自动重复提交"));
            return;
        }
        if (retained.plan.state == divisi::TakePlanState::incomplete && acceptPartial)
            retained.partialAccepted = true;
        if (!retained.plan.commitEligible(retained.partialAccepted)) {
            const QString reason = qString(retained.plan.error);
            fail(retained.plan.state == divisi::TakePlanState::incomplete
                ? QStringLiteral("MIDI Take 不完整；请显式接受部分录音后提交")
                : (reason.isEmpty() ? QStringLiteral("MIDI Take 计划不可提交") : reason));
            return;
        }

        retained.submissionAttempted = true;
        ++retained.attempts;
        retained.status = QStringLiteral("committing");
        retained.lastError.clear();
        const QString trackName = trackDisplayName(
            cachedProject, qString(retained.plan.trackId));
        const QString label = retained.plan.state == divisi::TakePlanState::incomplete
            ? QStringLiteral("提交部分 MIDI Take · %1").arg(trackName)
            : QStringLiteral("录制 MIDI Take · %1").arg(trackName);
        const bool committed = applyTakeOperationsAtBase(retained, label);
        if (committed) {
            retainedTakePlans.erase(found);
            lastError.clear();
            succeed(QStringLiteral("MIDI Take 已提交"));
            return;
        }
        const auto failed = retainedTakePlans.find(takeId.toStdString());
        if (failed != retainedTakePlans.end()) {
            failed->second.lastError = lastError;
            const QString message = lastError.toLower();
            failed->second.status = message.contains(QStringLiteral("基线")) ||
                                    message.contains(QStringLiteral("stale")) ||
                                    message.contains(QStringLiteral("conflict"))
                ? QStringLiteral("stale") : QStringLiteral("failed");
        }
        publishState(false);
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
            const QJsonArray clips = project.value(QStringLiteral("clips")).toArray();
            for (const auto& id : selected) {
                const auto found = std::find_if(clips.begin(), clips.end(), [&](const QJsonValue& value) {
                    return value.toObject().value(QStringLiteral("id")).toString() == id;
                });
                if (found == clips.end()) continue;
                const QJsonObject source = found->toObject();
                const QString newId = generatedId(QStringLiteral("clip"));
                const bool absolute =
                    source.value(QStringLiteral("timebase")).toString() == QStringLiteral("absolute");
                double startQn = 0.0;
                std::optional<std::uint64_t> absoluteEndFrame;
                std::optional<divisi::MusicalTime> absoluteEndTime;
                if (absolute) {
                    const auto anchor = unsignedJsonValue(source.value(QStringLiteral("absolute_frame_anchor")));
                    const auto duration = unsignedJsonValue(source.value(QStringLiteral("absolute_duration_frames")));
                    const auto clock = clockFromJson(project);
                    if (!anchor || !duration || *duration == 0 ||
                        *duration > std::numeric_limits<std::uint64_t>::max() - *anchor || !clock) {
                        fail(QStringLiteral("绝对片段的帧范围无效，无法粘贴副本"));
                        return;
                    }
                    absoluteEndFrame = *anchor + *duration;
                    absoluteEndTime = clock->time_at_frame(*absoluteEndFrame);
                    if (!absoluteEndTime) {
                        fail(QStringLiteral("绝对片段结束帧无法映射到工程音乐时间"));
                        return;
                    }
                    startQn = absoluteEndTime->quarterNotes();
                } else {
                    startQn = quarterNotes(source.value(QStringLiteral("start"))) +
                              quarterNotes(source.value(QStringLiteral("length")));
                }
                if (!std::isfinite(startQn) || startQn < 0.0) {
                    fail(QStringLiteral("片段副本的新位置无效"));
                    return;
                }
                if (!source.value(QStringLiteral("asset_id")).toString().isEmpty()) {
                    Json body = fromQJsonObject(source);
                    body["id"] = newId.toStdString();
                    body["start"] = absolute
                        ? Json{{"numerator", absoluteEndTime->numerator},
                               {"denominator", absoluteEndTime->denominator}}
                        : rationalTime(startQn);
                    if (absolute) body["absolute_frame_anchor"] = *absoluteEndFrame;
                    operations.push_back({{"op", "clip.create"}, {"clip", std::move(body)}});
                } else if (!source.value(QStringLiteral("pattern_id")).toString().isEmpty()) {
                    const QString scope = editScope == QStringLiteral("this_copy")
                        ? QStringLiteral("independent") : QStringLiteral("shared");
                    Json op{{"op", "clip.copy"}, {"clip_id", id.toStdString()}, {"id", newId.toStdString()},
                            {"scope", scope.toStdString()}};
                    if (!absolute) op["start"] = rationalTime(startQn);
                    if (scope == QStringLiteral("independent"))
                        op["new_pattern_id"] = generatedId(QStringLiteral("pattern")).toStdString();
                    operations.push_back(std::move(op));
                } else {
                    fail(QStringLiteral("片段没有可复制的素材或 Pattern"));
                    return;
                }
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

    void cancelLiveTrackFaderGesture() noexcept {
        if (live && liveTrackFaderGesture)
            (void)live->track_fader_gesture_cancel(*liveTrackFaderGesture);
        liveTrackFaderGesture.reset();
    }

    void beginLiveTrackFaderGesture(const QString& projectId, const QString& branch,
                                    const QString& revision, const QString& trackId,
                                    double value) {
        if (!live || liveTrackFaderGesture || !std::isfinite(value)) return;
        divisi::LiveTrackFaderGesture gesture;
        gesture.projectId = projectId.toStdString();
        gesture.branch = branch.toStdString();
        gesture.revision = revision.toStdString();
        gesture.trackId = trackId.toStdString();
        gesture.generation = nextTrackFaderGestureGeneration++;
        if (gesture.generation == 0) gesture.generation = nextTrackFaderGestureGeneration++;
        gesture.value = value;
        if (live->track_fader_gesture_begin(gesture))
            liveTrackFaderGesture = std::move(gesture);
    }

    bool changeLiveTrackFaderGesture(double value) {
        if (!live || !liveTrackFaderGesture) return true;
        if (!std::isfinite(value)) return false;
        auto gesture = *liveTrackFaderGesture;
        gesture.value = value;
        if (!live->track_fader_gesture_change(gesture)) {
            cancelLiveTrackFaderGesture();
            return false;
        }
        liveTrackFaderGesture = std::move(gesture);
        return true;
    }

    void endLiveTrackFaderGesture(double value) {
        if (!live || !liveTrackFaderGesture || !std::isfinite(value)) {
            liveTrackFaderGesture.reset();
            return;
        }
        auto gesture = *liveTrackFaderGesture;
        gesture.value = value;
        liveTrackFaderGesture.reset();
        if (!live->track_fader_gesture_end(gesture))
            fail(QStringLiteral("推子已提交，但 Live 未确认活动图与新基值的无跳变交接"));
    }

    void beginEditGesture(const QString& kind, const QJsonObject& target, const QJsonObject& initial) {
        if (audioRecordingActive()) {
            fail(QStringLiteral("音频录制期间不能开始编辑手势"));
            return;
        }
        if (!gestureKind.isEmpty() || !timelineGestureLeaseToken.empty()) cancelEditGesture();
        if (!session) { fail(QStringLiteral("没有打开的工程")); return; }

        std::vector<std::string> clipIds;
        std::vector<std::string> noteIds;
        std::vector<std::string> trackIds;
        std::vector<std::string> automationIds;
        const auto idsFrom = [](const QJsonObject& object, const QString& arrayKey,
                                const QString& singleKey, const QString& fallbackKey) {
            QStringList ids;
            QSet<QString> seen;
            for (const auto& value : object.value(arrayKey).toArray()) {
                if (!value.isString()) continue;
                const QString id = value.toString();
                if (!id.isEmpty() && !seen.contains(id)) {
                    seen.insert(id);
                    ids.push_back(id);
                }
            }
            if (ids.isEmpty()) {
                const QString id = object.value(singleKey).toString(object.value(fallbackKey).toString());
                if (!id.isEmpty()) ids.push_back(id);
            }
            std::vector<std::string> result;
            result.reserve(static_cast<std::size_t>(ids.size()));
            for (const auto& id : ids) result.push_back(id.toStdString());
            return result;
        };
        const bool clipGesture = kind == QStringLiteral("clip.move") ||
            kind == QStringLiteral("clip-move") || kind == QStringLiteral("clip.resize") ||
            kind == QStringLiteral("clip-resize");
        const bool noteGesture = kind == QStringLiteral("note.move") ||
            kind == QStringLiteral("note.resize") || kind == QStringLiteral("note.velocity") ||
            kind == QStringLiteral("note-resize");
        const bool trackFaderGesture = kind == QStringLiteral("track.fader");
        const bool automationPointGesture = kind == QStringLiteral("automation.point");
        if (clipGesture) clipIds = idsFrom(target, QStringLiteral("clip_ids"),
                                           QStringLiteral("clip_id"), QStringLiteral("id"));
        if (noteGesture) noteIds = idsFrom(target, QStringLiteral("note_ids"),
                                           QStringLiteral("note_id"), QStringLiteral("id"));
        if (trackFaderGesture) trackIds = idsFrom(target, {}, QStringLiteral("track_id"), {});
        if (automationPointGesture)
            automationIds = idsFrom(target, {}, QStringLiteral("automation_id"), {});
        if (clipGesture || noteGesture || trackFaderGesture || automationPointGesture) {
            if (cachedProject.isEmpty() || cachedBranch.isEmpty() || cachedRevision.isEmpty()) {
                fail(QStringLiteral("时间线工程尚未同步，无法开始拖动"));
                return;
            }
            const auto service = session->state(client);
            if (cachedBranch != qString(service.activeBranch) ||
                cachedRevision != qString(service.headRevision)) {
                fail(QStringLiteral("时间线目标已更新，请重新开始拖动"));
                return;
            }
            const QString requestedBranch = target.value(QStringLiteral("branch"))
                .toString(cachedBranch);
            const QString requestedHead = target.value(QStringLiteral("expected_head"))
                .toString(cachedRevision);
            if (requestedBranch != cachedBranch || requestedHead != cachedRevision) {
                fail(QStringLiteral("手势分支或 expected head 已过期，请重新开始拖动"));
                return;
            }
            const std::string branch = cachedBranch.toStdString();
            const std::string expectedHead = cachedRevision.toStdString();
            const QString noteClipId = noteGesture
                ? target.value(QStringLiteral("clip_id")).toString() : QString{};
            const QString patternId = noteGesture
                ? target.value(QStringLiteral("pattern_id")).toString() : QString{};
            auto [lease, result] = session->beginTimelineObjectLease(
                client, branch, expectedHead, clipIds, noteClipId.toStdString(),
                patternId.toStdString(), noteIds, trackIds, automationIds);
            if (!result.ok) { fail(errorMessage(result)); return; }
            timelineGestureLeaseToken = std::move(lease);
            timelineGestureLeaseBranch = qString(result.branch);
            timelineGestureLeaseHead = cachedRevision;
            timelineGestureProjectEpoch = projectEpoch;
            if (trackFaderGesture) {
                beginLiveTrackFaderGesture(qString(service.projectId), cachedBranch,
                    cachedRevision, target.value(QStringLiteral("track_id")).toString(),
                    initial.value(QStringLiteral("fader_db")).toDouble(
                        std::numeric_limits<double>::quiet_NaN()));
            }
        }
        gestureKind = kind;
        gestureTarget = target;
        gestureInitial = initial;
        gestureValues = initial;
    }

    void updateEditGesture(const QJsonObject& values) {
        if (gestureKind.isEmpty()) return;
        if (gestureKind == QStringLiteral("track.fader") &&
            values.contains(QStringLiteral("fader_db"))) {
            if (!changeLiveTrackFaderGesture(values.value(QStringLiteral("fader_db")).toDouble(
                    std::numeric_limits<double>::quiet_NaN()))) {
                cancelEditGesture();
                fail(QStringLiteral("Live 拒绝推子手势预览；手势已回滚且未提交"));
                return;
            }
        }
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
        const auto projectClock = clockFromJson(project);
        const auto clipStartQuarterNotes = [&projectClock](const QJsonObject& clip)
            -> std::optional<double> {
            if (clip.value(QStringLiteral("timebase")).toString() != QStringLiteral("absolute"))
                return quarterNotes(clip.value(QStringLiteral("start")));
            const auto anchor = unsignedJsonValue(clip.value(QStringLiteral("absolute_frame_anchor")));
            if (!anchor || !projectClock) return std::nullopt;
            const auto time = projectClock->time_at_frame(*anchor);
            return time ? std::optional<double>(time->quarterNotes()) : std::nullopt;
        };
        double delta = args.value(QStringLiteral("deltaStartQuarterNotes")).toDouble(
            args.value(QStringLiteral("delta_start")).toDouble(std::numeric_limits<double>::quiet_NaN()));
        if (!std::isfinite(delta) && args.contains(QStringLiteral("startQuarterNotes"))) {
            const QString anchorId = args.value(QStringLiteral("clip_id")).toString();
            const auto anchor = std::find_if(clips.begin(), clips.end(), [&](const QJsonValue& value) {
                return value.toObject().value(QStringLiteral("id")).toString() == anchorId;
            });
            if (anchor != clips.end()) {
                const auto anchorStart = clipStartQuarterNotes(anchor->toObject());
                if (!anchorStart) { fail(QStringLiteral("片段锚点时间无效")); return; }
                delta = args.value(QStringLiteral("startQuarterNotes")).toDouble() - *anchorStart;
            }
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
            const auto sourceStart = clipStartQuarterNotes(source);
            const double start = std::isfinite(delta)
                ? sourceStart ? *sourceStart + delta : std::numeric_limits<double>::quiet_NaN()
                : args.value(QStringLiteral("startQuarterNotes")).toDouble();
            if (!std::isfinite(start) || start < 0.0) {
                fail(QStringLiteral("片段的新位置无效"));
                return;
            }
            Json operation{{"op", "clip.move"}, {"clip_id", id.toStdString()},
                           {"start", rationalTime(start)}};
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
        const QJsonObject target = gestureTarget;
        QJsonObject args = target;
        for (auto it = gestureValues.begin(); it != gestureValues.end(); ++it) args.insert(it.key(), it.value());
        const QJsonObject initial = gestureInitial;
        const QJsonObject values = gestureValues;
        const std::string leaseToken = timelineGestureLeaseToken;
        const QString leaseBranch = timelineGestureLeaseBranch;
        const QString leaseHead = timelineGestureLeaseHead;
        const std::uint64_t leaseEpoch = timelineGestureProjectEpoch;
        gestureKind.clear();
        gestureTarget = {};
        gestureInitial = {};
        gestureValues = {};
        timelineGestureLeaseToken.clear();
        timelineGestureLeaseBranch.clear();
        timelineGestureLeaseHead.clear();
        timelineGestureProjectEpoch = 0;
        if (!leaseToken.empty()) {
            if (!session) {
                cancelLiveTrackFaderGesture();
                fail(QStringLiteral("时间线手势失去工程会话，未提交"));
                return;
            }
            try {
                const auto service = session->state(client);
                if (leaseEpoch != projectEpoch || leaseBranch != qString(service.activeBranch)) {
                    (void)session->endTimelineObjectLease(client, leaseToken);
                    cancelLiveTrackFaderGesture();
                    fail(QStringLiteral("分支或工程已切换，时间线手势已取消"));
                    return;
                }
                if ((kind == QStringLiteral("track.fader") ||
                     kind == QStringLiteral("automation.point")) &&
                    leaseHead != qString(service.headRevision)) {
                    (void)session->endTimelineObjectLease(client, leaseToken);
                    cancelLiveTrackFaderGesture();
                    fail(QStringLiteral("工程版本在手势期间已变化；请重新拖动"));
                    return;
                }
                const auto released = session->endTimelineObjectLease(client, leaseToken);
                if (!released.ok) {
                    cancelLiveTrackFaderGesture();
                    fail(errorMessage(released));
                    return;
                }
            } catch (const std::exception& error) {
                try { (void)session->endTimelineObjectLease(client, leaseToken); } catch (...) {}
                cancelLiveTrackFaderGesture();
                fail(QStringLiteral("释放时间线手势编辑权失败：%1")
                         .arg(QString::fromUtf8(error.what())));
                return;
            }
        }
        if (kind == QStringLiteral("clip.move") || kind == QStringLiteral("clip-move")) {
            moveClipGesture(args);
        } else if (kind == QStringLiteral("clip.resize") || kind == QStringLiteral("clip-resize")) {
            resizeClipGesture(args);
        } else if (kind == QStringLiteral("track.fader")) {
            const QString trackId = target.value(QStringLiteral("track_id")).toString();
            const double faderDb = values.value(QStringLiteral("fader_db"))
                .toDouble(std::numeric_limits<double>::quiet_NaN());
            if (trackId.isEmpty() || !std::isfinite(faderDb)) {
                cancelLiveTrackFaderGesture();
                fail(QStringLiteral("推子手势目标无效"));
                return;
            }
            const bool committed = dispatchBatch(QJsonArray{QJsonObject{
                {QStringLiteral("op"), QStringLiteral("track.update")},
                {QStringLiteral("track_id"), trackId},
                {QStringLiteral("fields"), QJsonObject{{QStringLiteral("fader_db"), faderDb}}}}},
                QStringLiteral("调整混音推子"), leaseHead, leaseBranch);
            if (committed) endLiveTrackFaderGesture(faderDb);
            else cancelLiveTrackFaderGesture();
        } else if (kind == QStringLiteral("automation.point")) {
            const QString automationId = target.value(QStringLiteral("automation_id")).toString();
            const QString unit = target.value(QStringLiteral("unit")).toString();
            const double oldAt = initial.value(QStringLiteral("at"))
                .toDouble(std::numeric_limits<double>::quiet_NaN());
            const double oldValue = initial.value(QStringLiteral("value"))
                .toDouble(std::numeric_limits<double>::quiet_NaN());
            const double newAt = values.value(QStringLiteral("at"))
                .toDouble(std::numeric_limits<double>::quiet_NaN());
            const double newValue = values.value(QStringLiteral("value"))
                .toDouble(std::numeric_limits<double>::quiet_NaN());
            if (automationId.isEmpty() || !std::isfinite(oldAt) ||
                !std::isfinite(oldValue) || !std::isfinite(newAt) ||
                !std::isfinite(newValue)) {
                fail(QStringLiteral("自动化点手势目标无效"));
                return;
            }
            QJsonArray operations;
            if (std::abs(oldAt - newAt) <= 1e-8) {
                if (std::abs(oldValue - newValue) <= 1e-10) return;
                operations.append(QJsonObject{
                    {QStringLiteral("op"), QStringLiteral("automation.point.set")},
                    {QStringLiteral("automation_id"), automationId},
                    {QStringLiteral("at"), toQJsonObject(rationalTime(oldAt))},
                    {QStringLiteral("value"), newValue},
                    {QStringLiteral("unit"), unit}});
            } else {
                operations.append(QJsonObject{
                    {QStringLiteral("op"), QStringLiteral("automation.point.remove")},
                    {QStringLiteral("automation_id"), automationId},
                    {QStringLiteral("at"), toQJsonObject(rationalTime(oldAt))}});
                operations.append(QJsonObject{
                    {QStringLiteral("op"), QStringLiteral("automation.point.add")},
                    {QStringLiteral("automation_id"), automationId},
                    {QStringLiteral("at"), toQJsonObject(rationalTime(newAt))},
                    {QStringLiteral("value"), newValue},
                    {QStringLiteral("unit"), unit}});
            }
            dispatchBatch(operations, QStringLiteral("编辑自动化点"), leaseHead, leaseBranch);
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
        cancelLiveTrackFaderGesture();
        const std::string leaseToken = timelineGestureLeaseToken;
        timelineGestureLeaseToken.clear();
        timelineGestureLeaseBranch.clear();
        timelineGestureLeaseHead.clear();
        timelineGestureProjectEpoch = 0;
        gestureKind.clear();
        gestureTarget = {};
        gestureInitial = {};
        gestureValues = {};
        if (!leaseToken.empty() && session) {
            try { (void)session->endTimelineObjectLease(client, leaseToken); }
            catch (...) { /* Session/client teardown also releases owned leases. */ }
        }
    }

    void setAutomationWriteArmed(bool armed, const QString& target) {
        if (armed && audioRecordingActive()) {
            fail(QStringLiteral("音频录制期间不能布防自动化写入"));
            return;
        }
        const QString nextTarget = armed ? target : QString{};
        if (automationWriteArmed == armed && automationWriteTarget == nextTarget) return;
        automationWriteArmed = armed;
        automationWriteTarget = nextTarget;
        const QString activeTarget = QString::fromStdString(parameterGestureAddress.deviceId) +
            QLatin1Char('/') + QString::fromStdString(parameterGestureAddress.key);
        if (parameterGestureActive && parameterGestureAutomationWriting &&
            (!armed || automationWriteTarget != activeTarget)) {
            finishParameterGesture(false);
        }
    }
    void clearAutomationWriteArm() {
        if (!automationWriteArmed && automationWriteTarget.isEmpty()) return;
        automationWriteArmed = false;
        automationWriteTarget.clear();
        if (!owner) return;
        const QPointer<StudioController> guard(owner);
        QMetaObject::invokeMethod(owner, [guard] {
            if (guard) guard->setAutomationWriteArmed(false, {});
        }, Qt::QueuedConnection);
    }

    std::optional<double> parameterGestureCapturePosition(
        std::uint64_t* loopPass = nullptr,
        std::uint64_t* transportGeneration = nullptr,
        std::uint32_t* sampleRate = nullptr) const {
        if (!live) return std::nullopt;
        const auto transport = live->transport();
        if (transport.state != divisi::LiveTransportSnapshot::State::playing ||
            transport.seekPending || transport.graphPending || transport.sampleRate == 0 ||
            (parameterGestureAutomationWriting &&
             (transport.loopPass != parameterGestureLoopPass ||
              transport.transportGeneration != parameterGestureTransportGeneration ||
              transport.sampleRate != parameterGestureSampleRate))) return std::nullopt;
        if (!session) return std::nullopt;
        const auto service = session->state(client);
        const auto graph = live->graph_status();
        const auto project = currentProject();
        if (graph.activeProjectId != service.projectId ||
            graph.activeBranch != service.activeBranch ||
            graph.activeRevision != service.headRevision ||
            project.value(QStringLiteral("id")).toString().toStdString() != service.projectId ||
            project.value(QStringLiteral("revision_id")).toString().toStdString() !=
                service.headRevision) return std::nullopt;
        const QByteArray timeMap = QJsonDocument(
            project.value(QStringLiteral("tempo_map")).toArray()).toJson(QJsonDocument::Compact);
        if (parameterGestureAutomationWriting && parameterGestureTimeMap != timeMap)
            return std::nullopt;
        if (loopPass) *loopPass = transport.loopPass;
        if (transportGeneration) *transportGeneration = transport.transportGeneration;
        if (sampleRate) *sampleRate = transport.sampleRate;
        const auto clock = clockFromJson(project, transport.sampleRate);
        if (!clock) return std::nullopt;
        const auto mappedTime = clock->time_at_frame(transport.timelineFrame);
        return mappedTime ? std::optional<double>(mappedTime->quarterNotes()) : std::nullopt;
    }

    void beginParameterGesture(const QString& deviceId, const QString& key, double value) {
        if (audioRecordingActive()) {
            fail(QStringLiteral("音频录制期间不能开始参数手势"));
            return;
        }
        if (!std::isfinite(value)) { fail(QStringLiteral("参数值无效")); return; }
        try {
            const auto service = session->state(client);
            const divisi::ParameterAddress target{deviceId.toStdString(), key.toStdString()};
            const QString targetAddress = deviceId + QLatin1Char('/') + key;
            const bool writeTarget = automationWriteArmed && automationWriteTarget == targetAddress;
            QString laneId;
            std::optional<double> captureAt;
            QJsonObject captureProject;
            std::uint64_t captureLoopPass{};
            std::uint64_t captureTransportGeneration{};
            std::uint32_t captureSampleRate{};
            if (writeTarget) {
                captureProject = currentProject();
                captureAt = parameterGestureCapturePosition(
                    &captureLoopPass, &captureTransportGeneration, &captureSampleRate);
                if (!captureAt) {
                    fail(QStringLiteral("写入自动化需要在稳定播放期间开始手势；请先等待定位/工程切换完成"));
                    return;
                }
                int matchingLanes = 0;
                for (const auto& item : captureProject.value(QStringLiteral("automation")).toArray()) {
                    const auto lane = item.toObject();
                    const auto laneTarget = lane.value(QStringLiteral("target")).toObject();
                    if (laneTarget.value(QStringLiteral("device_id")).toString() != deviceId ||
                        laneTarget.value(QStringLiteral("key")).toString() != key) continue;
                    laneId = lane.value(QStringLiteral("id")).toString();
                    ++matchingLanes;
                    if (lane.value(QStringLiteral("interpolation")).toString() == QStringLiteral("cubic")) {
                        fail(QStringLiteral("此参数曲线为平滑立方；为保护曲线形状，当前不能写入"));
                        return;
                    }
                }
                if (matchingLanes != 1 || laneId.isEmpty()) {
                    fail(matchingLanes == 0
                        ? QStringLiteral("写入自动化只支持已有曲线；请先为该参数创建曲线")
                        : QStringLiteral("该参数有多条自动化曲线，无法确定写入目标"));
                    return;
                }
            }
            auto [token, result] = session->beginGesture(client, service.activeBranch, target, value,
                laneId.toStdString(), captureAt, captureSampleRate);
            if (!result.ok) {
                fail(writeTarget && result.code.starts_with("AUTOMATION_CAPTURE")
                    ? QString::fromStdString(result.message) : errorMessage(result));
                return;
            }
            parameterGestureToken = token.value;
            parameterGestureAddress = target;
            parameterGestureValue = value;
            setParameterGesturePresentation(deviceId, key);
            parameterGestureTimeMap = writeTarget
                ? QJsonDocument(captureProject.value(QStringLiteral("tempo_map")).toArray())
                      .toJson(QJsonDocument::Compact)
                : QByteArray{};
            parameterGestureSampleRate = writeTarget ? captureSampleRate : 0;
            parameterGestureAutomationWriting = writeTarget;
            parameterGestureLoopPass = captureLoopPass;
            parameterGestureTransportGeneration = captureTransportGeneration;
            parameterGestureAutomationLaneId = laneId;
            parameterGestureBranch = QString::fromStdString(service.activeBranch);
            parameterGestureProjectEpoch = projectEpoch;
            if (writeTarget && !parameterGestureCapturePosition()) {
                (void)session->cancelGesture(client, parameterGestureToken);
                clearParameterGesture();
                fail(QStringLiteral("开始期间播放定位或工程已变化；自动化写入已取消"));
                return;
            }
            parameterGestureActive = true;
            succeed(parameterGestureAutomationWriting
                ? QStringLiteral("已接管参数：写入自动化已开始")
                : QStringLiteral("已接管参数：%1/%2").arg(deviceId, key));
        } catch (const std::exception& error) {
            fail(QStringLiteral("无法开始参数手势：%1").arg(QString::fromUtf8(error.what())));
        }
    }

    void previewParameterGesture(double value) {
        if (!session || !parameterGestureActive) { fail(QStringLiteral("当前没有活动的参数手势")); return; }
        const auto captureAt = parameterGestureAutomationWriting
            ? parameterGestureCapturePosition() : std::optional<double>{};
        const auto result = session->changeGesture(client, parameterGestureToken, value, captureAt);
        if (!result.ok) { fail(errorMessage(result)); return; }
        parameterGestureValue = value;
        publishState(false);
    }

    void clearParameterGesture() {
        parameterGestureActive = false;
        parameterGestureAutomationWriting = false;
        parameterGestureToken.clear();
        parameterGestureAutomationLaneId.clear();
        parameterGestureBranch.clear();
        parameterGestureProjectEpoch = 0;
        parameterGestureLoopPass = 0;
        parameterGestureTransportGeneration = 0;
        parameterGestureTimeMap.clear();
        parameterGestureSampleRate = 0;
        parameterGestureTrackName.clear();
        parameterGestureDisplayName.clear();
        parameterGestureUnit.clear();
        parameterGestureValue = 0.0;
    }

    void finishParameterGesture(bool commit) {
        if (!session || !parameterGestureActive) return;
        const bool writingAutomation = parameterGestureAutomationWriting;
        QString label = parameterGestureHistoryLabel();
        if (writingAutomation) {
            label = QStringLiteral("写入自动化 · %1 · %2")
                .arg(parameterGestureTrackName, parameterGestureDisplayName);
        }
        if (commit && writingAutomation) {
            const auto service = session->state(client);
            if (projectEpoch != parameterGestureProjectEpoch ||
                QString::fromStdString(service.activeBranch) != parameterGestureBranch) {
                (void)session->cancelGesture(client, parameterGestureToken);
                clearParameterGesture();
                publishState(false);
                fail(QStringLiteral("工程或分支在录制期间已更换；已取消写入并恢复读态"));
                return;
            }
        }
        const auto captureAt = commit && writingAutomation
            ? parameterGestureCapturePosition() : std::optional<double>{};
        const auto result = commit
            ? session->endGesture(client, parameterGestureToken, label.toStdString(), captureAt)
            : session->cancelGesture(client, parameterGestureToken);
        if (!result.ok) {
            if (writingAutomation) {
                if (!result.code.starts_with("AUTOMATION_CAPTURE"))
                    (void)session->cancelGesture(client, parameterGestureToken);
                clearParameterGesture();
                publishState(false);
                fail(result.code.starts_with("AUTOMATION_CAPTURE")
                    ? QString::fromStdString(result.message) : errorMessage(result));
            } else {
                fail(errorMessage(result));
            }
            return;
        }
        clearParameterGesture();
        publishState(false, commit);
        if (!commit) {
            succeed(QStringLiteral("已取消参数更改"));
        } else if (writingAutomation) {
            succeed(result.transactionId.empty()
                ? QStringLiteral("手势已结束；曲线无变化，未创建事务")
                : QStringLiteral("自动化已录制并提交，可撤销"));
        } else {
            succeed(QStringLiteral("参数更改已提交"));
        }
    }
    QString captureLossReasonText(divisi::MidiCaptureLossReason reason) const {
        switch (reason) {
        case divisi::MidiCaptureLossReason::none: return QStringLiteral("未知的 MIDI 输入缺口");
        case divisi::MidiCaptureLossReason::eventLimit: return QStringLiteral("MIDI 周期事件数超限");
        case divisi::MidiCaptureLossReason::bufferLimit: return QStringLiteral("MIDI 输入缓冲不足");
        case divisi::MidiCaptureLossReason::malformedPacket: return QStringLiteral("MIDI 数据包格式错误");
        case divisi::MidiCaptureLossReason::unsupportedMessage: return QStringLiteral("MIDI 消息不受支持");
        case divisi::MidiCaptureLossReason::downstreamRejected: return QStringLiteral("实时引擎拒绝 MIDI 事件");
        case divisi::MidiCaptureLossReason::sourceDisconnected: return QStringLiteral("MIDI 输入源断开");
        }
        return QStringLiteral("未知的 MIDI 输入缺口");
    }

    QString terminationReasonText(divisi::MidiSourceTerminationReason reason) const {
        switch (reason) {
        case divisi::MidiSourceTerminationReason::none: return QStringLiteral("未知原因");
        case divisi::MidiSourceTerminationReason::explicitStop: return QStringLiteral("MIDI 输入已停止");
        case divisi::MidiSourceTerminationReason::disconnected: return QStringLiteral("MIDI 设备断开");
        case divisi::MidiSourceTerminationReason::streamError: return QStringLiteral("MIDI 流错误");
        case divisi::MidiSourceTerminationReason::startFailure: return QStringLiteral("MIDI 流启动失败");
        }
        return QStringLiteral("未知原因");
    }

    void recordCaptureLoss(ActiveTake& take, const divisi::LiveTakeCaptureEvent& captured) {
        take.partial = true;
        take.droppedEventsExact = take.droppedEventsExact && captured.droppedEventsExact;
        take.sourceSlots.insert(captured.sourceSlot);
        const std::uint64_t unknown = divisi::midiInputDroppedEventCountUnknown;
        const std::uint64_t amount = captured.droppedEvents == unknown
            ? 1U : std::max<std::uint64_t>(captured.droppedEvents, 1U);
        const auto addSaturated = [](std::uint64_t current, std::uint64_t extra) {
            return extra > std::numeric_limits<std::uint64_t>::max() - current
                ? std::numeric_limits<std::uint64_t>::max() : current + extra;
        };
        take.droppedEvents = addSaturated(take.droppedEvents, amount);
        if (take.recorder) take.recorder->markOverflow(amount);
        else take.pendingDroppedEvents = addSaturated(take.pendingDroppedEvents, amount);
        if (take.lossReason.isEmpty()) {
            take.lossStartFrame = captured.lossStartFrame;
            take.lossFirstSequence = captured.lossFirstSequence;
        } else {
            take.lossStartFrame = std::min(take.lossStartFrame, captured.lossStartFrame);
            if (captured.lossFirstSequence != 0 &&
                (take.lossFirstSequence == 0 || captured.lossFirstSequence < take.lossFirstSequence))
                take.lossFirstSequence = captured.lossFirstSequence;
        }
        take.lossEndFrame = std::max(take.lossEndFrame, captured.lossEndFrame);
        take.lossLastSequence = std::max(take.lossLastSequence, captured.lossLastSequence);
        take.lossReason = captureLossReasonText(captured.lossReason);
        const QString quantity = captured.droppedEventsExact
            ? QStringLiteral("%1 个事件").arg(static_cast<qulonglong>(amount))
            : QStringLiteral("至少 %1 个事件").arg(static_cast<qulonglong>(amount));
        take.error = QStringLiteral("%1，丢失%2").arg(take.lossReason, quantity);
    }

    void recordSourceTermination(ActiveTake& take, const divisi::LiveTakeCaptureEvent& captured) {
        take.sourceTerminated = true;
        take.partial = true;
        take.interrupted = take.interrupted || captured.interrupted;
        take.partial = take.partial || captured.partial;
        take.droppedEventsExact = take.droppedEventsExact && captured.droppedEventsExact;
        take.sourceSlots.insert(captured.sourceSlot);
        take.terminationReason = terminationReasonText(captured.terminationReason);
        if (captured.droppedEvents != 0) {
            const std::uint64_t amount = captured.droppedEvents == divisi::midiInputDroppedEventCountUnknown
                ? 1U : captured.droppedEvents;
            take.droppedEvents = std::max(take.droppedEvents, amount);
        }
        if (take.error.isEmpty()) {
            take.error = QStringLiteral("MIDI 输入流已结束：%1").arg(take.terminationReason);
        }
    }
    divisi::TakePlan invalidTakePlan(const ActiveTake& take, const QString& message) const {
        divisi::TakePlan plan;
        plan.state = divisi::TakePlanState::invalid;
        plan.error = message.toStdString();
        plan.takeId = take.takeId;
        plan.projectId = take.projectId;
        plan.branch = take.branch;
        plan.expectedHead = take.expectedHead;
        plan.trackId = take.trackId;
        plan.operations = Json::array();
        return plan;
    }

    void retainTakePlan(divisi::TakePlan plan, std::set<std::uint32_t> sourceSlots,
                        const TakeCaptureSummary& capture, QString repositoryRoot) {
        const std::string id = plan.takeId;
        auto planState = plan.state;
        QString planError = qString(plan.error);
        RetainedTakePlan retained;
        retained.plan = std::move(plan);
        retained.repositoryRoot = std::move(repositoryRoot);
        retained.sourceSlots = std::move(sourceSlots);
        retained.partial = capture.partial || planState == divisi::TakePlanState::incomplete;
        retained.interrupted = capture.interrupted;
        retained.sourceTerminated = capture.sourceTerminated;
        retained.droppedEventsExact = capture.droppedEventsExact;
        retained.droppedEvents = std::max(capture.droppedEvents, retained.plan.droppedEvents);
        retained.lossStartFrame = capture.lossStartFrame;
        retained.lossEndFrame = capture.lossEndFrame;
        retained.lossFirstSequence = capture.lossFirstSequence;
        retained.lossLastSequence = capture.lossLastSequence;
        retained.lossReason = capture.lossReason;
        retained.terminationReason = capture.terminationReason;
        if (capture.partial && retained.plan.state == divisi::TakePlanState::ready) {
            retained.plan.state = divisi::TakePlanState::incomplete;
            if (retained.plan.error.empty()) {
                const QString reason = !capture.lossReason.isEmpty() ? capture.lossReason
                    : !capture.terminationReason.isEmpty() ? capture.terminationReason
                    : capture.interrupted ? QStringLiteral("PipeWire 音频流中断；MIDI Take 需显式接受部分录音")
                    : QStringLiteral("MIDI 输入不完整；Take 需显式接受部分录音");
                retained.plan.error = reason.toStdString();
            }
        }
        planState = retained.plan.state;
        planError = qString(retained.plan.error);
        switch (planState) {
        case divisi::TakePlanState::ready: retained.status = QStringLiteral("ready"); break;
        case divisi::TakePlanState::incomplete: retained.status = QStringLiteral("incomplete"); break;
        case divisi::TakePlanState::empty: retained.status = QStringLiteral("empty"); break;
        case divisi::TakePlanState::invalid: retained.status = QStringLiteral("invalid"); break;
        }
        retainedTakePlans.insert_or_assign(id, std::move(retained));
        if (planState == divisi::TakePlanState::ready) {
            submitTakePlan(qString(id), false, false);
            return;
        }
        QString error = planError;
        if (error.isEmpty() && !capture.lossReason.isEmpty()) error = capture.lossReason;
        if (error.isEmpty() && !capture.terminationReason.isEmpty()) error = capture.terminationReason;
        if (error.isEmpty() && capture.interrupted)
            error = QStringLiteral("PipeWire 音频流中断；Take 已保留为部分录音");
        if (error.isEmpty()) error = QStringLiteral("MIDI Take 没有可提交的完整计划");
        lastError = planState == divisi::TakePlanState::incomplete
            ? QStringLiteral("MIDI Take 不完整，需显式接受部分录音：%1").arg(error) : error;
        postResult(false, lastError);
    }

    void advancePendingTakeStart() {
        if (!activeTake || !activeTake->awaitingTransportStart) return;
        if (!live || !audioAvailable) {
            activeTake.reset();
            fail(QStringLiteral("实时音频引擎不可用；MIDI Take 未开始"));
            return;
        }
        if (std::chrono::steady_clock::now() >= activeTake->startDeadline) {
            const bool startedPlayback = activeTake->startedTransportForTake;
            activeTake.reset();
            if (startedPlayback &&
                live->transport().state == divisi::LiveTransportSnapshot::State::playing)
                (void)live->pause();
            fail(QStringLiteral("实时播放未在期限内就绪；MIDI Take 未开始"));
            return;
        }
        if (live->transport().state != divisi::LiveTransportSnapshot::State::playing) return;
        const bool startedPlayback = activeTake->startedTransportForTake;
        if (!beginTakeAtCurrentTransport(*activeTake)) {
            activeTake.reset();
            if (startedPlayback &&
                live->transport().state == divisi::LiveTransportSnapshot::State::playing)
                (void)live->pause();
            return;
        }
        succeed(QStringLiteral("正在录制 MIDI Take"));
    }


    void drainTakeCapture() {
        if (!live) return;
        advancePendingTakeStart();
        if (!activeTake || activeTake->awaitingTransportStart) return;
        const auto mergeBoundaryMetadata = [this](ActiveTake& take,
                                                    const divisi::LiveTakeCaptureEvent& event) {
            take.partial = take.partial || event.partial || event.interrupted || event.sourceTerminal;
            take.interrupted = take.interrupted || event.interrupted;
            take.sourceTerminated = take.sourceTerminated || event.sourceTerminal;
            take.droppedEventsExact = take.droppedEventsExact && event.droppedEventsExact;
            if (event.sourceTerminal || event.lossReason != divisi::MidiCaptureLossReason::none)
                take.sourceSlots.insert(event.sourceSlot);
            if (event.droppedEvents != 0) {
                const std::uint64_t amount = event.droppedEvents ==
                    divisi::midiInputDroppedEventCountUnknown ? 1U : event.droppedEvents;
                take.droppedEvents = std::max(take.droppedEvents, amount);
            }
            if (event.lossReason != divisi::MidiCaptureLossReason::none) {
                if (take.lossReason.isEmpty()) {
                    take.lossStartFrame = event.lossStartFrame;
                    take.lossFirstSequence = event.lossFirstSequence;
                } else {
                    take.lossStartFrame = std::min(take.lossStartFrame, event.lossStartFrame);
                    if (event.lossFirstSequence != 0 &&
                        (take.lossFirstSequence == 0 || event.lossFirstSequence < take.lossFirstSequence))
                        take.lossFirstSequence = event.lossFirstSequence;
                }
                take.lossEndFrame = std::max(take.lossEndFrame, event.lossEndFrame);
                take.lossLastSequence = std::max(take.lossLastSequence, event.lossLastSequence);
                take.lossReason = captureLossReasonText(event.lossReason);
            }
            if (event.terminationReason != divisi::MidiSourceTerminationReason::none)
                take.terminationReason = terminationReasonText(event.terminationReason);
        };

        divisi::LiveTakeCaptureEvent captured;
        while (live->poll_take_capture(captured)) {
            if (!activeTake || captured.takeId != activeTake->numericId) continue;
            ActiveTake& take = *activeTake;
            if (captured.captureKind == divisi::LiveTakeCaptureKind::overflow) {
                recordCaptureLoss(take, captured);
                continue;
            }
            if (captured.captureKind == divisi::LiveTakeCaptureKind::sourceTerminal) {
                mergeBoundaryMetadata(take, captured);
                recordSourceTermination(take, captured);
                if (!take.stopRequested && !take.interrupted) {
                    if (live->end_take(take.numericId)) take.stopRequested = true;
                    else if (take.error.isEmpty())
                        take.error = QStringLiteral("实时引擎未接受 MIDI source 终止后的 Take 结束标记");
                }
                continue;
            }
            if (captured.captureKind == divisi::LiveTakeCaptureKind::startBoundary) {
                mergeBoundaryMetadata(take, captured);
                if (take.recorder) continue;
                take.start.monotonicStartFrame = captured.monotonicFrame;
                take.start.timelineStartFrame = captured.timelineFrame;
                take.start.loopPassStart = captured.loopPass;
                take.start.sampleRate = static_cast<double>(captured.sampleRate);
                if (captured.sampleRate == 0) {
                    take.partial = true;
                    take.error = QStringLiteral("Live 的 MIDI Take 起始边界缺少采样率");
                    continue;
                }
                try {
                    const QJsonObject frozenProject = toQJsonObject(divisi::toJson(take.start.project));
                    const auto clock = clockFromJson(frozenProject, captured.sampleRate);
                    if (!clock) throw std::runtime_error("frozen take clock is invalid");
                    const auto startTime = clock->time_at_frame(captured.timelineFrame);
                    if (!startTime) throw std::runtime_error("take start frame is outside the project timeline");
                    take.startQuarterNotes = startTime->quarterNotes();
                    take.recorder = std::make_unique<divisi::MidiTakeRecorder>(std::move(take.start));
                    if (take.pendingDroppedEvents != 0)
                        take.recorder->markOverflow(take.pendingDroppedEvents);
                    take.pendingDroppedEvents = 0;
                } catch (const std::exception& error) {
                    take.partial = true;
                    take.error = QString::fromUtf8(error.what());
                }
                continue;
            }
            if (captured.captureKind == divisi::LiveTakeCaptureKind::midi) {
                std::optional<divisi::MidiTakeEventKind> kind;
                switch (captured.midiKind) {
                case divisi::MidiInputKind::noteOn: kind = divisi::MidiTakeEventKind::noteOn; break;
                case divisi::MidiInputKind::noteOff: kind = divisi::MidiTakeEventKind::noteOff; break;
                case divisi::MidiInputKind::sustain: kind = divisi::MidiTakeEventKind::sustain; break;
                case divisi::MidiInputKind::allNotesOff: kind = divisi::MidiTakeEventKind::allNotesOff; break;
                case divisi::MidiInputKind::controlChange:
                    kind = divisi::MidiTakeEventKind::controlChange;
                    break;
                case divisi::MidiInputKind::pitchBend:
                    kind = divisi::MidiTakeEventKind::pitchBend;
                    break;
                case divisi::MidiInputKind::captureLoss:
                    recordCaptureLoss(take, captured);
                    continue;
                case divisi::MidiInputKind::sourceTerminated:
                    mergeBoundaryMetadata(take, captured);
                    recordSourceTermination(take, captured);
                    if (!take.stopRequested && !take.interrupted &&
                        live->end_take(take.numericId)) take.stopRequested = true;
                    continue;
                case divisi::MidiInputKind::watermark:
                    continue;
                }
                if (!take.recorder) {
                    take.partial = true;
                    take.droppedEventsExact = false;
                    take.error = QStringLiteral("MIDI 输入事件早于 Take 起始边界");
                    if (take.pendingDroppedEvents != std::numeric_limits<std::uint64_t>::max())
                        ++take.pendingDroppedEvents;
                    if (take.droppedEvents != std::numeric_limits<std::uint64_t>::max())
                        ++take.droppedEvents;
                    continue;
                }
                take.sourceSlots.insert(captured.sourceSlot);
                const divisi::MidiTakeEvent event{
                    *kind, captured.channel, captured.pitch, captured.velocity, captured.token,
                    captured.sequence, captured.monotonicFrame, captured.timelineFrame,
                    captured.loopPass, captured.controller, captured.value};
                try {
                    if (!take.recorder->record(event)) {
                        take.recorder->markOverflow();
                        take.partial = true;
                        if (take.droppedEvents != std::numeric_limits<std::uint64_t>::max())
                            ++take.droppedEvents;
                        take.error = QStringLiteral("部分 MIDI 输入事件无法纳入 Take");
                    } else if (*kind == divisi::MidiTakeEventKind::noteOn && captured.velocity != 0) {
                        ++take.observedNoteOns;
                    } else if (*kind == divisi::MidiTakeEventKind::controlChange ||
                               *kind == divisi::MidiTakeEventKind::pitchBend) {
                        ++take.observedControlCount;
                    }
                } catch (const std::exception& error) {
                    take.recorder->markOverflow();
                    take.partial = true;
                    if (take.droppedEvents != std::numeric_limits<std::uint64_t>::max())
                        ++take.droppedEvents;
                    take.error = QString::fromUtf8(error.what());
                }
                continue;
            }
            if (captured.captureKind == divisi::LiveTakeCaptureKind::stopBoundary) {
                mergeBoundaryMetadata(take, captured);
                if (captured.interrupted && take.error.isEmpty())
                    take.error = QStringLiteral("PipeWire 音频流中断；Take 已保留为部分录音");
                else if (take.sourceTerminated && take.error.isEmpty())
                    take.error = QStringLiteral("MIDI 输入流已结束：%1").arg(take.terminationReason);
                divisi::TakePlan plan;
                if (take.recorder) {
                    plan = take.recorder->finish(divisi::MidiTakeBoundary{
                        captured.monotonicFrame, captured.timelineFrame, captured.loopPass});
                } else {
                    const QString reason = take.error.isEmpty()
                        ? QStringLiteral("Live 未返回 MIDI Take 起始边界") : take.error;
                    plan = invalidTakePlan(take, reason);
                }
                plan.droppedEvents = std::max(plan.droppedEvents, take.droppedEvents);
                plan.overflowed = plan.overflowed || take.droppedEvents > 0;
                if (take.partial && plan.state == divisi::TakePlanState::ready)
                    plan.state = divisi::TakePlanState::incomplete;
                if (!take.error.isEmpty()) {
                    if (plan.state == divisi::TakePlanState::ready)
                        plan.state = divisi::TakePlanState::incomplete;
                    if (plan.error.empty()) plan.error = take.error.toStdString();
                }
                const TakeCaptureSummary summary{
                    take.partial, take.interrupted, take.sourceTerminated,
                    take.droppedEventsExact, take.droppedEvents, take.lossStartFrame,
                    take.lossEndFrame, take.lossFirstSequence, take.lossLastSequence,
                    take.lossReason, take.terminationReason};
                const QString repositoryRoot = take.repositoryRoot;
                auto sourceSlots = std::move(take.sourceSlots);
                activeTake.reset();
                retainTakePlan(std::move(plan), std::move(sourceSlots), summary, repositoryRoot);
                applyDeferredTransportAction();
            }
        }
    }
    void cleanup(const std::vector<std::pair<QString, bool>>& releaseClients = {}) {
        cancelAllTrialJobs();
        if (freezeWorkspace) {
            audioWorkspaceTransition = true;
            updateFreezeWorkspaceContext();
            freezeWorkspace->close();
            freezeWorkspaceAttached = false;
            freezeWorkspace.reset();
            audioWorkspaceTransition = false;
        }
        if (audioWorkspace) {
            audioWorkspaceTransition = true;
            updateAudioWorkspaceContext();
            audioWorkspace->close();
            audioWorkspaceAttached = false;
            audioWorkspace.reset();
            audioSessionIdentity.clear();
            audioWorkspaceTransition = false;
        }
        QString tapDrainError = cancelOldReviewWork();
        if (!tapDrainError.isEmpty() && live) {
            live->stop_pipewire();
            tapDrainError = cancelOldReviewWork();
        }
        if (!tapDrainError.isEmpty()) lastError = tapDrainError;
        if (auditionLease) (void)stopAuditionForProjectReplacement();
        if (session) {
            for (const auto& client : releaseClients) {
                cleanupProjectClient(*session, client);
            }
            const QByteArray trustedId = QByteArray::fromStdString(client.clientId);
            (void)session->releaseClient(std::string_view(
                trustedId.constData(), static_cast<std::size_t>(trustedId.size())));
            if (subscription) session->unsubscribe(subscription);
        }
        subscription = 0;
        if (parameterGestureActive && session) {
            (void)session->cancelGesture(client, parameterGestureToken);
            parameterGestureActive = false;
        }
        if (live) (void)live->release_keyboard_notes();
        if (midiInput) {
            midiInput->stop();
            midiInput.reset();
        }
        if (activeTake && live) (void)live->end_take(activeTake->numericId);
        if (observations) {
            observations->setRealtimePressure(false);
            observations->shutdown();
        }
        session.reset();
        if (live) {
            live->stop_pipewire();
            if (auditionLease) (void)stopAuditionLease(false);
        }
        auditionLease.reset();
        if (live) live.reset();
        observations.reset();
    }
};

StudioController::StudioController(LaunchOptions options, QObject* parent)
    : QObject(parent), options_(std::move(options)), worker_(new Worker) {
    deviceCatalog_ = createDeviceCatalog();
    modularNodeCatalog_ = toQJsonObject(divisi::modularNodeCatalog());
    modulationSourceCatalog_ = createModulationSourceCatalog();
    synthModulationSourceCatalog_ = createSynthModulationSourceCatalog();
    audioRecording_ = emptyAudioRecordingState();
    audioBake_ = emptyAudioBakeState();
    trackFreeze_ = emptyTrackFreezeState();
    liveGraphStatus_ = emptyLiveGraphStatus();
    delivery_ = new DeliveryController(this);
    musicTime_ = new ProjectMusicTime(this);
    review_ = new ReviewController(this);
    access_ = new AccessController(this);
    trialWorkspace_ = new TrialWorkspace(this);
    QObject::connect(this, &StudioController::projectAboutToBeReplaced, this,
        [this](quint64) { if (trialWorkspace_) trialWorkspace_->cancel(); });
    waveformCache_ = std::make_shared<WaveformCache>();
    waveformPool_.setMaxThreadCount(2);
    trialPool_.setMaxThreadCount(1);
    trialPool_.setExpiryTimeout(-1);
    worker_->owner = this;
    worker_->options = options_;
    worker_->projectEpoch = projectEpoch();
    worker_->context = new QObject;
    worker_->context->moveToThread(&workerThread_);
    QObject::connect(&workerThread_, &QThread::finished, worker_->context, &QObject::deleteLater);
    workerThread_.setObjectName(QStringLiteral("Divisi Studio Service"));
    QObject::connect(trialWorkspace_, &TrialWorkspace::faustTestRequested, this,
        [this](const QString& jobId, quint64 epoch, const QString& projectId,
               const QString& branch, const QString& head, const QString& trackId,
               const QString& clipId, const QString& source, const QJsonObject& preset,
               bool explicitlyAuthorized) {
            invokeWorker([=](Worker& worker) {
                worker.startFaustTrial(jobId, epoch, projectId, branch, head, trackId,
                                       clipId, source, preset, explicitlyAuthorized);
            });
        });
    QObject::connect(trialWorkspace_, &TrialWorkspace::referenceSearchRequested, this,
        [this](const QString& jobId, quint64 epoch, const QString& projectId,
               const QString& branch, const QString& head, const QString& referenceClipId,
               const QStringList& candidateClipIds,
               const QJsonObject& alignmentOptions) {
            invokeWorker([=](Worker& worker) {
                worker.startReferenceTrial(jobId, epoch, projectId, branch, head,
                                           referenceClipId, candidateClipIds,
                                           alignmentOptions);
            });
        });
    QObject::connect(trialWorkspace_, &TrialWorkspace::commitRequested, this,
        [this](const QString& jobId, quint64 epoch, const QString& projectId,
               const QString& branch, const QString& head) {
            invokeWorker([=](Worker& worker) {
                worker.commitFaustTrial(jobId, epoch, projectId, branch, head);
            });
        });
    QObject::connect(trialWorkspace_, &TrialWorkspace::applyRequested, this,
        [this](const QString& jobId, quint64 epoch, const QString& projectId,
               const QString& branch, const QString& head, const QString& candidateClipId,
               const QString& targetTrackId) {
            invokeWorker([=](Worker& worker) {
                worker.applyReferenceTrial(jobId, epoch, projectId, branch, head,
                                           candidateClipId, targetTrackId);
            });
        });
    QObject::connect(trialWorkspace_, &TrialWorkspace::cancelRequested, this,
        [this](const QString& jobId) {
            invokeWorker([jobId](Worker& worker) { worker.cancelTrialJob(jobId); });
        });
    QObject::connect(trialWorkspace_, &TrialWorkspace::recipeRequested, this,
        [this](quint64 epoch, const QString& projectId, const QString& branch,
               const QString& trackId, const QString& clipId) {
            invokeWorker([=](Worker& worker) {
                worker.readFaustTrialRecipe(epoch, projectId, branch, trackId, clipId);
            });
        });

    QObject::connect(review_, &ReviewController::blindChanged, this, [this] {
        const bool blind = review_ && review_->blind();
        reviewBlind_.store(blind, std::memory_order_release);
        if (blind) {
            applyStagedMergePreview({});
            return;
        }
        const quint64 epoch = projectEpoch();
        invokeWorker([epoch](Worker& worker) {
            if (worker.projectEpoch != epoch || worker.stagedMergeState.isEmpty()) return;
            if (worker.refreshStagedMergePreviewProjection()) worker.postStagedMergeState();
        });
    });
    ReviewController::HostCallbacks callbacks;
    callbacks.submitAnalysis = [this](const QString& id, qulonglong epoch,
                                      const QJsonObject& request) {
        invokeWorker([id, epoch, request](Worker& worker) {
            worker.submitReviewJob(QStringLiteral("analyze"), id, epoch, request);
        });
    };
    callbacks.cancelAnalysis = [this](const QString& id, qulonglong epoch) {
        invokeWorker([id, epoch](Worker& worker) {
            worker.cancelReviewJob(QStringLiteral("analyze"), id, epoch);
        });
    };
    callbacks.submitTap = [this](const QString& id, qulonglong epoch,
                                 const QJsonObject& request) {
        invokeWorker([id, epoch, request](Worker& worker) {
            worker.beginTap(id, epoch, request);
        });
    };
    callbacks.cancelTap = [this](const QString& id, qulonglong epoch) {
        invokeWorker([id, epoch](Worker& worker) { worker.cancelTap(id, epoch); });
    };
    callbacks.submitComparison = [this](const QString& id, qulonglong epoch,
                                        const QJsonObject& request) {
        invokeWorker([id, epoch, request](Worker& worker) {
            worker.submitReviewJob(QStringLiteral("compare"), id, epoch, request);
        });
    };
    callbacks.cancelComparison = [this](const QString& id, qulonglong epoch) {
        invokeWorker([id, epoch](Worker& worker) {
            worker.cancelReviewJob(QStringLiteral("compare"), id, epoch);
        });
    };
    callbacks.auditionAnalysis = [this](const QString& jobId, const QString& observationId,
                                        qulonglong epoch) {
        invokeWorker([jobId, observationId, epoch](Worker& worker) {
            try {
                worker.startAnalysisAudition(jobId, observationId, epoch);
            } catch (...) {
                worker.postMonitorError(jobId, epoch, QStringLiteral("无法准备分析试听"));
            }
        });
    };
    callbacks.stopAnalysisAudition = [this](const QString& jobId, qulonglong epoch) {
        invokeWorker([jobId, epoch](Worker& worker) {
            worker.stopAnalysisAudition(jobId, epoch);
        });
    };
    callbacks.startComparisonAudition = [this](const QString& groupId, qulonglong epoch,
                                               int member, qint64 startFrame,
                                               bool matching, bool repeating) {
        invokeWorker([groupId, epoch, member, startFrame, matching, repeating](Worker& worker) {
            try {
                (void)worker.startComparisonAudition(groupId, epoch, member, startFrame,
                                                     matching, repeating);
            } catch (...) {
                worker.postMonitorError(groupId, epoch, QStringLiteral("无法准备比较试听"));
            }
        });
    };
    callbacks.selectComparisonMember = [this](const QString& groupId, qulonglong epoch, int member) {
        invokeWorker([groupId, epoch, member](Worker& worker) {
            worker.selectComparisonMember(groupId, epoch, member);
        });
    };
    callbacks.setComparisonMatching = [this](const QString& groupId, qulonglong epoch, bool enabled) {
        invokeWorker([groupId, epoch, enabled](Worker& worker) {
            worker.setComparisonMatching(groupId, epoch, enabled);
        });
    };
    callbacks.setComparisonRepeating = [this](const QString& groupId, qulonglong epoch, bool enabled) {
        invokeWorker([groupId, epoch, enabled](Worker& worker) {
            worker.setComparisonRepeating(groupId, epoch, enabled);
        });
    };
    callbacks.stopAudition = [this](const QString& groupId, qulonglong epoch) {
        invokeWorker([groupId, epoch](Worker& worker) {
            worker.stopComparisonAudition(groupId, epoch);
        });
    };
    callbacks.setAuditionPaused = [this](const QString& groupId, qulonglong epoch, bool paused) {
        invokeWorker([groupId, epoch, paused](Worker& worker) {
            worker.setAuditionPaused(groupId, epoch, paused);
        });
    };
    review_->setHostCallbacks(std::move(callbacks));

    access_->configureLaunch(options_.gatewayRuntimeDirectory,
                             !options_.gatewayRuntimeDirectory.isEmpty());
    access_->setDispatcher(
        [this](nlohmann::json request, divisi::ClientContext client,
               std::uint64_t expectedEpoch, std::stop_token stopToken,
               divisi::GatewayCompletion completion) {
            dispatchGatewayRequest(std::move(request), std::move(client), expectedEpoch,
                                   std::move(stopToken), std::move(completion));
        });
    const auto terminalCleanupCompleter = access_->terminalClientCleanupCompleter();
    const auto disconnectCleanupGuard = access_->disconnectedClientCleanupGuard();
    QObject::connect(access_, &AccessController::releaseClientRequested, this,
        [this, terminalCleanupCompleter](const QString& clientId, const QString& reason,
                                         quint64 epoch, bool reconnectable) {
            if (reason != QStringLiteral("GRANT_REVOKED") &&
                reason != QStringLiteral("PROJECT_REPLACED") &&
                reason != QStringLiteral("SERVICE_STOPPED")) return;
            invokeWorker([clientId, epoch, reconnectable,
                          terminalCleanupCompleter](Worker& worker) {
                if (worker.session && worker.projectEpoch == epoch)
                    cleanupProjectClient(*worker.session, {clientId, reconnectable});
                const QByteArray utf8 = clientId.toUtf8();
                terminalCleanupCompleter(
                    std::string_view(utf8.constData(), static_cast<std::size_t>(utf8.size())),
                    static_cast<std::uint64_t>(epoch));
            });
        }, Qt::QueuedConnection);
    QObject::connect(access_, &AccessController::disconnectClientRequested, this,
        [this, disconnectCleanupGuard](const QString& clientId, quint64 epoch,
                                       quint64 generation, bool reconnectable) {
            invokeWorker([clientId, epoch, generation, reconnectable,
                          disconnectCleanupGuard](Worker& worker) {
                if (!worker.session || worker.projectEpoch != epoch) return;
                const QByteArray utf8 = clientId.toUtf8();
                const std::string_view clientIdView(
                    utf8.constData(), static_cast<std::size_t>(utf8.size()));
                (void)disconnectCleanupGuard(
                    clientIdView, static_cast<std::uint64_t>(epoch),
                    static_cast<std::uint64_t>(generation), reconnectable, [&] {
                        if (reconnectable)
                            (void)worker.session->disconnectClient(clientIdView);
                        else
                            (void)worker.session->discardClient(clientIdView);
                    });
            });
        }, Qt::QueuedConnection);

    workerThread_.start();
    livePollTimer_.setInterval(40);
    QObject::connect(&livePollTimer_, &QTimer::timeout, this, [this] {
        if (livePollPending_.exchange(true)) return;
        invokeWorker([this](Worker& worker) {
            try {
                worker.controlTick();
            } catch (...) {
                worker.lastError = QStringLiteral("实时状态刷新失败");
                worker.publishState(false);
            }
            livePollPending_.store(false);
        });
    });
    statusText_ = QStringLiteral("正在准备工程…");
}

StudioController::~StudioController() {
    shuttingDown_.store(true, std::memory_order_release);
    cancelPendingProjectReplacementWaiters();
    livePollTimer_.stop();
    const quint64 shutdownEpoch = projectEpoch_.load(std::memory_order_acquire);
    if (shutdownEpoch != std::numeric_limits<quint64>::max())
        projectEpoch_.store(shutdownEpoch + 1U, std::memory_order_release);
    if (access_) access_->stop();
    if (worker_ && workerThread_.isRunning()) {
        const auto cancelTrials = [worker = worker_] { worker->cancelAllTrialJobs(); };
        if (QThread::currentThread() == &workerThread_)
            cancelTrials();
        else
            QMetaObject::invokeMethod(worker_->context, cancelTrials,
                                      Qt::BlockingQueuedConnection);
        // Trial tasks may still post their completion to the service worker. Keep that
        // worker alive until every task has observed cancellation and stopped touching
        // the controller's lifetime guard.
        trialPool_.waitForDone();
        QMetaObject::invokeMethod(worker_->context,
            [worker = worker_] { worker->cleanup(); }, Qt::BlockingQueuedConnection);
        workerThread_.quit();
        workerThread_.wait();
    } else {
        trialPool_.waitForDone();
    }
    waveformPool_.waitForDone();
    delete worker_;
}

void StudioController::invokeWorker(std::function<void(Worker&)> task) {
    if (!worker_ || !workerThread_.isRunning()) return;
    QMetaObject::invokeMethod(worker_->context,
        [worker = worker_, task = std::move(task)]() mutable { task(*worker); },
        Qt::QueuedConnection);
}
std::optional<std::vector<std::pair<QString, bool>>> StudioController::prepareProjectReplacement(
    quint64 nextEpoch, bool notifyReview) {
    const auto perform = [this, nextEpoch, notifyReview] {
        if (!access_) return std::vector<std::pair<QString, bool>>{};
        const quint64 currentEpoch = projectEpoch();
        if (nextEpoch < currentEpoch || nextEpoch <= access_->epoch())
            return std::vector<std::pair<QString, bool>>{};
        if (nextEpoch > currentEpoch) {
            projectEpoch_.store(nextEpoch, std::memory_order_release);
            emit projectEpochChanged();
        }
        applyStagedMergeState({}, false, {});
        publishTrustedPreviews({});
        if (notifyReview) emit projectAboutToBeReplaced(nextEpoch);
        return access_->projectAboutToBeReplaced(nextEpoch);
    };
    if (QThread::currentThread() == thread()) return perform();

    const auto waiter = std::make_shared<ReplacementHandshake>();
    {
        std::lock_guard lock(replacementWaitersMutex_);
        if (shuttingDown_.load(std::memory_order_acquire)) return std::nullopt;
        replacementWaiters_.erase(
            std::remove_if(replacementWaiters_.begin(), replacementWaiters_.end(),
                           [](const auto& weak) { return weak.expired(); }),
            replacementWaiters_.end());
        replacementWaiters_.push_back(waiter);
    }
    const bool invoked = QMetaObject::invokeMethod(this,
        [this, waiter, perform] {
            if (!waiter->begin()) return;
            try {
                waiter->complete(perform());
            } catch (...) {
                waiter->fail(std::current_exception());
            }
        }, Qt::QueuedConnection);
    if (!invoked) waiter->cancel();
    return waiter->wait();
}

void StudioController::cancelPendingProjectReplacementWaiters() noexcept {
    std::vector<std::shared_ptr<ReplacementHandshake>> pending;
    {
        std::lock_guard lock(replacementWaitersMutex_);
        pending.reserve(replacementWaiters_.size());
        for (const auto& weak : replacementWaiters_)
            if (auto waiter = weak.lock()) pending.push_back(std::move(waiter));
        replacementWaiters_.clear();
    }
    for (const auto& waiter : pending) waiter->cancel();
}

void StudioController::applyStagedMergeState(QJsonObject stage, bool busy, QString error) {
    const bool clearPreview = stage.isEmpty();
    stagedMerge_ = std::move(stage);
    stagedMergeBusy_ = busy;
    stagedMergeError_ = std::move(error);
    emit stagedMergeChanged();
    if (clearPreview) applyStagedMergePreview({});
}

void StudioController::applyStagedMergePreview(QJsonObject preview) {
    if (stagedMergePreview_ == preview) return;
    stagedMergePreview_ = std::move(preview);
    emit stagedMergePreviewChanged();
}

void StudioController::publishTrustedPreviews(const QJsonArray& previews) {
    if (review_) review_->setTrustedPreviews(previews);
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
    if (rejectReadOnlyRecoveryEdit()) return;
    setStatus(QStringLiteral("正在检查工程保存状态…"));
    invokeWorker([](Worker& worker) { worker.save(); });
}

void StudioController::saveProjectAs(const QString& path) {
    saveProjectAs(path, false);
}

void StudioController::saveProjectAs(const QString& path, bool confirmed) {
    setStatus(QStringLiteral("正在保存工程副本…"));
    invokeWorker([path, confirmed](Worker& worker) { worker.saveAs(path, confirmed); });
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
void StudioController::refreshAssetStatuses() {
    invokeWorker([](Worker& worker) { worker.refreshAssetStatuses(); });
}
void StudioController::importAudioClip(const QString& sourcePath, const QString& branch,
                                       const QString& expectedHead, const QString& trackId,
                                       double startQuarterNotes, quint64 sourceStartFrame,
                                       quint64 sourceEndFrame) {
    importAudioClip(sourcePath, branch, expectedHead, trackId, startQuarterNotes,
                    sourceStartFrame, sourceEndFrame, false);
}

void StudioController::importAudioClip(const QString& sourcePath, const QString& branch,
                                       const QString& expectedHead, const QString& trackId,
                                       double startQuarterNotes, quint64 sourceStartFrame,
                                       quint64 sourceEndFrame, bool referenceTrack) {
    if (rejectReadOnlyRecoveryEdit()) return;
    invokeWorker([sourcePath, branch, expectedHead, trackId, startQuarterNotes,
                  sourceStartFrame, sourceEndFrame, referenceTrack](Worker& worker) {
        worker.importAudioClip(sourcePath, branch, expectedHead, trackId, startQuarterNotes,
                               sourceStartFrame, sourceEndFrame, referenceTrack);
    });
}
void StudioController::importSamplerPad(const QString& sourcePath, const QString& branch,
                                        const QString& expectedHead, const QString& deviceId,
                                        const QString& trackId, const QString& deviceKind,
                                        int key, int rootKey, quint64 sourceStartFrame,
                                        quint64 sourceEndFrame, double gain,
                                        const QString& chokeGroup, const QString& label) {
    if (rejectReadOnlyRecoveryEdit()) return;
    invokeWorker([sourcePath, branch, expectedHead, deviceId, trackId, deviceKind,
                  key, rootKey, sourceStartFrame, sourceEndFrame, gain, chokeGroup, label](Worker& worker) {
        worker.importSamplerPad(sourcePath, branch, expectedHead, deviceId, trackId, deviceKind,
                                key, rootKey, sourceStartFrame, sourceEndFrame, gain, chokeGroup, label);
    });
}
void StudioController::importWavetableAsset(const QString& sourcePath, const QString& branch,
                                            const QString& expectedHead, const QString& deviceId) {
    importWavetableAsset(sourcePath, branch, expectedHead, deviceId, -1);
}

void StudioController::importWavetableAsset(const QString& sourcePath, const QString& branch,
                                            const QString& expectedHead, const QString& deviceId,
                                            int assetIndex) {
    if (rejectReadOnlyRecoveryEdit()) return;
    invokeWorker([sourcePath, branch, expectedHead, deviceId, assetIndex](Worker& worker) {
        worker.importWavetableAsset(sourcePath, branch, expectedHead, deviceId, assetIndex);
    });
}
void StudioController::instantiateBuiltInKit(const QString& kitId, const QString& branch,
                                             const QString& expectedHead) {
    instantiateBuiltInKit(kitId, branch, expectedHead, QString{}, 0);
}
void StudioController::instantiateBuiltInKit(const QString& kitId, const QString& branch,
                                             const QString& expectedHead, const QString& trackId) {
    instantiateBuiltInKit(kitId, branch, expectedHead, trackId, 0);
}

void StudioController::instantiateBuiltInKit(const QString& kitId, const QString& branch,
                                             const QString& expectedHead, const QString& trackId,
                                             quint64 seed) {
    if (rejectReadOnlyRecoveryEdit()) return;
    invokeWorker([kitId, branch, expectedHead, trackId, seed](Worker& worker) {
        worker.instantiateBuiltInKit(kitId, branch, expectedHead, trackId, seed);
    });
}
void StudioController::relinkAssetSource(const QString& assetId, const QString& sourcePath,
                                         const QString& expectedSha256, const QString& branch,
                                         const QString& expectedHead) {
    if (rejectReadOnlyRecoveryEdit()) return;
    invokeWorker([assetId, sourcePath, expectedSha256, branch, expectedHead](Worker& worker) {
        worker.relinkAssetSource(assetId, sourcePath, expectedSha256, branch, expectedHead);
    });
}
void StudioController::replaceAsset(const QString& assetId, const QString& sourcePath,
                                    bool confirmed, const QString& branch,
                                    const QString& expectedHead) {
    if (rejectReadOnlyRecoveryEdit()) return;
    invokeWorker([assetId, sourcePath, confirmed, branch, expectedHead](Worker& worker) {
        worker.replaceAsset(assetId, sourcePath, confirmed, branch, expectedHead);
    });
}
QString StudioController::newEntityId(const QString& prefix) const {
    QString safePrefix;
    for (const QChar character : prefix) {
        if (character.isLetterOrNumber() || character == QLatin1Char('_') ||
            character == QLatin1Char('-') || character == QLatin1Char('.'))
            safePrefix.append(character);
    }
    if (safePrefix.isEmpty()) safePrefix = QStringLiteral("entity");
    return generatedId(safePrefix);
}
void StudioController::startMidiTake(const QString& trackId) {
    if (rejectReadOnlyRecoveryEdit()) return;
    invokeWorker([trackId](Worker& worker) { worker.startMidiTake(trackId); });
}
void StudioController::stopMidiTake() { invokeWorker([](Worker& worker) { worker.stopMidiTake(); }); }
void StudioController::acceptTake(const QString& takeId) {
    if (rejectReadOnlyRecoveryEdit()) return;
    invokeWorker([takeId](Worker& worker) { worker.acceptTake(takeId); });
}
void StudioController::retryTake(const QString& takeId) {
    if (rejectReadOnlyRecoveryEdit()) return;
    invokeWorker([takeId](Worker& worker) { worker.retryTake(takeId); });
}
void StudioController::discardTake(const QString& takeId) {
    if (rejectReadOnlyRecoveryEdit()) return;
    invokeWorker([takeId](Worker& worker) { worker.discardTake(takeId); });
}
void StudioController::refreshMidiInputDevices() {
    invokeWorker([](Worker& worker) { worker.refreshMidiInputDevices(); });
}
void StudioController::selectMidiInputDevice(const QString& sourceId, int sourceSlot) {
    invokeWorker([sourceId, sourceSlot](Worker& worker) {
        worker.selectMidiInputDevice(sourceId, sourceSlot);
    });
}
void StudioController::refreshAudioOutputDevices() {
    invokeWorker([](Worker& worker) { worker.refreshAudioOutputDevices(); });
}
void StudioController::selectAudioOutputDevice(const QString& deviceId) {
    invokeWorker([deviceId](Worker& worker) { worker.selectAudioOutputDevice(deviceId); });
}
void StudioController::audioRecordingAction(const QString& action, const QJsonObject& options) {
    if (action != QStringLiteral("stop") && rejectReadOnlyRecoveryEdit()) return;
    invokeWorker([action, options](Worker& worker) {
        worker.dispatchAudioWorkspaceAction(
            true, QStringLiteral("recording.") + action, options);
    });
}
void StudioController::audioBakeAction(const QString& action, const QJsonObject& options) {
    if (rejectReadOnlyRecoveryEdit()) return;
    invokeWorker([action, options](Worker& worker) {
        worker.dispatchAudioWorkspaceAction(
            false, QStringLiteral("bake.") + action, options);
    });
}
void StudioController::trackFreezeAction(const QString& action, const QJsonObject& options) {
    if (rejectReadOnlyRecoveryEdit()) return;
    invokeWorker([action, options](Worker& worker) {
        worker.dispatchTrackFreezeAction(action, options);
    });
}
void StudioController::armMidiTake(const QString& trackId) {
    if (rejectReadOnlyRecoveryEdit()) return;
    invokeWorker([trackId](Worker& worker) { worker.armMidiTrack(trackId); });
}
void StudioController::beginMidiTake() {
    if (rejectReadOnlyRecoveryEdit()) return;
    invokeWorker([](Worker& worker) { worker.beginMidiTake(); });
}
void StudioController::endMidiTake() { invokeWorker([](Worker& worker) { worker.endMidiTake(); }); }
void StudioController::setMidiMonitorEnabled(bool enabled) {
    invokeWorker([enabled](Worker& worker) { worker.setMidiMonitorEnabled(enabled); });
}
void StudioController::setMetronomeEnabled(bool enabled) {
    invokeWorker([enabled](Worker& worker) { worker.setMetronomeEnabled(enabled); });
}
void StudioController::auditionMidiNote(const QString& trackId, int pitch, int velocity, bool pressed) {
    if (pressed && readOnlyRecovery_ && rejectReadOnlyRecoveryEdit()) return;
    invokeWorker([trackId, pitch, velocity, pressed](Worker& worker) {
        worker.auditionMidiNote(trackId, pitch, velocity, pressed);
    });
}
void StudioController::keyboardMidiNote(int pitch, int velocity, bool pressed) {
    if (pressed && readOnlyRecovery_ && rejectReadOnlyRecoveryEdit()) return;
    invokeWorker([pitch, velocity, pressed](Worker& worker) {
        worker.keyboardMidiNote(pitch, velocity, pressed);
    });
}
void StudioController::releaseKeyboardMidiNotes() {
    invokeWorker([](Worker& worker) { worker.releaseKeyboardMidiNotes(); });
}
void StudioController::dispatchBatch(const QJsonArray& operations, const QString& label,
                                    const QString& expectedHead, const QString& branch) {
    if (rejectReadOnlyRecoveryEdit()) return;
    invokeWorker([operations, label, expectedHead, branch](Worker& worker) {
        worker.dispatchBatch(operations, label, expectedHead, branch);
    });
}
QString StudioController::dispatchBatchWithId(const QJsonArray& operations, const QString& label,
                                              const QString& expectedHead, const QString& branch) {
    const QString requestId = uuid();
    const auto postCorrelatedFailure = [this, requestId](const QString& message) {
        const QPointer<StudioController> guard(this);
        QMetaObject::invokeMethod(this, [guard, requestId, message] {
            if (guard) emit guard->operationFinishedFor(requestId, false, message);
        }, Qt::QueuedConnection);
    };
    if (rejectReadOnlyRecoveryEdit(QStringLiteral("edit"))) {
        postCorrelatedFailure(errorText_);
        return requestId;
    }
    if (!worker_ || !workerThread_.isRunning()) {
        postCorrelatedFailure(QStringLiteral("工程服务未就绪；批量编辑未提交。"));
        return requestId;
    }
    invokeWorker([operations, label, expectedHead, branch, requestId](Worker& worker) {
        worker.dispatchBatch(operations, label, expectedHead, branch, requestId);
    });
    return requestId;
}
void StudioController::requestWaveformPeaks(const QString& sourceId, const QString& requestId) {
    requestWaveformPeaks(sourceId, requestId, 256);
}

void StudioController::requestWaveformPeaks(const QString& sourceId,
                                            const QString& requestId, int bins) {
    invokeWorker([sourceId, requestId, bins](Worker& worker) {
        worker.requestWaveformPeaks(sourceId, requestId, bins);
    });
}
void StudioController::requestAssetWaveformPeaks(const QString& assetId,
                                                 const QString& requestId,
                                                 quint64 startFrame, quint64 endFrame) {
    requestAssetWaveformPeaks(assetId, requestId, startFrame, endFrame, 256);
}

void StudioController::requestAssetWaveformPeaks(const QString& assetId,
                                                 const QString& requestId,
                                                 quint64 startFrame, quint64 endFrame,
                                                 int bins) {
    invokeWorker([assetId, requestId, startFrame, endFrame, bins](Worker& worker) {
        worker.requestAssetWaveformPeaks(assetId, requestId, startFrame, endFrame, bins);
    });
}


void StudioController::play() {
    if (readOnlyRecovery_) {
        bool frozenEligible = externalRecoveryStatus_.value(QStringLiteral("available")).toBool(false);
        const QJsonArray devices = externalRecoveryStatus_.value(QStringLiteral("devices")).toArray();
        for (const QJsonValue value : devices) {
            const QJsonObject device = value.toObject();
            const QJsonArray tracks = device.value(QStringLiteral("track_ids")).toArray();
            const QJsonArray frozen = device.value(QStringLiteral("current_frozen_track_ids")).toArray();
            for (const QJsonValue track : tracks) {
                const bool found = std::any_of(frozen.begin(), frozen.end(), [&](const QJsonValue& id) {
                    return id.toString() == track.toString();
                });
                if (!found) frozenEligible = false;
            }
        }
        const bool currentGraph =
            !liveGraphStatus_.value(QStringLiteral("compiling")).toBool() &&
            liveGraphStatus_.value(QStringLiteral("error")).toString().isEmpty() &&
            !liveGraphStatus_.value(QStringLiteral("rendering_original_sources")).toBool() &&
            liveGraphStatus_.value(QStringLiteral("active_project_id")).toString() ==
                project_.value(QStringLiteral("id")).toString() &&
            liveGraphStatus_.value(QStringLiteral("active_branch")).toString() == branchName_ &&
            liveGraphStatus_.value(QStringLiteral("active_revision")).toString() == revisionId_;
        if (!frozenEligible || !currentGraph) {
            const QString message = QStringLiteral(
                "缺失外部设备：当前修订没有可安全播放的已验证冻结图；旧实时图已拒绝重播。");
            setError(message);
            setStatus(QStringLiteral("只允许检查、导出预检与另存为。"));
            emit operationFinished(false, message);
            return;
        }
    }
    invokeWorker([](Worker& worker) {
        worker.setTransport([](divisi::LiveRuntime& live) { return live.play(); }, QStringLiteral("播放"));
    });
}
void StudioController::pause() {
    invokeWorker([](Worker& worker) {
        worker.releaseKeyboardMidiNotes();
        worker.setTransport([](divisi::LiveRuntime& live) { return live.pause(); },
                            QStringLiteral("暂停"), true);
    });
}
void StudioController::stop() {
    invokeWorker([](Worker& worker) {
        if (worker.audioRecordingActive()) {
            worker.releaseKeyboardMidiNotes();
            worker.dispatchAudioWorkspaceAction(
                true, QStringLiteral("recording.stop"), QJsonObject{});
            return;
        }
        worker.releaseKeyboardMidiNotes();
        worker.setTransport([](divisi::LiveRuntime& live) { return live.stop(true); },
                            QStringLiteral("停止"), true);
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
    const QString previousClip = selectedClipId_;
    const QJsonArray clips = project_.value(QStringLiteral("clips")).toArray();
    const auto found = std::find_if(clips.begin(), clips.end(), [&](const QJsonValue& value) {
        return value.toObject().value(QStringLiteral("id")).toString() == selectedClipId_ &&
               value.toObject().value(QStringLiteral("track_id")).toString() == id;
    });
    if (found == clips.end()) selectedClipId_.clear();
    emit selectionChanged();
    if (previousClip != selectedClipId_) {
        const QString clipId = selectedClipId_;
        invokeWorker([clipId](Worker& worker) { worker.refreshAudioBakeRecipe(clipId); });
    }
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
    const QString clipId = selectedClipId_;
    invokeWorker([clipId](Worker& worker) { worker.refreshAudioBakeRecipe(clipId); });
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
    if (readOnlyRecovery_) {
        static const QSet<QString> readOnlyServiceMethods{
            QStringLiteral("branches"), QStringLiteral("history"),
            QStringLiteral("diff"), QStringLiteral("inspect")};
        if (!readOnlyServiceMethods.contains(method) &&
            rejectReadOnlyRecoveryEdit(method)) return;
    }
    invokeWorker([method, params](Worker& worker) { worker.runServiceRequest(method, params); });
}
void StudioController::previewStagedMerge(const QString& targetBranch,
                                           const QString& expectedHead,
                                           const QJsonArray& sources) {
    if (stagedMergeBusy_) {
        applyStagedMergeState(stagedMerge_,
            true, QStringLiteral("已有合并预览操作正在进行"));
        return;
    }
    const quint64 requestEpoch = projectEpoch();
    applyStagedMergePreview({});
    applyStagedMergeState(stagedMerge_, true, {});
    invokeWorker([targetBranch, expectedHead, sources, requestEpoch](Worker& worker) {
        if (worker.projectEpoch != requestEpoch) {
            worker.stagedMergeFailure(QStringLiteral("工程已切换，已拒绝过期的合并预览"));
            return;
        }
        worker.previewStagedMerge(targetBranch, expectedHead, sources);
    });
}

void StudioController::commitStagedMerge(const QString& transactionId,
                                          const QString& expectedHead) {
    if (rejectReadOnlyRecoveryEdit()) return;
    const quint64 requestEpoch = projectEpoch();
    applyStagedMergeState(stagedMerge_, true, {});
    invokeWorker([transactionId, expectedHead, requestEpoch](Worker& worker) {
        if (worker.projectEpoch != requestEpoch) {
            worker.stagedMergeFailure(QStringLiteral("工程已切换，已拒绝过期的合并提交"));
            return;
        }
        worker.commitStagedMerge(transactionId, expectedHead);
    });
}

void StudioController::discardStagedMerge(const QString& transactionId) {
    const quint64 requestEpoch = projectEpoch();
    applyStagedMergeState(stagedMerge_, true, {});
    invokeWorker([transactionId, requestEpoch](Worker& worker) {
        if (worker.projectEpoch != requestEpoch) {
            worker.stagedMergeFailure(QStringLiteral("工程已切换，已拒绝过期的合并丢弃"));
            return;
        }
        worker.discardStagedMerge(transactionId);
    });
}

QObject* StudioController::review() const { return review_; }
QObject* StudioController::access() const { return access_; }

void StudioController::requestReviewImage(
    const QString& jobId, const QString& artifactId,
    std::function<void(QImage, QString)> completion) {
    if (!completion) return;
    const quint64 requestEpoch = projectEpoch();
    auto callback = std::make_shared<std::function<void(QImage, QString)>>(
        std::move(completion));
    const auto failRequest = [callback](QString message) {
        if (!*callback) return;
        auto deliver = std::move(*callback);
        deliver({}, std::move(message));
    };
    const QPointer<StudioController> guard(this);
    const bool queued = QMetaObject::invokeMethod(this,
        [guard, jobId, artifactId, requestEpoch, callback, failRequest]() mutable {
            if (!guard) return;
            if (guard->shuttingDown_.load(std::memory_order_acquire) ||
                !guard->worker_ || !guard->workerThread_.isRunning() ||
                !guard->worker_->context) {
                failRequest(QStringLiteral("桌面宿主已关闭"));
                return;
            }
            StudioController::Worker* worker = guard->worker_;
            const bool workerQueued = QMetaObject::invokeMethod(worker->context,
                [worker, jobId, artifactId, requestEpoch, callback]() mutable {
                    if (!*callback) return;
                    auto deliver = std::move(*callback);
                    worker->fetchReviewImageSafely(jobId, artifactId, requestEpoch,
                                                   std::move(deliver));
                }, Qt::QueuedConnection);
            if (!workerQueued)
                failRequest(QStringLiteral("无法启动授权图像读取"));
        }, Qt::QueuedConnection);
    if (!queued) failRequest(QStringLiteral("图像请求已取消"));
}
void StudioController::dispatchGatewayRequest(nlohmann::json request,
                                             divisi::ClientContext client,
                                             std::stop_token stopToken,
                                             divisi::GatewayCompletion completion) {
    dispatchGatewayRequest(std::move(request), std::move(client), projectEpoch(),
                           std::move(stopToken), std::move(completion));
}

void StudioController::dispatchGatewayRequest(nlohmann::json request,
                                             divisi::ClientContext client,
                                             quint64 expectedEpoch,
                                             std::stop_token stopToken,
                                             divisi::GatewayCompletion completion) {
    if (!completion) return;
    invokeWorker([request = std::move(request), client = std::move(client), expectedEpoch,
                  stopToken = std::move(stopToken), completion = std::move(completion)](Worker& worker) mutable {
        const nlohmann::json id = request.is_object()
            ? request.value("id", nlohmann::json(nullptr)) : nlohmann::json(nullptr);
        if (stopToken.stop_requested()) {
            completion({{"jsonrpc", "2.0"}, {"id", id},
                        {"error", {{"code", -32800}, {"message", "request cancelled"},
                                   {"data", {{"code", "REQUEST_CANCELLED"}}}}}});
            return;
        }
        if (worker.projectEpoch != expectedEpoch) {
            completion({{"jsonrpc", "2.0"}, {"id", id},
                        {"error", {{"code", -32000}, {"message", "project epoch changed"},
                                   {"data", {{"code", "STALE_PROJECT_EPOCH"}}}}}});
            return;
        }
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
                    worker.publishState(false, true);
                }
            }
            completion(response);
        } catch (const std::exception&) {
            completion({{"jsonrpc", "2.0"}, {"id", id},
                        {"error", {{"code", -32000}, {"message", "Session dispatch failed"},
                                   {"data", {{"code", "INTERNAL_ERROR"}}}}}});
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
    if (rejectReadOnlyRecoveryEdit()) return;
    invokeWorker([kind, clipId, ids](Worker& worker) { worker.deleteTimelineSelection(kind, clipId, ids); });
}
void StudioController::duplicateTimelineSelection(const QString& kind, const QString& clipId, const QStringList& ids) {
    if (rejectReadOnlyRecoveryEdit()) return;
    invokeWorker([kind, clipId, ids](Worker& worker) { worker.duplicateTimelineSelection(kind, clipId, ids); });
}
void StudioController::dispatchOperation(const QString& operation, const QJsonObject& args) {
    if (rejectReadOnlyRecoveryEdit()) return;
    invokeWorker([operation, args](Worker& worker) { worker.dispatchOperation(operation, args); });
}
void StudioController::beginEditGesture(const QString& kind, const QJsonObject& target, const QJsonObject& initial) {
    if (rejectReadOnlyRecoveryEdit()) return;
    invokeWorker([kind, target, initial](Worker& worker) { worker.beginEditGesture(kind, target, initial); });
}
void StudioController::updateEditGesture(const QJsonObject& values) {
    if (rejectReadOnlyRecoveryEdit()) return;
    invokeWorker([values](Worker& worker) { worker.updateEditGesture(values); });
}
void StudioController::endEditGesture() {
    if (rejectReadOnlyRecoveryEdit()) return;
    invokeWorker([](Worker& worker) { worker.endEditGesture(); });
}
void StudioController::cancelEditGesture() { invokeWorker([](Worker& worker) { worker.cancelEditGesture(); }); }
void StudioController::beginParameterGesture(const QString& deviceId, const QString& key, double value) {
    if (rejectReadOnlyRecoveryEdit()) return;
    invokeWorker([deviceId, key, value](Worker& worker) { worker.beginParameterGesture(deviceId, key, value); });
}
void StudioController::previewParameterGesture(double value) {
    if (rejectReadOnlyRecoveryEdit()) return;
    invokeWorker([value](Worker& worker) { worker.previewParameterGesture(value); });
}
void StudioController::endParameterGesture() {
    if (rejectReadOnlyRecoveryEdit()) return;
    invokeWorker([](Worker& worker) { worker.finishParameterGesture(true); });
}
void StudioController::cancelParameterGesture() { invokeWorker([](Worker& worker) { worker.finishParameterGesture(false); }); }
void StudioController::setAutomationWriteArmed(bool armed, const QString& target) {
    if (armed && rejectReadOnlyRecoveryEdit()) return;
    const QString nextTarget = armed ? target : QString{};
    if (automationWriteArmed_ == armed && automationWriteTarget_ == nextTarget) return;
    automationWriteArmed_ = armed;
    automationWriteTarget_ = nextTarget;
    emit automationWriteChanged();
    invokeWorker([armed, nextTarget](Worker& worker) {
        worker.setAutomationWriteArmed(armed, nextTarget);
    });
}
void StudioController::deleteSelection() {
    if (rejectReadOnlyRecoveryEdit()) return;
    const QString clip = selectedClipId_;
    if (clip.isEmpty()) return;
    invokeWorker([clip](Worker& worker) { worker.deleteTimelineSelection(QStringLiteral("clip"), clip, {clip}); });
}
void StudioController::duplicateSelection() {
    if (rejectReadOnlyRecoveryEdit()) return;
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
void StudioController::undo() {
    if (rejectReadOnlyRecoveryEdit()) return;
    invokeWorker([](Worker& worker) { worker.runUndo(false); });
}
void StudioController::redo() {
    if (rejectReadOnlyRecoveryEdit()) return;
    invokeWorker([](Worker& worker) { worker.runUndo(true); });
}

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
DIVISI_GETTER(automationWriteArmed, automationWriteArmed_, bool)
DIVISI_GETTER(automationWriteTarget, automationWriteTarget_, QString)
DIVISI_GETTER(playheadQuarterNotes, playheadQuarterNotes_, double)
DIVISI_GETTER(loopEnabled, loopEnabled_, bool)
DIVISI_GETTER(loopStartQuarterNotes, loopStartQuarterNotes_, double)
DIVISI_GETTER(loopEndQuarterNotes, loopEndQuarterNotes_, double)
DIVISI_GETTER(masterPeakLeft, masterPeakLeft_, double)
DIVISI_GETTER(masterPeakRight, masterPeakRight_, double)
DIVISI_GETTER(trackPeaks, trackPeaks_, QJsonObject)
DIVISI_GETTER(parameterReadouts, parameterReadouts_, QJsonObject)
DIVISI_GETTER(deviceCatalog, deviceCatalog_, QJsonObject)
DIVISI_GETTER(modularNodeCatalog, modularNodeCatalog_, QJsonObject)
DIVISI_GETTER(modulationSourceCatalog, modulationSourceCatalog_, QJsonObject)
DIVISI_GETTER(synthModulationSourceCatalog, synthModulationSourceCatalog_, QJsonArray)
DIVISI_GETTER(canUndo, canUndo_, bool)
DIVISI_GETTER(canRedo, canRedo_, bool)
DIVISI_GETTER(history, history_, QJsonArray)
DIVISI_GETTER(branches, branches_, QJsonArray)
DIVISI_GETTER(capabilities, capabilities_, QJsonObject)
DIVISI_GETTER(midiTakes, midiTakes_, QJsonArray)
DIVISI_GETTER(audioRecording, audioRecording_, QJsonObject)
DIVISI_GETTER(audioBake, audioBake_, QJsonObject)
DIVISI_GETTER(trackFreeze, trackFreeze_, QJsonObject)
DIVISI_GETTER(liveGraphStatus, liveGraphStatus_, QJsonObject)
DIVISI_GETTER(assetStatuses, assetStatuses_, QJsonArray)
DIVISI_GETTER(midiInputDevices, midiInputDevices_, QJsonArray)
DIVISI_GETTER(midiInputDeviceId, midiInputDeviceId_, QString)
DIVISI_GETTER(midiInputDeviceName, midiInputDeviceName_, QString)
DIVISI_GETTER(midiInputError, midiInputError_, QString)
DIVISI_GETTER(audioOutputDevices, audioOutputDevices_, QJsonArray)
DIVISI_GETTER(audioOutputDeviceId, audioOutputDeviceId_, QString)
DIVISI_GETTER(audioOutputError, audioOutputError_, QString)
DIVISI_GETTER(armedMidiTrackId, armedMidiTrackId_, QString)
DIVISI_GETTER(midiMonitorEnabled, midiMonitorEnabled_, bool)
DIVISI_GETTER(metronomeEnabled, metronomeEnabled_, bool)
DIVISI_GETTER(musicTime, musicTime_, QObject*)
DIVISI_GETTER(delivery, delivery_, QObject*)
DIVISI_GETTER(trialWorkspace, trialWorkspace_, QObject*)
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
bool StudioController::rejectReadOnlyRecoveryEdit(const QString& serviceMethod) {
    if (!readOnlyRecovery_) return false;
    const QString message = QStringLiteral(
        "当前工程含未解析的外部设备，处于只读恢复状态；此编辑未执行。请检查缺失状态或另存为。");
    setError(message);
    setStatus(QStringLiteral("只允许检查、有效冻结音频预检与另存为。"));
    if (serviceMethod.isEmpty()) emit operationFinished(false, message);
    else emit serviceError(serviceMethod, message);
    return true;
}

void StudioController::applyState(State state) {
    if (state.projectEpoch < projectEpoch()) return;
    const bool projectChanged = projectName_ != state.projectName || project_ != state.project ||
        readOnlyRecovery_ != state.readOnlyRecovery ||
        externalRecoveryStatus_ != state.externalRecoveryStatus;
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
    const bool midiTakesChanged = midiTakes_ != state.midiTakes;
    const bool audioRecordingChanged = audioRecording_ != state.audioRecording;
    const bool audioBakeChanged = audioBake_ != state.audioBake;
    const bool trackFreezeChanged = trackFreeze_ != state.trackFreeze;
    const bool liveGraphStatusChanged = liveGraphStatus_ != state.liveGraphStatus;
    const bool midiDevicesChanged = midiInputDevices_ != state.midiInputDevices ||
        midiInputDeviceId_ != state.midiInputDeviceId ||
        midiInputDeviceName_ != state.midiInputDeviceName ||
        midiInputError_ != state.midiInputError;
    const bool audioDevicesChanged = audioOutputDevices_ != state.audioOutputDevices ||
        audioOutputDeviceId_ != state.audioOutputDeviceId ||
        audioOutputError_ != state.audioOutputError;
    const bool midiStateChanged = armedMidiTrackId_ != state.armedMidiTrackId ||
        midiMonitorEnabled_ != state.midiMonitorEnabled ||
        metronomeEnabled_ != state.metronomeEnabled;
    const bool assetStatusesChanged = assetStatuses_ != state.assetStatuses;

    projectName_ = std::move(state.projectName);
    projectPath_ = std::move(state.projectPath);
    statusText_ = std::move(state.statusText);
    errorText_ = std::move(state.errorText);
    branchName_ = std::move(state.branchName);
    revisionId_ = std::move(state.revisionId);
    project_ = std::move(state.project);
    externalRecoveryStatus_ = std::move(state.externalRecoveryStatus);
    readOnlyRecovery_ = state.readOnlyRecovery;
    if (projectChanged && musicTime_) musicTime_->setProject(project_);
    loading_ = state.loading;
    dirty_ = state.dirty;
    playing_ = state.playing;
    if (automationWriteArmed_ && !playing_) setAutomationWriteArmed(false, {});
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
    midiTakes_ = std::move(state.midiTakes);
    audioRecording_ = std::move(state.audioRecording);
    audioBake_ = std::move(state.audioBake);
    trackFreeze_ = std::move(state.trackFreeze);
    liveGraphStatus_ = std::move(state.liveGraphStatus);
    assetStatuses_ = std::move(state.assetStatuses);
    midiInputDevices_ = std::move(state.midiInputDevices);
    midiInputDeviceId_ = std::move(state.midiInputDeviceId);
    midiInputDeviceName_ = std::move(state.midiInputDeviceName);
    midiInputError_ = std::move(state.midiInputError);
    audioOutputDevices_ = std::move(state.audioOutputDevices);
    audioOutputDeviceId_ = std::move(state.audioOutputDeviceId);
    audioOutputError_ = std::move(state.audioOutputError);
    armedMidiTrackId_ = std::move(state.armedMidiTrackId);
    midiMonitorEnabled_ = state.midiMonitorEnabled;
    metronomeEnabled_ = state.metronomeEnabled;
    if (trialWorkspace_)
        trialWorkspace_->updateContext(projectEpoch(), project_.value(QStringLiteral("id")).toString(),
                                       branchName_, revisionId_, loading_);
    if (access_) {
        const bool observationsAvailable =
            state.engineStats.value(QStringLiteral("observations_available")).toBool(false);
        const bool mediaChunkAvailable =
            state.engineStats.value(QStringLiteral("media_chunk_available")).toBool(false);
        const bool tapAvailable =
            state.engineStats.value(QStringLiteral("tap_available")).toBool(false);
        const bool compareAvailable =
            state.engineStats.value(QStringLiteral("compare_available")).toBool(false);
        const bool localFileRefsAvailable = observationsAvailable && mediaChunkAvailable;
        const divisi::GatewayCapabilities hostCapabilities{
            observationsAvailable, observationsAvailable, true,
            localFileRefsAvailable, observationsAvailable};
        const bool capsChanged = !accessCapabilitiesInitialized_ ||
            accessCapabilities_.audio != hostCapabilities.audio ||
            accessCapabilities_.image != hostCapabilities.image ||
            accessCapabilities_.structuredData != hostCapabilities.structuredData ||
            accessCapabilities_.localFileRefs != hostCapabilities.localFileRefs ||
            accessCapabilities_.inlineMedia != hostCapabilities.inlineMedia ||
            accessObservationsAvailable_ != observationsAvailable ||
            accessMediaChunkAvailable_ != mediaChunkAvailable ||
            accessTapAvailable_ != tapAvailable ||
            accessCompareAvailable_ != compareAvailable;
        if (capsChanged) {
            access_->setHostCapabilities(hostCapabilities, observationsAvailable,
                                         mediaChunkAvailable, tapAvailable, compareAvailable);
            accessCapabilities_ = hostCapabilities;
            accessObservationsAvailable_ = observationsAvailable;
            accessMediaChunkAvailable_ = mediaChunkAvailable;
            accessTapAvailable_ = tapAvailable;
            accessCompareAvailable_ = compareAvailable;
            accessCapabilitiesInitialized_ = true;
        }
    }

    if (access_ && !projectPath_.isEmpty() &&
        (appliedProjectEpoch_ != state.projectEpoch || pathChanged || historyChanged)) {
        QStringList branchNames;
        branchNames.reserve(branches_.size());
        for (const auto& value : branches_) {
            const QString name = value.toObject().value(QStringLiteral("name")).toString();
            if (!name.isEmpty()) branchNames.append(name);
        }
        access_->projectReplaced(projectPath_, state.projectEpoch, branchNames);
        appliedProjectEpoch_ = state.projectEpoch;
        emit projectReplaced(state.projectEpoch,
            project_.value(QStringLiteral("id")).toString());
    }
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
    if (midiTakesChanged) emit this->midiTakesChanged();
    if (audioRecordingChanged) emit this->audioRecordingChanged();
    if (audioBakeChanged) emit this->audioBakeChanged();
    if (trackFreezeChanged) emit this->trackFreezeChanged();
    if (liveGraphStatusChanged) emit this->liveGraphStatusChanged();
    if (assetStatusesChanged) emit this->assetStatusesChanged();
    if (midiDevicesChanged) emit this->midiDevicesChanged();
    if (audioDevicesChanged) emit this->audioDevicesChanged();
    if (midiStateChanged) emit this->midiStateChanged();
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
    if (!shuttingDown_.load(std::memory_order_acquire) &&
        (projectChanged || revisionChanged || selectionWasChanged)) {
        const QString clipId = selectedClipId_;
        invokeWorker([clipId](Worker& worker) { worker.refreshAudioBakeRecipe(clipId); });
    }
}

} // namespace divisi::desktop
