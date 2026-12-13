#include "studio_controller.hpp"
#include "delivery_controller.hpp"

#include <divisi/commands.hpp>
#include <divisi/catalog.hpp>
#include <divisi/live.hpp>
#include <divisi/pipewire.hpp>
#include <divisi/model.hpp>
#include <divisi/synth.hpp>
#include <divisi/midi.hpp>
#include <divisi/take.hpp>
#include <divisi/session.hpp>
#include <divisi/observation.hpp>
#include <divisi/media.hpp>

#include <nlohmann/json.hpp>

#include <QByteArray>
#include <QUrl>
#include <QDir>
#include <QJsonDocument>
#include <QJsonParseError>
#include <QMetaObject>
#include <QPointer>
#include <QRunnable>
#include <QStandardPaths>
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
#include <set>
#include <mutex>
#include <span>
#include <stdexcept>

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
    QJsonArray midiTakes;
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
    QJsonArray assetStatuses;
    StudioController* owner{};
    QObject* context{};
    LaunchOptions options;
    std::unique_ptr<divisi::Session> session;
    std::unique_ptr<divisi::LiveRuntime> live;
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
    std::function<bool(divisi::LiveRuntime&)> deferredTransportAction;
    QString deferredTransportLabel;
    std::map<std::string, RetainedTakePlan, std::less<>> retainedTakePlans;
    std::uint64_t nextTakeId{1};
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
    double loopSelectionStartQuarterNotes{};
    double loopSelectionEndQuarterNotes{16.0};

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

    State captureState(bool resetSelection, bool refreshServiceState = false) {
        State state;
        state.loading = false;
        state.errorText = lastError;
        state.statusText = lastError.isEmpty() ? QStringLiteral("工程已就绪") : QStringLiteral("工程操作失败");
        state.resetSelection = resetSelection;
        state.loopStartQuarterNotes = loopSelectionStartQuarterNotes;
        state.loopEndQuarterNotes = loopSelectionEndQuarterNotes;
        state.parameterReadouts = {};
        state.engineStats = QJsonObject{{QStringLiteral("audio_available"), false},
                                        {QStringLiteral("pipewire_connected"), false}};
        state.trackPeaks = {};
        state.midiTakes = takeStateArray();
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
        const bool refresh = refreshServiceState || cachedProject.isEmpty() ||
            cachedBranch != service.activeBranch || cachedRevision != service.headRevision;
        if (refresh) {
            cachedProject = currentProject();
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
            cachedHistory = {};
            QString historyError;
            const auto [historyOk, historyResult] = rpcResult(QStringLiteral("history"),
                Json{{"branch", service.activeBranch}, {"limit", 100}}, &historyError);
            if (historyOk && historyResult.is_object() && historyResult.contains("revisions"))
                cachedHistory = toQJsonArray(historyResult.at("revisions"));
        }
        state.assetStatuses = assetStatuses;
        state.project = cachedProject;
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
        if (live) {
            auto currentStats = live->stats();
            const auto graph = live->graph_status();
            const bool activeProjectGraph = graph.activeBranch == service.activeBranch &&
                graph.activeRevision == service.headRevision && graph.request != 0 &&
                graph.activeRequest == graph.request && !graph.compiling && graph.error.empty();
            const bool pipewireFailed = currentStats.pipewire.state == divisi::PipeWireState::error;
            const bool audioStreaming = audioAvailable && activeProjectGraph &&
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
                loopSelectionStartQuarterNotes =
                    frameToQn(transport.loop->startFrame, state.project);
                loopSelectionEndQuarterNotes =
                    frameToQn(transport.loop->endFrame, state.project);
            }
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
            const double currentQn = state.playheadQuarterNotes;
            QJsonObject readouts;
            for (const auto& parameter : live->parameter_snapshots()) {
                if (parameter.target.branch != service.activeBranch) continue;
                const QString deviceId = qString(parameter.target.address.deviceId);
                const QString key = qString(parameter.target.address.key);
                if (!currentParameterAddresses.contains(deviceId + addressSeparator + key)) continue;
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
        if (!activeTake) return false;
        const QString phase = activeTake->stopRequested ? QStringLiteral("正在结束")
            : activeTake->awaitingTransportStart ? QStringLiteral("正在等待播放启动")
            : QStringLiteral("正在录制");
        fail(QStringLiteral("MIDI Take %1；请先结束录制后再%2工程").arg(phase, operation));
        return true;
    }

    double safeFirstLoopEndQuarterNotes(const QJsonObject& project) const {
        // Project currently stores no transport-loop field; use a safe four-bar span.
        double quarterNotesPerBar = 4.0;
        const QJsonArray meters = project.value(QStringLiteral("time_signature_map")).toArray();
        for (const auto& value : meters) {
            const QJsonObject meter = value.toObject();
            if (quarterNotes(meter.value(QStringLiteral("at"))) > 0.0) continue;
            const double numerator = meter.value(QStringLiteral("numerator")).toDouble(4.0);
            const double denominator = meter.value(QStringLiteral("denominator")).toDouble(4.0);
            if (std::isfinite(numerator) && std::isfinite(denominator) &&
                numerator > 0.0 && denominator > 0.0) {
                quarterNotesPerBar = numerator * 4.0 / denominator;
            }
            break;
        }
        const double endQuarterNotes = quarterNotesPerBar * 4.0;
        return std::isfinite(endQuarterNotes) && endQuarterNotes > 0.0
            ? endQuarterNotes : 16.0;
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

    QString replaceSession(std::unique_ptr<divisi::Session> candidate, bool resetSelection) {
        bool sameContent = false;
        if (session && candidate) {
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
        if (session && subscription) session->unsubscribe(subscription);
        subscription = 0;
        session = std::move(candidate);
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
        parameterGestureToken.clear();
        gestureKind.clear();
        QString transportError;
        if (!sameContent && !demoTransportPending)
            transportError = resetTransportForProject(currentProject());
        if (!transportError.isEmpty()) lastError = transportError;
        subscribeSession();
        publishState(sameContent ? false : resetSelection, true);
        return transportError;
    }

    std::unique_ptr<divisi::Session> openSession(const QString& path) {
        divisi::SessionOptions sessionOptions;
        sessionOptions.observations = observations;
        sessionOptions.live = live.get();
        return divisi::Session::open(fsPath(path), std::move(sessionOptions));
    }

    void openPath(const QString& path, bool resetSelection = true, bool demoStartup = false) {
        if (rejectProjectSwitchDuringTake(QStringLiteral("打开"))) return;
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
                publishState(demoStartup && resetSelection, true);
                succeed(QStringLiteral("工程已打开"));
                return;
            }
            auto candidate = openSession(path);
            if (demoStartup) {
                const auto text = candidate->snapshotJson(client);
                const QJsonDocument doc = QJsonDocument::fromJson(QByteArray::fromStdString(text));
                if (doc.isObject()) primeDemoTransport(doc.object());
            }
            const QString transportError = replaceSession(std::move(candidate), resetSelection);
            if (options.audio && live && !audioAvailable) {
                startAudioIfRequested(true);
                if (!audioAvailable) return;
            }
            if (!transportError.isEmpty()) { fail(transportError); return; }
            succeed(QStringLiteral("已打开工程"));
        } catch (const std::exception& error) {
            fail(QStringLiteral("无法打开工程：%1").arg(QString::fromUtf8(error.what())));
        }
    }

    void primeDemoTransport(const QJsonObject& project) {
        loopSelectionStartQuarterNotes = 64.0;
        loopSelectionEndQuarterNotes = 96.0;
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
        if (rejectProjectSwitchDuringTake(QStringLiteral("加载示例工程"))) return;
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
            const QString transportError = replaceSession(std::move(candidate), true);
            if (options.audio && live && !audioAvailable) {
                startAudioIfRequested(true);
                if (!audioAvailable) return;
            }
            if (!transportError.isEmpty()) { fail(transportError); return; }
            succeed(QStringLiteral("已载入示例工程"));
        } catch (const std::exception& error) {
            fail(QStringLiteral("无法创建示例工程：%1").arg(QString::fromUtf8(error.what())));
        }
    }

    void createNewProject() {
        if (rejectProjectSwitchDuringTake(QStringLiteral("创建新工程"))) return;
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
            const QString transportError = replaceSession(std::move(candidate), true);
            if (options.audio && live && !audioAvailable) {
                startAudioIfRequested(true);
                if (!audioAvailable) return;
            }
            if (!transportError.isEmpty()) { fail(transportError); return; }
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
        succeed(QStringLiteral("所有已提交更改均已保存"));
    }

    void saveAs(const QString& path, bool confirmed) {
        if (rejectProjectSwitchDuringTake(QStringLiteral("另存为"))) return;
        if (!session) { fail(QStringLiteral("没有打开的工程")); return; }
        try {
            const QString previousRoot = repositoryIdentity();
            const auto result = session->saveAs(fsPath(path), client, confirmed);
            if (!result.ok) { fail(errorMessage(result)); return; }
            if (repositoryIdentity() != previousRoot) clearMidiArm();
            succeed(QStringLiteral("工程已另存为"));
        } catch (const std::exception& error) {
            fail(QStringLiteral("另存为失败：%1").arg(QString::fromUtf8(error.what())));
        }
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
        const auto result = session->selectBranch(name.toStdString(), client);
        if (!result.ok) { fail(errorMessage(result)); return; }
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
        if (!audioAvailable || !live) {
            fail(QStringLiteral("音频设备不可用；请检查 PipeWire 或使用正常音频启动"));
            return;
        }
        if (deferredTransportAction) {
            fail(QStringLiteral("已有传输操作等待 MIDI Take 结束"));
            return;
        }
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
        if (!audioAvailable || !live || !session) { fail(QStringLiteral("音频设备不可用")); return; }
        if (!std::isfinite(qn) || qn < 0.0) { fail(QStringLiteral("播放位置无效")); return; }
        const auto project = currentProject();
        const bool ok = live->seek(qnToFrame(qn, project));
        if (!ok) { fail(QStringLiteral("实时引擎未接受定位请求")); return; }
        succeed(QStringLiteral("正在定位"));
    }

    void loop(bool enabled, double startQn, double endQn) {
        if (!session) { fail(QStringLiteral("没有打开的工程")); return; }
        const bool validRange = std::isfinite(startQn) && std::isfinite(endQn) &&
            startQn >= 0.0 && endQn > startQn;
        if (enabled && !validRange) {
            fail(QStringLiteral("循环范围无效"));
            return;
        }
        if (validRange) {
            loopSelectionStartQuarterNotes = startQn;
            loopSelectionEndQuarterNotes = endQn;
        }
        if (!live || !audioAvailable) {
            if (!enabled) {
                succeed(QStringLiteral("循环已关闭；选择范围已保留，无音频时不会走带"));
                return;
            }
            fail(QStringLiteral("音频设备不可用；循环范围已保留但未启用"));
            return;
        }
        const QJsonObject project = currentProject();
        const bool ok = enabled
            ? live->set_loop(divisi::LoopRegion{qnToFrame(startQn, project),
                                               qnToFrame(endQn, project),
                                               divisi::LoopMode::restartFromPreRoll})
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

    void dispatchBatch(const QJsonArray& operations, const QString& label,
                       const QString& expectedHead, const QString& branch) {
        if (!session) { fail(QStringLiteral("没有打开的工程")); return; }
        if (operations.isEmpty()) { fail(QStringLiteral("批量编辑没有任何操作")); return; }
        if (expectedHead.isEmpty() || branch.isEmpty()) {
            fail(QStringLiteral("批量编辑缺少分支或 expected head"));
            return;
        }
        try {
            const auto service = session->state(client);
            if (service.activeBranch != branch.toStdString() ||
                service.headRevision != expectedHead.toStdString()) {
                fail(QStringLiteral("工程版本已变化；批量编辑已拒绝，未自动重基"));
                return;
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
            if (!editOk) { fail(error); return; }
            const std::string transactionId = editResult.value("transaction_id", std::string{});
            if (transactionId.empty()) { fail(QStringLiteral("Session 未返回批量编辑事务标识")); return; }
            Json commitParams{{"branch", branch.toStdString()},
                              {"transaction_id", transactionId},
                              {"expected_head", expectedHead.toStdString()},
                              {"idempotency_key", "studio.batch.commit." + uuid().toStdString()}};
            const auto [commitOk, commitResult] = rpcResult(QStringLiteral("commit"), commitParams, &error);
            if (!commitOk) { fail(error); return; }
            lastError.clear();
            publishState(false, true);
            postResult(true, {});
            postServiceResult(QStringLiteral("commit"), commitResult);
        } catch (const std::exception& error) {
            fail(QStringLiteral("批量编辑事务失败：%1").arg(QString::fromUtf8(error.what())));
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
                const double startQn = quarterNotes(source.value(QStringLiteral("start"))) +
                                       quarterNotes(source.value(QStringLiteral("length")));
                if (!std::isfinite(startQn) || startQn < 0.0) {
                    fail(QStringLiteral("片段副本的新位置无效"));
                    return;
                }
                if (!source.value(QStringLiteral("asset_id")).toString().isEmpty()) {
                    Json body = fromQJsonObject(source);
                    body["id"] = newId.toStdString();
                    body["start"] = rationalTime(startQn);
                    if (source.value(QStringLiteral("timebase")).toString() == QStringLiteral("absolute"))
                        body["absolute_frame_anchor"] = qnToFrame(startQn, project);
                    operations.push_back({{"op", "clip.create"}, {"clip", std::move(body)}});
                } else if (!source.value(QStringLiteral("pattern_id")).toString().isEmpty()) {
                    const QString scope = editScope == QStringLiteral("this_copy")
                        ? QStringLiteral("independent") : QStringLiteral("shared");
                    Json op{{"op", "clip.copy"}, {"clip_id", id.toStdString()}, {"id", newId.toStdString()},
                            {"scope", scope.toStdString()}, {"start", rationalTime(startQn)}};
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
            if (!std::isfinite(start) || start < 0.0) {
                fail(QStringLiteral("片段的新位置无效"));
                return;
            }
            const QString timebase = source.value(QStringLiteral("timebase")).toString();
            if (timebase == QStringLiteral("absolute")) {
                Json fields{{"start", rationalTime(start)},
                            {"absolute_frame_anchor", qnToFrame(start, project)}};
                if (!trackId.isEmpty()) fields["track_id"] = trackId.toStdString();
                operations.push_back({{"op", "clip.update"}, {"clip_id", id.toStdString()},
                                      {"fields", std::move(fields)}});
            } else {
                Json operation{{"op", "clip.move"}, {"clip_id", id.toStdString()},
                               {"start", rationalTime(start)}};
                if (!trackId.isEmpty()) operation["track_id"] = trackId.toStdString();
                operations.push_back(std::move(operation));
            }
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
                    take.startQuarterNotes = frameToQn(captured.timelineFrame, frozenProject);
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
                case divisi::MidiInputKind::controlChange:
                case divisi::MidiInputKind::pitchBend:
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
                    captured.sequence, captured.monotonicFrame, captured.timelineFrame, captured.loopPass};
                try {
                    if (!take.recorder->record(event)) {
                        take.recorder->markOverflow();
                        take.partial = true;
                        if (take.droppedEvents != std::numeric_limits<std::uint64_t>::max())
                            ++take.droppedEvents;
                        take.error = QStringLiteral("部分 MIDI 输入事件无法纳入 Take");
                    } else if (*kind == divisi::MidiTakeEventKind::noteOn && captured.velocity != 0) {
                        ++take.observedNoteOns;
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
    void cleanup() {
        if (session && subscription) session->unsubscribe(subscription);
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
    modulationSourceCatalog_ = createModulationSourceCatalog();
    synthModulationSourceCatalog_ = createSynthModulationSourceCatalog();
    delivery_ = new DeliveryController(this);
    waveformCache_ = std::make_shared<WaveformCache>();
    waveformPool_.setMaxThreadCount(2);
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
            worker.drainTakeCapture();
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
    waveformPool_.waitForDone();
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
    invokeWorker([kitId, branch, expectedHead, trackId, seed](Worker& worker) {
        worker.instantiateBuiltInKit(kitId, branch, expectedHead, trackId, seed);
    });
}
void StudioController::relinkAssetSource(const QString& assetId, const QString& sourcePath,
                                         const QString& expectedSha256, const QString& branch,
                                         const QString& expectedHead) {
    invokeWorker([assetId, sourcePath, expectedSha256, branch, expectedHead](Worker& worker) {
        worker.relinkAssetSource(assetId, sourcePath, expectedSha256, branch, expectedHead);
    });
}
void StudioController::replaceAsset(const QString& assetId, const QString& sourcePath,
                                    bool confirmed, const QString& branch,
                                    const QString& expectedHead) {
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
    invokeWorker([trackId](Worker& worker) { worker.startMidiTake(trackId); });
}
void StudioController::stopMidiTake() { invokeWorker([](Worker& worker) { worker.stopMidiTake(); }); }
void StudioController::acceptTake(const QString& takeId) {
    invokeWorker([takeId](Worker& worker) { worker.acceptTake(takeId); });
}
void StudioController::retryTake(const QString& takeId) {
    invokeWorker([takeId](Worker& worker) { worker.retryTake(takeId); });
}
void StudioController::discardTake(const QString& takeId) {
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
void StudioController::armMidiTake(const QString& trackId) {
    invokeWorker([trackId](Worker& worker) { worker.armMidiTrack(trackId); });
}
void StudioController::beginMidiTake() { invokeWorker([](Worker& worker) { worker.beginMidiTake(); }); }
void StudioController::endMidiTake() { invokeWorker([](Worker& worker) { worker.endMidiTake(); }); }
void StudioController::setMidiMonitorEnabled(bool enabled) {
    invokeWorker([enabled](Worker& worker) { worker.setMidiMonitorEnabled(enabled); });
}
void StudioController::setMetronomeEnabled(bool enabled) {
    invokeWorker([enabled](Worker& worker) { worker.setMetronomeEnabled(enabled); });
}
void StudioController::auditionMidiNote(const QString& trackId, int pitch, int velocity, bool pressed) {
    invokeWorker([trackId, pitch, velocity, pressed](Worker& worker) {
        worker.auditionMidiNote(trackId, pitch, velocity, pressed);
    });
}
void StudioController::keyboardMidiNote(int pitch, int velocity, bool pressed) {
    invokeWorker([pitch, velocity, pressed](Worker& worker) {
        worker.keyboardMidiNote(pitch, velocity, pressed);
    });
}
void StudioController::releaseKeyboardMidiNotes() {
    invokeWorker([](Worker& worker) { worker.releaseKeyboardMidiNotes(); });
}
void StudioController::dispatchBatch(const QJsonArray& operations, const QString& label,
                                    const QString& expectedHead, const QString& branch) {
    invokeWorker([operations, label, expectedHead, branch](Worker& worker) {
        worker.dispatchBatch(operations, label, expectedHead, branch);
    });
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
DIVISI_GETTER(modulationSourceCatalog, modulationSourceCatalog_, QJsonObject)
DIVISI_GETTER(synthModulationSourceCatalog, synthModulationSourceCatalog_, QJsonArray)
DIVISI_GETTER(canUndo, canUndo_, bool)
DIVISI_GETTER(canRedo, canRedo_, bool)
DIVISI_GETTER(history, history_, QJsonArray)
DIVISI_GETTER(branches, branches_, QJsonArray)
DIVISI_GETTER(capabilities, capabilities_, QJsonObject)
DIVISI_GETTER(midiTakes, midiTakes_, QJsonArray)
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
DIVISI_GETTER(delivery, delivery_, QObject*)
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
    const bool midiTakesChanged = midiTakes_ != state.midiTakes;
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
    midiTakes_ = std::move(state.midiTakes);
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
}

} // namespace divisi::desktop
