#include "delivery_controller.hpp"

#include "studio_controller.hpp"
#include "timeline/project_clock.hpp"

#include <divisi/delivery.hpp>
#include <divisi/journal.hpp>
#include <divisi/pack.hpp>

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonValue>
#include <QJsonDocument>
#include <QMetaObject>
#include <QRunnable>
#include <QThread>
#include <QThreadPool>
#include <cctype>
#include <map>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <limits>
#include <QHash>
#include <optional>
#include <set>
#include <string_view>
#include <stdexcept>
#include <string>
#include <utility>

namespace divisi::desktop {
namespace {

std::filesystem::path fsPath(const QString& text) {
    const QByteArray utf8 = text.toUtf8();
    return std::filesystem::path(std::string(utf8.constData(), static_cast<std::size_t>(utf8.size())));
}

QString qString(const std::string& text) {
    return QString::fromUtf8(text.data(), static_cast<qsizetype>(text.size()));
}

QThreadPool& deliveryPool() {
    static QThreadPool pool;
    static const bool configured = [&]() {
        pool.setMaxThreadCount(1);
        pool.setThreadPriority(QThread::LowPriority);
        return true;
    }();
    (void)configured;
    return pool;
}

QString normalizedRoot(const QString& path) {
    if (path.trimmed().isEmpty()) return {};
    return QDir::cleanPath(QFileInfo(path).absoluteFilePath());
}

std::uint64_t parseFrame(const QJsonValue& value, const char* name) {
    const QString text = value.isString() ? value.toString() : value.toVariant().toString();
    bool ok = false;
    const qulonglong parsed = text.toULongLong(&ok);
    if (!ok) throw std::invalid_argument(std::string(name) + " must be a non-negative integer frame count");
    return static_cast<std::uint64_t>(parsed);
}

std::string utf8(const QString& text) {
    const QByteArray bytes = text.toUtf8();
    return std::string(bytes.constData(), static_cast<std::size_t>(bytes.size()));
}

QString frameString(std::uint64_t value) {
    return QString::number(static_cast<qulonglong>(value));
}

std::optional<divisi::MusicalTime> musicalTime(const QJsonValue& value) {
    constexpr double maxExactInteger = 9007199254740991.0;
    if (value.isDouble()) {
        const double qn = value.toDouble();
        constexpr std::int64_t precision = 1'000'000'000;
        const long double scaled = static_cast<long double>(qn) * precision;
        if (!std::isfinite(qn) || std::abs(scaled) > maxExactInteger) return std::nullopt;
        return divisi::MusicalTime(static_cast<std::int64_t>(std::round(scaled)), precision);
    }
    const QJsonObject object = value.toObject();
    const double numerator = object.value(QStringLiteral("numerator")).toDouble(
        std::numeric_limits<double>::quiet_NaN());
    const double denominator = object.value(QStringLiteral("denominator")).toDouble(1.0);
    if (!std::isfinite(numerator) || !std::isfinite(denominator) ||
        std::floor(numerator) != numerator || std::floor(denominator) != denominator ||
        std::abs(numerator) > maxExactInteger || denominator <= 0.0 ||
        denominator > maxExactInteger) return std::nullopt;
    return divisi::MusicalTime(static_cast<std::int64_t>(numerator),
                               static_cast<std::int64_t>(denominator));
}

QString barLabel(const divisi::TimelineClock::BarPosition& position) {
    return QStringLiteral("%1.%2").arg(static_cast<qulonglong>(position.bar))
        .arg(static_cast<unsigned int>(position.beat));
}

QJsonObject artifactJson(const ExportArtifact& artifact) {
    return {
        {QStringLiteral("kind"), static_cast<int>(artifact.kind)},
        {QStringLiteral("fileName"), qString(artifact.fileName)},
        {QStringLiteral("trackId"), qString(artifact.trackId)},
        {QStringLiteral("trackName"), qString(artifact.trackName)},
        {QStringLiteral("startFrame"), frameString(artifact.startFrame)},
        {QStringLiteral("frames"), frameString(artifact.frames)},
        {QStringLiteral("sampleRate"), static_cast<int>(artifact.sampleRate)},
        {QStringLiteral("rms"), artifact.rms},
        {QStringLiteral("peak"), artifact.peak},
        {QStringLiteral("additiveToMix"), artifact.additiveToMix},
        {QStringLiteral("additiveNote"), qString(artifact.additiveNote)},
    };
}

QString artifactKindName(ExportArtifactKind kind) {
    switch (kind) {
    case ExportArtifactKind::stereoMix: return QStringLiteral("Stereo master mix");
    case ExportArtifactKind::dryStem: return QStringLiteral("Dry stem");
    case ExportArtifactKind::wetStem: return QStringLiteral("Wet stem");
    case ExportArtifactKind::bus: return QStringLiteral("Bus");
    case ExportArtifactKind::effectReturn: return QStringLiteral("FX return");
    case ExportArtifactKind::midi: return QStringLiteral("MIDI");
    }
    return QStringLiteral("Artifact");
}

QJsonObject manifestJson(const ExportResult& exportResult) {
    const ExportManifest& manifest = exportResult.manifest;
    QJsonArray artifacts;
    for (const ExportArtifact& artifact : manifest.artifacts) artifacts.append(artifactJson(artifact));
    QJsonArray devices;
    for (const ExportDeviceTrace& device : manifest.devices) {
        devices.append(QJsonObject{
            {QStringLiteral("id"), qString(device.id)},
            {QStringLiteral("kind"), qString(device.kind)},
            {QStringLiteral("algorithmVersion"), static_cast<int>(device.algorithmVersion)},
            {QStringLiteral("seed"), frameString(device.seed)},
        });
    }
    QJsonArray assets;
    for (const ExportAssetTrace& asset : manifest.assets) {
        assets.append(QJsonObject{
            {QStringLiteral("id"), qString(asset.id)},
            {QStringLiteral("contentHash"), qString(asset.contentHash)},
            {QStringLiteral("mediaType"), qString(asset.mediaType)},
            {QStringLiteral("sampleRate"), static_cast<int>(asset.sampleRate)},
            {QStringLiteral("channels"), static_cast<int>(asset.channels)},
            {QStringLiteral("frames"), frameString(asset.frames)},
        });
    }
    QJsonArray reasons;
    for (const std::string& reason : manifest.nonAdditiveReasons) reasons.append(qString(reason));
    const QString tailMode = manifest.tail.mode == ExportTailMode::none ? QStringLiteral("none")
        : manifest.tail.mode == ExportTailMode::fixedFrames ? QStringLiteral("fixed")
        : QStringLiteral("threshold");
    const QJsonObject tail{
        {QStringLiteral("mode"), tailMode},
        {QStringLiteral("frames"), frameString(manifest.tail.frames)},
        {QStringLiteral("thresholdDb"), manifest.tail.thresholdDb},
        {QStringLiteral("quietFrames"), frameString(manifest.tail.quietFrames)},
        {QStringLiteral("maxFrames"), frameString(manifest.tail.maxFrames)},
    };
    return {
        {QStringLiteral("formatVersion"), static_cast<int>(manifest.formatVersion)},
        {QStringLiteral("deliveryAlgorithmVersion"), static_cast<int>(manifest.deliveryAlgorithmVersion)},
        {QStringLiteral("projectId"), qString(manifest.projectId)},
        {QStringLiteral("revisionId"), qString(manifest.revisionId)},
        {QStringLiteral("projectSchemaVersion"), static_cast<int>(manifest.projectSchemaVersion)},
        {QStringLiteral("renderSeed"), frameString(manifest.renderSeed)},
        {QStringLiteral("startFrame"), frameString(manifest.startFrame)},
        {QStringLiteral("endFrame"), frameString(manifest.endFrame)},
        {QStringLiteral("tailFrames"), frameString(manifest.tailFrames)},
        {QStringLiteral("tailLimitReached"), manifest.tailLimitReached},
        {QStringLiteral("tailRms"), manifest.tailStats.rms},
        {QStringLiteral("tailPeak"), manifest.tailStats.peak},
        {QStringLiteral("sampleRate"), static_cast<int>(manifest.sampleRate)},
        {QStringLiteral("midiPpqn"), static_cast<int>(manifest.midiPpqn)},
        {QStringLiteral("wavEncoding"), QString::fromStdString(manifest.wavEncoding)},
        {QStringLiteral("tail"), tail},
        {QStringLiteral("stemsReconstructMix"), manifest.stemsReconstructMix},
        {QStringLiteral("reconstructionNote"), qString(manifest.reconstructionNote)},
        {QStringLiteral("nonAdditiveReasons"), reasons},
        {QStringLiteral("referenceTracksIncluded"), manifest.referenceTracksIncluded},
        {QStringLiteral("artifacts"), artifacts},
        {QStringLiteral("devices"), devices},
        {QStringLiteral("assets"), assets},
    };
}

QString phaseName(ExportProgress::Phase phase) {
    switch (phase) {
    case ExportProgress::Phase::loadingAssets: return QStringLiteral("校验并加载素材");
    case ExportProgress::Phase::rendering: return QStringLiteral("渲染固定修订");
    case ExportProgress::Phase::finalizing: return QStringLiteral("正在写入产物与清单");
    case ExportProgress::Phase::publishing: return QStringLiteral("发布新输出目录");
    }
    return QStringLiteral("处理中");
}

QString deliveryErrorName(DeliveryError::Code code) {
    switch (code) {
    case DeliveryError::Code::invalidArgument: return QStringLiteral("参数错误");
    case DeliveryError::Code::invalidProjectRoot: return QStringLiteral("工程目录无效");
    case DeliveryError::Code::graphError: return QStringLiteral("音频图错误");
    case DeliveryError::Code::mediaError: return QStringLiteral("素材读取错误");
    case DeliveryError::Code::midiError: return QStringLiteral("MIDI 写入错误");
    case DeliveryError::Code::alreadyExists: return QStringLiteral("目标已存在");
    case DeliveryError::Code::cancelled: return QStringLiteral("已取消");
    case DeliveryError::Code::ioError: return QStringLiteral("磁盘写入错误");
    }
    return QStringLiteral("未知错误");
}

QString packErrorText(const std::exception& exception) {
    return QStringLiteral("Journal 打包错误：%1").arg(QString::fromUtf8(exception.what()));
}


bool validHash(std::string_view hash) {
    return hash.size() == 64 && std::all_of(hash.begin(), hash.end(), [](unsigned char ch) {
        return std::isxdigit(ch) != 0;
    });
}

std::string canonicalHash(std::string hash) {
    for (char& ch : hash) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return hash;
}

struct RevisionInventory {
    std::vector<PinnedBranch> pinnedBranches;
    std::vector<std::string> includedRevisions;
};

RevisionInventory inventoryRevisions(SnapshotReader& reader,
                                      const std::string& revision,
                                      const QString& scope,
                                      const std::stop_token& stopToken) {
    const FrozenRepositoryIndex index = reader.freezeIndex();
    std::map<std::string, const RevisionInfo*, std::less<>> revisionById;
    for (const RevisionInfo& info : index.revisions) revisionById.emplace(info.id, &info);
    const auto selected = revisionById.find(revision);
    if (selected == revisionById.end())
        throw std::runtime_error("pinned revision is outside the frozen Journal index");

    std::vector<std::string> roots;
    RevisionInventory result;
    if (scope == QStringLiteral("snapshot") || scope == QStringLiteral("history")) {
        roots.push_back(revision);
    } else if (scope == QStringLiteral("all")) {
        for (const BranchInfo& branch : index.branches) {
            result.pinnedBranches.push_back(PinnedBranch{branch.name, branch.headRevision});
            roots.push_back(branch.headRevision);
        }
        if (roots.empty()) throw std::runtime_error("Journal has no branch heads to package");
    } else {
        throw std::invalid_argument("unknown package scope");
    }
    if (scope == QStringLiteral("snapshot")) {
        result.includedRevisions = std::move(roots);
        return result;
    }

    std::sort(roots.begin(), roots.end());
    roots.erase(std::unique(roots.begin(), roots.end()), roots.end());
    std::vector<std::string> pending = std::move(roots);
    std::set<std::string, std::less<>> visited;
    while (!pending.empty()) {
        if (stopToken.stop_requested()) throw std::runtime_error("asset inventory was invalidated");
        std::string id = std::move(pending.back());
        pending.pop_back();
        if (!visited.insert(id).second) continue;
        if (visited.size() > 1'000'000) throw std::runtime_error("asset inventory revision limit exceeded");
        const auto found = revisionById.find(id);
        if (found == revisionById.end())
            throw std::runtime_error("history closure references a revision outside the frozen Journal index");
        const RevisionInfo& info = *found->second;
        for (const std::string& parent : info.parents) pending.push_back(parent);
        if (info.historyAction != "edit" && !info.historyTarget.empty()) pending.push_back(info.historyTarget);
    }
    result.includedRevisions.assign(visited.begin(), visited.end());
    return result;
}

QString extensionText(const JsonExtensions& extensions, std::string_view key) {
    const auto found = extensions.rawValues.find(key);
    if (found == extensions.rawValues.end()) return {};
    const QByteArray wrapped = QByteArrayLiteral("[") +
        QByteArray::fromStdString(found->second) + QByteArrayLiteral("]");
    const QJsonDocument document = QJsonDocument::fromJson(wrapped);
    if (!document.isArray() || document.array().size() != 1) return {};
    return document.array().first().toString().trimmed();
}

QString extensionLabel(const JsonExtensions& extensions) {
    for (const std::string_view key : {"name", "label", "title"}) {
        const QString value = extensionText(extensions, key);
        const qsizetype separator = std::max(value.lastIndexOf(QLatin1Char('/')),
                                             value.lastIndexOf(QLatin1Char('\\')));
        const QString label = separator >= 0 ? value.mid(separator + 1).trimmed() : value;
        if (!label.isEmpty()) return label;
    }
    return {};
}

QString shortEntityId(const std::string& id) {
    const QString value = qString(id);
    return value.size() > 16 ? value.left(16) : value;
}

QString trackKindLabel(TrackKind kind) {
    switch (kind) {
    case TrackKind::instrument: return QStringLiteral("乐器轨");
    case TrackKind::audio: return QStringLiteral("音频轨");
    case TrackKind::bus: return QStringLiteral("总线");
    case TrackKind::master: return QStringLiteral("母带轨");
    case TrackKind::reference: return QStringLiteral("参考轨");
    }
    return QStringLiteral("轨道");
}

QString deviceLabel(const Device& device) {
    QString label = extensionLabel(device.extensions);
    if (label.isEmpty()) {
        if (device.kind == "synth") label = QStringLiteral("合成器");
        else if (device.kind == "sampler") label = QStringLiteral("采样器");
        else if (device.kind == "drums") label = QStringLiteral("鼓机");
        else label = qString(device.kind);
    }
    return label + QStringLiteral(" · ") + shortEntityId(device.id);
}

QString midiKeyLabel(std::uint8_t key) {
    static const QStringList notes{
        QStringLiteral("C"), QStringLiteral("C♯"), QStringLiteral("D"),
        QStringLiteral("D♯"), QStringLiteral("E"), QStringLiteral("F"),
        QStringLiteral("F♯"), QStringLiteral("G"), QStringLiteral("G♯"),
        QStringLiteral("A"), QStringLiteral("A♯"), QStringLiteral("B"),
    };
    return QStringLiteral("MIDI %1 (%2)")
        .arg(notes.at(key % 12))
        .arg(static_cast<unsigned int>(key));
}

void appendUnique(QStringList& values, const QString& value) {
    if (!value.isEmpty() && !values.contains(value)) values.append(value);
}

std::map<std::string, QStringList, std::less<>> assetBindingNames(const Project& project) {
    std::map<std::string, QStringList, std::less<>> namesByAsset;
    std::map<std::string, QString, std::less<>> trackLabels;
    std::map<std::string, QStringList, std::less<>> tracksByDevice;
    for (const Track& track : project.tracks) {
        QString name = qString(track.name).trimmed();
        if (name.isEmpty()) name = QStringLiteral("未命名轨道 · ") + shortEntityId(track.id);
        const QString label = trackKindLabel(track.kind) + QStringLiteral(" · ") + name;
        trackLabels.emplace(track.id, label);
        for (const std::string& deviceId : track.deviceIds)
            appendUnique(tracksByDevice[deviceId], label);
    }

    for (const Clip& clip : project.clips) {
        if (clip.assetId.empty()) continue;
        QString label = extensionLabel(clip.extensions);
        if (label.isEmpty()) label = QStringLiteral("音频片段 · ") + shortEntityId(clip.id);
        const auto track = trackLabels.find(clip.trackId);
        const QString owner = track == trackLabels.end()
            ? QStringLiteral("轨道 · ") + shortEntityId(clip.trackId)
            : track->second;
        appendUnique(namesByAsset[clip.assetId], owner + QStringLiteral(" · ") + label);
    }

    for (const Device& device : project.devices) {
        const QString deviceName = deviceLabel(device);
        QStringList owners = tracksByDevice[device.id];
        if (owners.isEmpty()) owners.append(QStringLiteral("设备 · ") + deviceName);
        std::set<std::string, std::less<>> padAssetIds;
        for (const SamplePad& pad : device.pads) {
            if (pad.assetId.empty()) continue;
            padAssetIds.insert(pad.assetId);
            QString padName = extensionLabel(pad.extensions);
            if (padName.isEmpty()) padName = QStringLiteral("采样垫");
            const QString binding = padName + QStringLiteral(" · ") + midiKeyLabel(pad.key);
            for (const QString& owner : owners)
                appendUnique(namesByAsset[pad.assetId],
                             owner + QStringLiteral(" · ") + deviceName + QStringLiteral(" · ") + binding);
        }
        for (std::size_t index = 0; index < device.assetIds.size(); ++index) {
            const std::string& assetId = device.assetIds[index];
            if (padAssetIds.contains(assetId) && device.kind != "synth") continue;
            const QString slot = device.kind == "synth"
                ? QStringLiteral("波表槽 %1").arg(index + 1)
                : QStringLiteral("设备素材 %1").arg(index + 1);
            for (const QString& owner : owners)
                appendUnique(namesByAsset[assetId],
                             owner + QStringLiteral(" · ") + deviceName + QStringLiteral(" · ") + slot);
        }
    }
    return namesByAsset;
}

QJsonArray inventoryAssets(SnapshotReader& reader, const std::vector<std::string>& revisions,
                           const std::stop_token& stopToken) {
    std::map<std::string, QJsonObject, std::less<>> groups;
    for (const std::string& revision : revisions) {
        if (stopToken.stop_requested()) throw std::runtime_error("asset inventory was invalidated");
        const Project project = reader.loadRevision(revision);
        const auto bindingsByAsset = assetBindingNames(project);
        for (const Asset& asset : project.assets) {
            std::string hash = canonicalHash(asset.contentHash);
            const bool trustedHash = validHash(hash);
            const std::string key = trustedHash ? "hash:" + hash : "asset:" + asset.id;
            auto [position, inserted] = groups.try_emplace(key);
            QJsonObject& choice = position->second;
            if (inserted) {
                choice.insert(QStringLiteral("hash"), trustedHash ? qString(hash) : qString(asset.contentHash));
                choice.insert(QStringLiteral("validHash"), trustedHash);
                choice.insert(QStringLiteral("reason"), trustedHash
                    ? QStringLiteral("具有 SHA-256 地址；字节是否纳入由打包模式和你的选择决定。")
                    : QStringLiteral("没有有效 SHA-256；Journal 不跟随外部路径，只保留此引用。"));
                choice.insert(QStringLiteral("referenceCount"), 0);
            }
            const QString assetId = qString(asset.id);
            QStringList bindingNames;
            if (const auto found = bindingsByAsset.find(asset.id); found != bindingsByAsset.end())
                bindingNames = found->second;
            if (bindingNames.isEmpty()) {
                QString name = extensionLabel(asset.extensions);
                if (name.isEmpty()) name = QStringLiteral("未绑定素材");
                bindingNames.append(name + QStringLiteral(" · ") + assetId);
            }
            QJsonArray ids = choice.value(QStringLiteral("assetIds")).toArray();
            QJsonArray names = choice.value(QStringLiteral("names")).toArray();
            QJsonArray mediaTypes = choice.value(QStringLiteral("mediaTypes")).toArray();
            if (!ids.contains(assetId)) ids.append(assetId);
            for (const QString& name : bindingNames)
                if (!names.contains(name)) names.append(name);
            const QString mediaType = qString(asset.mediaType);
            if (!mediaTypes.contains(mediaType)) mediaTypes.append(mediaType);
            choice.insert(QStringLiteral("assetIds"), ids);
            choice.insert(QStringLiteral("names"), names);
            choice.insert(QStringLiteral("mediaTypes"), mediaTypes);
            choice.insert(QStringLiteral("referenceCount"),
                          choice.value(QStringLiteral("referenceCount")).toInt() + 1);
        }
    }
    QJsonArray assets;
    for (const auto& [unusedKey, choice] : groups) {
        (void)unusedKey;
        QStringList displayNames;
        for (const QJsonValue name : choice.value(QStringLiteral("names")).toArray())
            displayNames.append(name.toString());
        std::sort(displayNames.begin(), displayNames.end());
        QStringList summary = displayNames.mid(0, 3);
        if (displayNames.size() > summary.size())
            summary.append(QStringLiteral("另有 %1 处历史绑定").arg(displayNames.size() - summary.size()));
        QJsonObject summarized = choice;
        summarized.insert(QStringLiteral("name"), summary.join(QStringLiteral(" · ")));
        assets.append(summarized);
    }
    return assets;
}
} // namespace

struct DeliveryController::Pin {
    QString root;
    QString branch;
    QString revision;
    bool valid{};
};

struct DeliveryController::SharedState {
    QPointer<DeliveryController> target;
    std::atomic_bool running{false};
    std::stop_source stopSource;
    quint64 generation{};
    QString root;
};

DeliveryController::DeliveryController(StudioController* studio)
    : QObject(studio), studio_(studio), shared_(std::make_shared<SharedState>()) {
    shared_->target = this;
    if (studio) {
        connect(studio, &StudioController::projectPathChanged,
                this, &DeliveryController::projectRootChanged);
        connect(studio, &StudioController::projectEpochChanged,
                this, &DeliveryController::projectRootChanged);
        connect(studio, &StudioController::revisionChanged,
                this, &DeliveryController::projectRevisionChanged);
    }
    statusText_ = QStringLiteral("交付就绪；所有操作固定在已提交修订上。");
}

DeliveryController::~DeliveryController() {
    if (shared_) {
        shared_->stopSource.request_stop();
        shared_->target.clear();
    }
}

DeliveryController::Pin DeliveryController::pinCurrentProject() const {
    Pin pin;
    if (!studio_) return pin;
    pin.root = normalizedRoot(studio_->projectPath());
    pin.branch = studio_->branchName();
    pin.revision = studio_->revisionId();
    pin.valid = !pin.root.isEmpty() && !pin.branch.isEmpty() && !pin.revision.isEmpty() && !studio_->loading();
    return pin;
}
void DeliveryController::completeExternalSourceReadiness(
    quint64 requestId, const Pin& pin, QJsonObject result) {
    if (requestId != externalReadinessRequestId_ || !studio_ ||
        normalizedRoot(studio_->projectPath()) != pin.root ||
        studio_->branchName() != pin.branch || studio_->revisionId() != pin.revision)
        return;
    externalSourceReadiness_ = std::move(result);
    emit changed();
}

void DeliveryController::inspectExternalFrozenSources(
    const QString& exclusiveEndFrame, int sampleRate,
    bool forceOriginalSources, bool force) {
    const Pin pin = pinCurrentProject();
    if (!pin.valid) {
        ++externalReadinessRequestId_;
        externalSourceReadiness_ = {
            {QStringLiteral("available"), false},
            {QStringLiteral("pending"), false},
            {QStringLiteral("ready"), false},
            {QStringLiteral("has_unresolved_external_devices"), false},
            {QStringLiteral("reason"), QStringLiteral("请先打开并提交工程。")},
        };
        emit changed();
        return;
    }
    const QString requestKey = QStringList{
        pin.root, pin.branch, pin.revision, QString::number(sampleRate),
        exclusiveEndFrame, forceOriginalSources ? QStringLiteral("original") : QStringLiteral("frozen")}.join(QLatin1Char('\n'));
    if (!force && externalSourceReadiness_.value(QStringLiteral("request_key")).toString() == requestKey &&
        (externalSourceReadiness_.value(QStringLiteral("pending")).toBool() ||
         externalSourceReadiness_.value(QStringLiteral("available")).toBool()))
        return;

    ++externalReadinessRequestId_;
    const quint64 requestId = externalReadinessRequestId_;
    std::optional<std::uint64_t> exclusiveEnd;
    try {
        if (!exclusiveEndFrame.isEmpty())
            exclusiveEnd = parseFrame(QJsonValue(exclusiveEndFrame), "exclusiveEndFrame");
    } catch (const std::exception& exception) {
        externalSourceReadiness_ = {
            {QStringLiteral("available"), true},
            {QStringLiteral("pending"), false},
            {QStringLiteral("ready"), false},
            {QStringLiteral("request_key"), requestKey},
            {QStringLiteral("revision_id"), pin.revision},
            {QStringLiteral("reason"), QStringLiteral("帧区间无效：%1").arg(QString::fromUtf8(exception.what()))},
        };
        emit changed();
        return;
    }
    externalSourceReadiness_ = {
        {QStringLiteral("available"), true},
        {QStringLiteral("pending"), true},
        {QStringLiteral("ready"), false},
        {QStringLiteral("has_unresolved_external_devices"), false},
        {QStringLiteral("affected_device_ids"), QJsonArray{}},
        {QStringLiteral("affected_track_ids"), QJsonArray{}},
        {QStringLiteral("request_key"), requestKey},
        {QStringLiteral("project_root"), pin.root},
        {QStringLiteral("branch"), pin.branch},
        {QStringLiteral("revision_id"), pin.revision},
        {QStringLiteral("sample_rate"), sampleRate},
        {QStringLiteral("force_original_sources"), forceOriginalSources},
        {QStringLiteral("exclusive_end_frame"), exclusiveEndFrame},
        {QStringLiteral("reason"), QStringLiteral("正在校验冻结音频与离线图…")},
    };
    emit changed();

    const std::weak_ptr<SharedState> weakState(shared_);
    const QString root = pin.root;
    deliveryPool().start(QRunnable::create(
        [weakState, requestId, pin, root, requestKey, sampleRate, exclusiveEnd, exclusiveEndFrame,
         forceOriginalSources]() mutable {
            QJsonObject result{
                {QStringLiteral("available"), true},
                {QStringLiteral("pending"), false},
                {QStringLiteral("ready"), false},
                {QStringLiteral("has_unresolved_external_devices"), false},
                {QStringLiteral("affected_device_ids"), QJsonArray{}},
                {QStringLiteral("affected_track_ids"), QJsonArray{}},
                {QStringLiteral("request_key"), requestKey},
                {QStringLiteral("project_root"), root},
                {QStringLiteral("branch"), pin.branch},
                {QStringLiteral("revision_id"), pin.revision},
                {QStringLiteral("sample_rate"), sampleRate},
                {QStringLiteral("force_original_sources"), forceOriginalSources},
                {QStringLiteral("exclusive_end_frame"), exclusiveEndFrame},
                {QStringLiteral("reason"), QString{}},
            };
            try {
                SnapshotReader reader = SnapshotReader::open(fsPath(root));
                if (!reader.isOpen())
                    throw std::runtime_error("read-only Journal snapshot could not be opened");
                const Project project = reader.loadRevision(utf8(pin.revision));
                if (project.revisionId != utf8(pin.revision))
                    throw std::runtime_error("Journal returned a different revision than the pinned Studio revision");
                const ExportExternalSourceReadiness readiness =
                    inspect_external_frozen_source_readiness(
                        project, fsPath(root), static_cast<std::uint32_t>(sampleRate),
                        0xD1A1515EEDULL, exclusiveEnd, forceOriginalSources);
                QJsonArray devices;
                for (const std::string& id : readiness.affectedDeviceIds)
                    devices.append(qString(id));
                QJsonArray tracks;
                for (const std::string& id : readiness.affectedTrackIds)
                    tracks.append(qString(id));
                result.insert(QStringLiteral("ready"), readiness.ready);
                result.insert(QStringLiteral("has_unresolved_external_devices"),
                              readiness.hasUnresolvedExternalDevices);
                result.insert(QStringLiteral("affected_device_ids"), devices);
                result.insert(QStringLiteral("affected_track_ids"), tracks);
                result.insert(QStringLiteral("reason"), qString(readiness.reason));
            } catch (const std::exception& exception) {
                result.insert(QStringLiteral("reason"),
                              QStringLiteral("冻结音频预检失败：%1").arg(QString::fromUtf8(exception.what())));
            } catch (...) {
                result.insert(QStringLiteral("reason"), QStringLiteral("冻结音频预检失败。"));
            }
            QCoreApplication* application = QCoreApplication::instance();
            if (!application) return;
            QMetaObject::invokeMethod(application, [weakState, requestId, pin, result = std::move(result)]() mutable {
                const auto state = weakState.lock();
                if (!state) return;
                DeliveryController* target = state->target.data();
                if (target)
                    target->completeExternalSourceReadiness(requestId, pin, std::move(result));
            }, Qt::QueuedConnection);
        }));
}

void DeliveryController::inspectPluginState(const QString& requestedHash) {
    const QString hash = requestedHash.trimmed().toLower();
    if (hash.isEmpty()) return;
    if (!validHash(hash.toStdString())) {
        pluginStateStatuses_.insert(hash, QStringLiteral("corrupt"));
        emit changed();
        return;
    }
    const QJsonValue existing = pluginStateStatuses_.value(hash);
    if (existing.toString() == QStringLiteral("checking") ||
        existing.toString() == QStringLiteral("available") ||
        existing.toString() == QStringLiteral("missing") ||
        existing.toString() == QStringLiteral("corrupt"))
        return;
    const Pin pin = pinCurrentProject();
    if (!pin.valid) return;
    pluginStateStatuses_.insert(hash, QStringLiteral("checking"));
    emit changed();

    const std::weak_ptr<SharedState> weakState(shared_);
    const QString root = pin.root;
    deliveryPool().start(QRunnable::create([weakState, root, hash] {
        QString status = QStringLiteral("corrupt");
        try {
            SnapshotReader reader = SnapshotReader::open(fsPath(root));
            if (!reader.isOpen())
                throw std::runtime_error("read-only Journal snapshot could not be opened");
            const PluginStateRead value = reader.readPluginState(hash.toStdString());
            switch (value.status) {
            case PluginStateStatus::available: status = QStringLiteral("available"); break;
            case PluginStateStatus::missing: status = QStringLiteral("missing"); break;
            case PluginStateStatus::corrupt: status = QStringLiteral("corrupt"); break;
            }
        } catch (...) {
            status = QStringLiteral("corrupt");
        }
        QCoreApplication* application = QCoreApplication::instance();
        if (!application) return;
        QMetaObject::invokeMethod(application, [weakState, root, hash, status] {
            const auto state = weakState.lock();
            if (!state) return;
            DeliveryController* target = state->target.data();
            if (!target || !target->studio_ ||
                normalizedRoot(target->studio_->projectPath()) != root)
                return;
            target->pluginStateStatuses_.insert(hash, status);
            emit target->changed();
        }, Qt::QueuedConnection);
    }));
}

bool DeliveryController::beginJob(const Pin& pin, bool canCancel, quint64& generation) {
    if (!pin.valid) {
        errorText_ = QStringLiteral("请先打开并提交工程，再开始交付。");
        statusText_ = QStringLiteral("没有可用的固定修订。");
        emit changed();
        return false;
    }
    if (shared_->running.exchange(true, std::memory_order_acq_rel)) {
        errorText_ = QStringLiteral("上一项后台交付仍在结束；请稍候再启动。");
        emit changed();
        return false;
    }
    generation = ++shared_->generation;
    shared_->root = pin.root;
    shared_->stopSource = std::stop_source{};
    busy_ = true;
    cancellable_ = canCancel;
    progress_ = 0.0;
    pinnedRevision_ = pin.revision;
    errorText_.clear();
    result_ = {};
    statusText_ = canCancel
        ? QStringLiteral("固定修订 %1 · 分支 %2 · 可取消离线渲染").arg(pin.revision, pin.branch)
        : QStringLiteral("固定修订 %1 · 分支 %2 · Journal 操作在后台运行且不可中断")
              .arg(pin.revision, pin.branch);
    emit changed();
    return true;
}

bool DeliveryController::accepts(quint64 generation, const QString& root) const {
    return studio_ && shared_ && shared_->generation == generation && shared_->root == root &&
           normalizedRoot(studio_->projectPath()) == root;
}

void DeliveryController::enqueue(const std::weak_ptr<SharedState>& weakState,
                                 quint64 generation, const QString& root,
                                 std::function<void(DeliveryController*)> callback) {
    QCoreApplication* application = QCoreApplication::instance();
    if (!application) return;
    QMetaObject::invokeMethod(application,
        [weakState, generation, root, callback = std::move(callback)]() mutable {
            const auto state = weakState.lock();
            if (!state) return;
            DeliveryController* target = state->target.data();
            if (!target || !target->accepts(generation, root)) return;
            callback(target);
        }, Qt::QueuedConnection);
}

void DeliveryController::finishJob(quint64 generation, const QString& root,
                                   QString status, QString error, QJsonObject result) {
    if (!accepts(generation, root)) return;
    busy_ = false;
    cancellable_ = false;
    progress_ = error.isEmpty() ? 1.0 : progress_;
    statusText_ = std::move(status);
    errorText_ = std::move(error);
    result_ = std::move(result);
    if (result_.value(QStringLiteral("staleInventory")).toBool()) {
        packAssets_ = {};
        packAssetsBranches_ = {};
        packAssetsScope_.clear();
        packAssetsRevision_.clear();
        packAssetsError_ = QStringLiteral("已审阅分支已变更或删除；旧清单与确认已作废，请重新扫描。");
    }
    emit changed();
}

void DeliveryController::finishPackPreview(quint64 generation, const QString& root,
                                           const QString& revision, const QString& scope,
                                           QJsonArray branches, QJsonArray assets, QString error) {
    if (!accepts(generation, root)) return;
    busy_ = false;
    cancellable_ = false;
    packAssetsBusy_ = false;
    progress_ = error.isEmpty() ? 1.0 : 0.0;
    if (studio_ && studio_->revisionId() != revision) {
        packAssetsBranches_ = {};
        packAssets_ = QJsonArray{};
        packAssetsScope_.clear();
        packAssetsRevision_.clear();
        packAssetsError_ = QStringLiteral("扫描期间工程修订发生变化；清单已丢弃，请重新扫描。");
        errorText_ = packAssetsError_;
        statusText_ = packAssetsError_;
    } else {
        packAssetsBranches_ = std::move(branches);
        packAssets_ = std::move(assets);
        packAssetsScope_ = scope;
        packAssetsRevision_ = revision;
        packAssetsError_ = std::move(error);
        errorText_ = packAssetsError_;
        statusText_ = packAssetsError_.isEmpty()
            ? QStringLiteral("已扫描 %1 个素材地址，基于固定修订 %2。").arg(packAssets_.size()).arg(revision)
            : QStringLiteral("素材清单扫描失败。");
    }
    emit changed();
}

void DeliveryController::updateProgress(quint64 generation, const QString& root,
                                        double progress, QString status) {
    if (!accepts(generation, root)) return;
    progress_ = std::clamp(progress, 0.0, 1.0);
    statusText_ = std::move(status);
    emit changed();
}

void DeliveryController::projectRootChanged() {
    if (busy_) shared_->stopSource.request_stop();
    ++shared_->generation;
    ++externalReadinessRequestId_;
    externalSourceReadiness_ = {};
    pluginStateStatuses_ = {};
    busy_ = false;
    cancellable_ = false;
    packAssetsBusy_ = false;
    progress_ = 0.0;
    errorText_.clear();
    packAssetsError_.clear();
    packAssetsScope_.clear();
    packAssetsRevision_.clear();
    packAssets_ = {};
    packAssetsBranches_ = {};
    pinnedRevision_.clear();
    result_ = {};
    statusText_ = QStringLiteral("工程已切换；旧任务反馈已清除。渲染已请求停止，Journal 后台工作不支持中断。");
    emit changed();
}
void DeliveryController::projectRevisionChanged() {
    if (!studio_) return;
    const bool hadReadiness = !externalSourceReadiness_.isEmpty();
    ++externalReadinessRequestId_;
    externalSourceReadiness_ = {};
    if (packAssetsRevision_.isEmpty() || studio_->revisionId() == packAssetsRevision_) {
        if (hadReadiness) emit changed();
        return;
    }

    if (packAssetsBusy_) {
        shared_->stopSource.request_stop();
        packAssetsError_ = QStringLiteral("工程修订已变化；正在停止旧素材清单扫描。");
        statusText_ = packAssetsError_;
        emit changed();
        return;
    }
    packAssets_ = QJsonArray{};
    packAssetsBranches_ = QJsonArray{};
    packAssetsRevision_.clear();
    packAssetsScope_.clear();
    packAssetsError_ = QStringLiteral("工程修订已变化；素材清单已作废，请重新扫描当前修订。");
    statusText_ = packAssetsError_;
    emit changed();
}

void DeliveryController::previewPackAssets(const QString& scope) {
    if (scope != QStringLiteral("snapshot") && scope != QStringLiteral("history") &&
        scope != QStringLiteral("all")) {
        packAssetsError_ = QStringLiteral("未知打包范围；请选择当前修订、当前历史或固定分支历史。");
        emit changed();
        return;
    }
    const Pin pin = pinCurrentProject();
    quint64 generation = 0;
    if (!beginJob(pin, false, generation)) {
        packAssetsError_ = errorText_;
        emit changed();
        return;
    }
    packAssetsBusy_ = true;
    packAssetsError_.clear();
    packAssetsScope_ = scope;
    packAssetsRevision_ = pin.revision;
    packAssets_ = QJsonArray{};
    packAssetsBranches_ = QJsonArray{};
    statusText_ = QStringLiteral("正在后台扫描所选范围的素材引用…");
    emit changed();

    const QString root = pin.root;
    const std::weak_ptr<SharedState> weakState(shared_);
    const std::stop_token stopToken = shared_->stopSource.get_token();
    deliveryPool().start(QRunnable::create(
        [weakState, generation, pin, root, scope, stopToken]() mutable {
            QJsonArray assets;
            QJsonArray branches;
            QString error;
            try {
                SnapshotReader reader = SnapshotReader::open(fsPath(pin.root));
                if (!reader.isOpen()) throw std::runtime_error("read-only Journal snapshot could not be opened");
                const RevisionInventory revisionInventory = inventoryRevisions(reader, utf8(pin.revision), scope, stopToken);
                for (const PinnedBranch& branch : revisionInventory.pinnedBranches) {
                    branches.append(QJsonObject{
                        {QStringLiteral("name"), qString(branch.name)},
                        {QStringLiteral("headRevision"), qString(branch.headRevision)},
                    });
                }
                assets = inventoryAssets(reader, revisionInventory.includedRevisions, stopToken);
            } catch (const std::exception& exception) {
                error = QStringLiteral("素材清单扫描失败：%1").arg(QString::fromUtf8(exception.what()));
            } catch (...) {
                error = QStringLiteral("素材清单扫描失败：未知 Journal 错误。");
            }
            if (const auto state = weakState.lock()) state->running.store(false, std::memory_order_release);
            enqueue(weakState, generation, root,
                [generation, root, revision = pin.revision, scope,
                 branches = std::move(branches), assets = std::move(assets),
                 error = std::move(error)](DeliveryController* self) mutable {
                    self->finishPackPreview(generation, root, revision, scope,
                                            std::move(branches), std::move(assets), std::move(error));
                });
        }));
}

void DeliveryController::cancel() {
    if (!busy_ || !cancellable_) return;
    shared_->stopSource.request_stop();
    statusText_ = QStringLiteral("已请求取消；等待渲染器安全停止…");
    emit changed();
}

void DeliveryController::startExport(const QJsonObject& options) {
    const Pin pin = pinCurrentProject();
    const bool useFrozenExternalSources =
        options.value(QStringLiteral("useFrozenExternalSources")).toBool(false);
    if (useFrozenExternalSources) {
        const QString endFrame = options.value(QStringLiteral("endFrame")).toString();
        const int sampleRate = options.value(QStringLiteral("sampleRate")).toInt(0);
        const QJsonObject readiness = externalSourceReadiness_;
        const bool currentConsent =
            readiness.value(QStringLiteral("available")).toBool(false) &&
            !readiness.value(QStringLiteral("pending")).toBool(true) &&
            readiness.value(QStringLiteral("ready")).toBool(false) &&
            readiness.value(QStringLiteral("has_unresolved_external_devices")).toBool(false) &&
            readiness.value(QStringLiteral("project_root")).toString() == pin.root &&
            readiness.value(QStringLiteral("branch")).toString() == pin.branch &&
            readiness.value(QStringLiteral("revision_id")).toString() == pin.revision &&
            readiness.value(QStringLiteral("sample_rate")).toInt(-1) == sampleRate &&
            readiness.value(QStringLiteral("exclusive_end_frame")).toString() == endFrame &&
            readiness.value(QStringLiteral("force_original_sources")).toBool(false) ==
                options.value(QStringLiteral("dryStems")).toBool(false) &&
            readiness.value(QStringLiteral("request_key")).toString() ==
                options.value(QStringLiteral("externalConsentRequestKey")).toString();
        if (!currentConsent) {
            errorText_ = QStringLiteral("冻结音频确认已过期或与当前修订/导出范围不符；请重新校验后再次确认。");
            statusText_ = QStringLiteral("未开始导出；当前确认已作废。");
            emit changed();
            return;
        }
        ++externalReadinessRequestId_;
        externalSourceReadiness_ = {};
        emit changed();
    }
    quint64 generation = 0;
    if (!beginJob(pin, true, generation)) return;
    const QString root = pin.root;
    const std::weak_ptr<SharedState> weakState(shared_);
    const std::stop_token stopToken = shared_->stopSource.get_token();
    deliveryPool().start(QRunnable::create(
        [weakState, generation, pin, root, options, stopToken, useFrozenExternalSources]() mutable {
            QString error;
            QString status = QStringLiteral("导出完成。");
            QJsonObject result;
            try {
                ExportPlan plan;
                plan.startFrame = parseFrame(options.value(QStringLiteral("startFrame")), "startFrame");
                plan.endFrame = parseFrame(options.value(QStringLiteral("endFrame")), "endFrame");
                const int rate = options.value(QStringLiteral("sampleRate")).toInt(0);
                if (rate < 0) throw std::invalid_argument("sampleRate must be positive");
                plan.sampleRate = static_cast<std::uint32_t>(rate);
                plan.destination = fsPath(options.value(QStringLiteral("destination")).toString());
                plan.stereoMix = options.value(QStringLiteral("stereoMix")).toBool(true);
                plan.useFrozenExternalSources = useFrozenExternalSources;
                plan.midi = options.value(QStringLiteral("midi")).toBool(false);
                plan.dryStems = options.value(QStringLiteral("dryStems")).toBool(false);
                plan.wetStems = options.value(QStringLiteral("wetStems")).toBool(false);
                plan.buses = options.value(QStringLiteral("buses")).toBool(false);
                plan.effectReturns = options.value(QStringLiteral("effectReturns")).toBool(false);
                for (const QJsonValue value : options.value(QStringLiteral("trackIds")).toArray()) {
                    if (!value.isString()) throw std::invalid_argument("trackIds must contain only strings");
                    plan.trackIds.push_back(utf8(value.toString()));
                }
                const QString tailMode = options.value(QStringLiteral("tailMode")).toString(QStringLiteral("none"));
                if (tailMode == QStringLiteral("fixed")) plan.tail.mode = ExportTailMode::fixedFrames;
                else if (tailMode == QStringLiteral("threshold")) plan.tail.mode = ExportTailMode::belowThreshold;
                else if (tailMode != QStringLiteral("none")) throw std::invalid_argument("tailMode must be none, fixed, or threshold");
                plan.tail.frames = parseFrame(options.value(QStringLiteral("tailFrames")), "tailFrames");
                plan.tail.thresholdDb = options.value(QStringLiteral("thresholdDb")).toDouble(-80.0);
                plan.tail.quietFrames = parseFrame(options.value(QStringLiteral("quietFrames")), "quietFrames");
                plan.tail.maxFrames = parseFrame(options.value(QStringLiteral("maxTailFrames")), "maxTailFrames");

                auto reader = SnapshotReader::open(fsPath(pin.root));
                if (!reader.isOpen()) throw std::runtime_error("read-only Journal snapshot could not be opened");
                const Project project = reader.loadRevision(utf8(pin.revision));
                if (project.revisionId != utf8(pin.revision))
                    throw std::runtime_error("Journal returned a different revision than the pinned Studio revision");
                auto lastProgress = std::chrono::steady_clock::now() - std::chrono::seconds(1);
                std::optional<ExportProgress::Phase> lastPhase;
                auto progressCallback = [weakState, generation, root, lastProgress, lastPhase](const ExportProgress& progress) mutable {
                    const auto now = std::chrono::steady_clock::now();
                    const bool phaseChanged = !lastPhase || *lastPhase != progress.phase;
                    if (!phaseChanged && progress.completedFrames < progress.totalFrames &&
                        now - lastProgress < std::chrono::milliseconds(100)) return;
                    lastProgress = now;
                    lastPhase = progress.phase;
                    const double fraction = progress.totalFrames == 0 ? 0.0
                        : static_cast<double>(progress.completedFrames) / static_cast<double>(progress.totalFrames);
                    const QString text = QStringLiteral("%1 · %2 / %3 frames")
                        .arg(phaseName(progress.phase), frameString(progress.completedFrames), frameString(progress.totalFrames));
                    enqueue(weakState, generation, root, [fraction, text, generation, root](DeliveryController* self) {
                        self->updateProgress(generation, root, fraction, text);
                    });
                };
                const ExportResultValue value = export_snapshot(project, fsPath(pin.root), plan, stopToken,
                                                                std::move(progressCallback));
                if (!value) {
                    error = QStringLiteral("导出失败（%1）：%2")
                        .arg(deliveryErrorName(value.error().code), qString(value.error().message));
                    status = value.error().code == DeliveryError::Code::cancelled
                        ? QStringLiteral("导出已取消；未发布部分产物。")
                        : QStringLiteral("导出失败。");
                } else {
                    const ExportResult& exportResult = *value;
                    QJsonArray artifactSummary;
                    for (const ExportArtifact& artifact : exportResult.manifest.artifacts) {
                        QJsonObject entry = artifactJson(artifact);
                        entry.insert(QStringLiteral("kindLabel"), artifactKindName(artifact.kind));
                        artifactSummary.append(entry);
                    }
                    result = {
                        {QStringLiteral("type"), QStringLiteral("export")},
                        {QStringLiteral("directory"), QString::fromStdString(exportResult.directory.string())},
                        {QStringLiteral("projectRoot"), pin.root},
                        {QStringLiteral("branch"), pin.branch},
                        {QStringLiteral("revisionId"), pin.revision},
                        {QStringLiteral("startFrame"), frameString(exportResult.manifest.startFrame)},
                        {QStringLiteral("endFrame"), frameString(exportResult.manifest.endFrame)},
                        {QStringLiteral("frameCount"), frameString(exportResult.manifest.endFrame - exportResult.manifest.startFrame)},
                        {QStringLiteral("sampleRate"), static_cast<int>(exportResult.manifest.sampleRate)},
                        {QStringLiteral("tailFrames"), frameString(exportResult.manifest.tailFrames)},
                        {QStringLiteral("tailLimitReached"), exportResult.manifest.tailLimitReached},
                        {QStringLiteral("stemsReconstructMix"), exportResult.manifest.stemsReconstructMix},
                        {QStringLiteral("reconstructionNote"), qString(exportResult.manifest.reconstructionNote)},
                        {QStringLiteral("referenceTracksIncluded"), exportResult.manifest.referenceTracksIncluded},
                        {QStringLiteral("artifacts"), artifactSummary},
                        {QStringLiteral("nonAdditiveReasons"), manifestJson(exportResult).value(QStringLiteral("nonAdditiveReasons"))},
                        {QStringLiteral("manifest"), manifestJson(exportResult)},
                    };
                }
            } catch (const std::exception& exception) {
                error = QStringLiteral("导出错误：%1").arg(QString::fromUtf8(exception.what()));
                status = QStringLiteral("导出失败。");
            } catch (...) {
                error = QStringLiteral("导出失败：未知错误。");
                status = QStringLiteral("导出失败。");
            }
            if (const auto state = weakState.lock()) state->running.store(false, std::memory_order_release);
            enqueue(weakState, generation, root,
                [generation, root, status = std::move(status), error = std::move(error), result = std::move(result)](DeliveryController* self) mutable {
                    self->finishJob(generation, root, std::move(status), std::move(error), std::move(result));
                });
        }));
}

void DeliveryController::createPack(const QString& destination,
                                    bool includeHistory,
                                    bool allowMissingAssets) {
    if (allowMissingAssets) {
        errorText_ = QStringLiteral("此兼容入口不允许非便携打包；请在交付面板中明确选择范围并确认。");
        statusText_ = QStringLiteral("未创建打包：缺少显式分享确认。");
        emit changed();
        return;
    }
    const Pin pin = pinCurrentProject();
    quint64 generation = 0;
    if (!beginJob(pin, false, generation)) return;
    const QString root = pin.root;
    const std::weak_ptr<SharedState> weakState(shared_);
    deliveryPool().start(QRunnable::create(
        [weakState, generation, pin, root, destination, includeHistory, allowMissingAssets]() mutable {
            QString error;
            QString status = QStringLiteral("备份包已创建。");
            QJsonObject result;
            try {
                PackOptions options;
                options.revisions.push_back(utf8(pin.revision));
                options.includeHistory = includeHistory;
                options.allowMissingAssets = allowMissingAssets;
                const PackReport report = divisi::createPack(fsPath(pin.root), fsPath(destination), options);
                QJsonArray sourceRevisions;
                for (const std::string& revision : report.sourceRevisions) sourceRevisions.append(qString(revision));
                QJsonArray includedRevisions;
                for (const std::string& revision : report.includedRevisions) includedRevisions.append(qString(revision));
                QJsonArray includedAssets;
                for (const std::string& asset : report.includedAssets) includedAssets.append(qString(asset));
                QJsonArray unbundled;
                for (const PackDependency& dependency : report.unbundledAssets) {
                    unbundled.append(QJsonObject{
                        {QStringLiteral("assetId"), qString(dependency.assetId)},
                        {QStringLiteral("contentHash"), qString(dependency.contentHash)},
                        {QStringLiteral("reason"), qString(dependency.reason)},
                    });
                }
                QJsonArray unbundledFiles;
                for (const PackFileOmission& omission : report.unbundledFiles) {
                    unbundledFiles.append(QJsonObject{
                        {QStringLiteral("reason"), qString(omission.reason)},
                        {QStringLiteral("count"), static_cast<qint64>(omission.count)},
                    });
                }
                qulonglong omittedFilesCount = 0;
                for (const PackFileOmission& omission : report.unbundledFiles)
                    omittedFilesCount += static_cast<qulonglong>(omission.count);
                result = {
                    {QStringLiteral("type"), QStringLiteral("pack")},
                    {QStringLiteral("artifact"), QString::fromStdString(report.artifact.string())},
                    {QStringLiteral("projectId"), qString(report.projectId)},
                    {QStringLiteral("sourceRevision"), pin.revision},
                    {QStringLiteral("branch"), pin.branch},
                    {QStringLiteral("sourceRevisions"), sourceRevisions},
                    {QStringLiteral("includedRevisions"), includedRevisions},
                    {QStringLiteral("includedAssets"), includedAssets},
                    {QStringLiteral("unbundledAssets"), unbundled},
                    {QStringLiteral("unbundledFiles"), unbundledFiles},
                    {QStringLiteral("includesHistory"), report.includesHistory},
                    {QStringLiteral("portable"), report.portable},
                };
                status = report.portable
                    ? QStringLiteral("备份包已创建；Journal 报告素材哈希可移植。")
                    : QStringLiteral("备份包非便携；缺失素材或 %1 项非分享文件未包含。")
                          .arg(omittedFilesCount);
            } catch (const std::exception& exception) {
                error = packErrorText(exception);
                status = QStringLiteral("备份打包失败。");
            } catch (...) {
                error = QStringLiteral("Journal 备份打包失败：未知错误。");
                status = QStringLiteral("备份打包失败。");
            }
            if (const auto state = weakState.lock()) state->running.store(false, std::memory_order_release);
            enqueue(weakState, generation, root,
                [generation, root, status = std::move(status), error = std::move(error), result = std::move(result)](DeliveryController* self) mutable {
                    self->finishJob(generation, root, std::move(status), std::move(error), std::move(result));
                });
        }));
}

void DeliveryController::createPackScoped(const QString& destination,
                                          const QString& scope,
                                          bool distribution,
                                          const QStringList& includedAssetHashes,
                                          const QStringList& excludedAssetHashes,
                                          bool allowMissingAssets,
                                          bool confirmed) {
    const auto reject = [this](QString message) {
        errorText_ = std::move(message);
        statusText_ = QStringLiteral("未创建打包。");
        emit changed();
    };
    if (!confirmed) {
        reject(QStringLiteral("打包必须经交付面板明确确认。"));
        return;
    }
    const Pin pin = pinCurrentProject();
    if (!pin.valid) {
        reject(QStringLiteral("没有可用的已提交工程修订。"));
        return;
    }
    if (packAssetsBusy_ || packAssetsScope_ != scope || packAssetsRevision_ != pin.revision ||
        !packAssetsError_.isEmpty()) {
        reject(QStringLiteral("素材清单与当前工程范围不一致；请先重新扫描。"));
        return;
    }
    if (scope == QStringLiteral("all") && packAssetsBranches_.isEmpty()) {
        reject(QStringLiteral("所选分支历史没有冻结的分支头；请重新扫描。"));
        return;
    }

    std::set<std::string, std::less<>> expectedHashes;
    for (const QJsonValue assetValue : packAssets_) {
        const QJsonObject asset = assetValue.toObject();
        if (asset.value(QStringLiteral("validHash")).toBool())
            expectedHashes.insert(utf8(asset.value(QStringLiteral("hash")).toString()));
    }
    const auto readHashList = [](const QStringList& source,
                                 std::set<std::string, std::less<>>& target) -> bool {
        for (const QString& value : source) {
            const std::string hash = canonicalHash(utf8(value));
            if (!validHash(hash) || !target.insert(hash).second) return false;
        }
        return true;
    };
    std::set<std::string, std::less<>> includedHashes;
    std::set<std::string, std::less<>> excludedHashes;
    if (!readHashList(includedAssetHashes, includedHashes) ||
        !readHashList(excludedAssetHashes, excludedHashes)) {
        reject(QStringLiteral("素材哈希列表包含无效值或重复项。"));
        return;
    }
    if (distribution) {
        if (!excludedHashes.empty() && !allowMissingAssets) {
            reject(QStringLiteral("引用式排除必须在明确确认后启用非便携模式。"));
            return;
        }
        for (const std::string& hash : includedHashes) {
            if (excludedHashes.contains(hash)) {
                reject(QStringLiteral("同一素材不能同时选择纳入与仅引用。"));
                return;
            }
        }
        std::set<std::string, std::less<>> resolved = includedHashes;
        resolved.insert(excludedHashes.begin(), excludedHashes.end());
        if (resolved != expectedHashes) {
            reject(QStringLiteral("分发模式要求逐个 SHA-256 明确选择纳入字节或仅引用排除。"));
            return;
        }
    } else if (!includedHashes.empty() || !excludedHashes.empty()) {
        reject(QStringLiteral("个人备份不接受分发排除选择；请选择分发模式并逐项确认。"));
        return;
    }

    quint64 generation = 0;
    if (!beginJob(pin, false, generation)) return;
    const QString root = pin.root;
    const std::weak_ptr<SharedState> weakState(shared_);
    const QJsonArray inventory = packAssets_;
    const QJsonArray pinnedBranches = packAssetsBranches_;
    std::vector<std::string> excluded;
    excluded.reserve(excludedHashes.size());
    for (const std::string& hash : excludedHashes) excluded.push_back(hash);
    deliveryPool().start(QRunnable::create(
        [weakState, generation, pin, root, destination, scope, distribution,
         allowMissingAssets, inventory, pinnedBranches,
         excluded = std::move(excluded)]() mutable {
            QString error;
            QString status = QStringLiteral("打包完成。");
            QJsonObject result;
            try {
                std::map<std::string, QJsonObject, std::less<>> choiceByHash;
                std::map<std::string, QString, std::less<>> nameByAssetId;
                for (const QJsonValue value : inventory) {
                    const QJsonObject choice = value.toObject();
                    const QString hash = choice.value(QStringLiteral("hash")).toString();
                    if (choice.value(QStringLiteral("validHash")).toBool())
                        choiceByHash.emplace(utf8(hash), choice);
                    for (const QJsonValue idValue : choice.value(QStringLiteral("assetIds")).toArray())
                        nameByAssetId.emplace(utf8(idValue.toString()), choice.value(QStringLiteral("name")).toString());
                }
                PackOptions options;
                if (scope == QStringLiteral("all")) {
                    options.includeHistory = true;
                    for (const QJsonValue branchValue : pinnedBranches) {
                        const QJsonObject branch = branchValue.toObject();
                        options.pinnedBranches.push_back(PinnedBranch{
                            utf8(branch.value(QStringLiteral("name")).toString()),
                            utf8(branch.value(QStringLiteral("headRevision")).toString()),
                        });
                    }
                } else {
                    options.revisions.push_back(utf8(pin.revision));
                    options.includeHistory = scope == QStringLiteral("history");
                }
                options.allowMissingAssets = distribution && !excluded.empty() ? true : allowMissingAssets;
                options.excludedAssetHashes = excluded;
                const PackReport report = divisi::createPack(fsPath(pin.root), fsPath(destination), options);
                QJsonArray sourceRevisions;
                for (const std::string& revision : report.sourceRevisions) sourceRevisions.append(qString(revision));
                QJsonArray includedRevisions;
                for (const std::string& revision : report.includedRevisions) includedRevisions.append(qString(revision));
                QJsonArray includedAssets;
                for (const std::string& hash : report.includedAssets) {
                    const auto found = choiceByHash.find(canonicalHash(hash));
                    const QJsonObject choice = found == choiceByHash.end() ? QJsonObject{} : found->second;
                    includedAssets.append(QJsonObject{
                        {QStringLiteral("contentHash"), qString(hash)},
                        {QStringLiteral("name"), choice.value(QStringLiteral("name")).toString()},
                        {QStringLiteral("assetIds"), choice.value(QStringLiteral("assetIds")).toArray()},
                        {QStringLiteral("bindings"), choice.value(QStringLiteral("names")).toArray()},
                    });
                }
                QJsonArray excludedHashesReport;
                for (const std::string& hash : report.excludedAssetHashes)
                    excludedHashesReport.append(qString(hash));
                QJsonArray unbundled;
                for (const PackDependency& dependency : report.unbundledAssets) {
                    const auto found = nameByAssetId.find(dependency.assetId);
                    unbundled.append(QJsonObject{
                        {QStringLiteral("assetId"), qString(dependency.assetId)},
                        {QStringLiteral("name"), found == nameByAssetId.end() ? qString(dependency.assetId) : found->second},
                        {QStringLiteral("contentHash"), qString(dependency.contentHash)},
                        {QStringLiteral("reason"), qString(dependency.reason)},
                    });
                }
                QJsonArray unbundledFiles;
                qulonglong omittedFilesCount = 0;
                for (const PackFileOmission& omission : report.unbundledFiles) {
                    unbundledFiles.append(QJsonObject{
                        {QStringLiteral("reason"), qString(omission.reason)},
                        {QStringLiteral("count"), static_cast<qint64>(omission.count)},
                    });
                    omittedFilesCount += static_cast<qulonglong>(omission.count);
                }
                result = {
                    {QStringLiteral("type"), QStringLiteral("pack")},
                    {QStringLiteral("distribution"), distribution},
                    {QStringLiteral("scope"), scope},
                    {QStringLiteral("sourceRevision"), pin.revision},
                    {QStringLiteral("branch"), pin.branch},
                    {QStringLiteral("artifact"), QString::fromStdString(report.artifact.string())},
                    {QStringLiteral("projectId"), qString(report.projectId)},
                    {QStringLiteral("pinnedBranches"), pinnedBranches},
                    {QStringLiteral("sourceRevisions"), sourceRevisions},
                    {QStringLiteral("includedRevisions"), includedRevisions},
                    {QStringLiteral("includedAssets"), includedAssets},
                    {QStringLiteral("excludedAssetHashes"), excludedHashesReport},
                    {QStringLiteral("unbundledAssets"), unbundled},
                    {QStringLiteral("unbundledFiles"), unbundledFiles},
                    {QStringLiteral("includesHistory"), report.includesHistory},
                    {QStringLiteral("allBranchesHistory"), scope == QStringLiteral("all")},
                    {QStringLiteral("portable"), report.portable},
                };
                status = report.portable
                    ? QStringLiteral("完整备份已创建；Journal 报告素材哈希均可移植。")
                    : QStringLiteral("包已创建但非便携；%1 项非分享文件未包含，请核对素材依赖摘要。")
                          .arg(omittedFilesCount);
            } catch (const std::exception& exception) {
                const QString journalError = QString::fromUtf8(exception.what());
                error = packErrorText(exception);
                if (journalError.contains(QStringLiteral("pinned branch"), Qt::CaseInsensitive))
                    result = QJsonObject{{QStringLiteral("type"), QStringLiteral("packError")},
                                         {QStringLiteral("staleInventory"), true}};
                status = QStringLiteral("打包失败。");
            } catch (...) {
                error = QStringLiteral("Journal 打包失败：未知错误。");
                status = QStringLiteral("打包失败。");
            }
            if (const auto state = weakState.lock()) state->running.store(false, std::memory_order_release);
            enqueue(weakState, generation, root,
                [generation, root, status = std::move(status), error = std::move(error), result = std::move(result)](DeliveryController* self) mutable {
                    self->finishJob(generation, root, std::move(status), std::move(error), std::move(result));
                });
        }));
}

void DeliveryController::restorePack(const QString& archive,
                                     const QString& destination,
                                     bool allowMissingAssets) {
    const Pin pin = pinCurrentProject();
    quint64 generation = 0;
    if (!beginJob(pin, false, generation)) return;
    const QString root = pin.root;
    const std::weak_ptr<SharedState> weakState(shared_);
    deliveryPool().start(QRunnable::create(
        [weakState, generation, pin, root, archive, destination, allowMissingAssets]() mutable {
            QString error;
            QString status = QStringLiteral("包已校验并恢复到新位置。");
            QJsonObject result;
            try {
                UnpackOptions options;
                options.allowMissingAssets = allowMissingAssets;
                const PackReport report = divisi::unpackPack(fsPath(archive), fsPath(destination), options);
                QJsonArray sourceRevisions;
                for (const std::string& revision : report.sourceRevisions) sourceRevisions.append(qString(revision));
                QJsonArray includedRevisions;
                for (const std::string& revision : report.includedRevisions) includedRevisions.append(qString(revision));
                QJsonArray unbundled;
                for (const PackDependency& dependency : report.unbundledAssets) {
                    unbundled.append(QJsonObject{
                        {QStringLiteral("assetId"), qString(dependency.assetId)},
                        {QStringLiteral("contentHash"), qString(dependency.contentHash)},
                        {QStringLiteral("reason"), qString(dependency.reason)},
                    });
                }
                QJsonArray unbundledFiles;
                qulonglong omittedFilesCount = 0;
                for (const PackFileOmission& omission : report.unbundledFiles) {
                    unbundledFiles.append(QJsonObject{
                        {QStringLiteral("reason"), qString(omission.reason)},
                        {QStringLiteral("count"), static_cast<qint64>(omission.count)},
                    });
                    omittedFilesCount += static_cast<qulonglong>(omission.count);
                }
                result = {
                    {QStringLiteral("type"), QStringLiteral("restore")},
                    {QStringLiteral("artifact"), QString::fromStdString(report.artifact.string())},
                    {QStringLiteral("projectId"), qString(report.projectId)},
                    {QStringLiteral("destination"), destination},
                    {QStringLiteral("sourceRevisions"), sourceRevisions},
                    {QStringLiteral("includedRevisions"), includedRevisions},
                    {QStringLiteral("includesHistory"), report.includesHistory},
                    {QStringLiteral("portable"), report.portable},
                    {QStringLiteral("unbundledAssets"), unbundled},
                    {QStringLiteral("unbundledFiles"), unbundledFiles},
                    {QStringLiteral("currentProjectUnchanged"), true},
                    {QStringLiteral("originRevision"), pin.revision},
                };
                if (omittedFilesCount != 0) {
                    status += QStringLiteral(" %1 项未分享项目文件未包含。").arg(omittedFilesCount);
                }
                status += QStringLiteral(" 当前工程未打开或修改。");
            } catch (const std::exception& exception) {
                error = packErrorText(exception);
                status = QStringLiteral("恢复失败；当前工程未改变。");
            } catch (...) {
                error = QStringLiteral("Journal 恢复失败：未知错误。");
                status = QStringLiteral("恢复失败；当前工程未改变。");
            }
            if (const auto state = weakState.lock()) state->running.store(false, std::memory_order_release);
            enqueue(weakState, generation, root,
                [generation, root, status = std::move(status), error = std::move(error), result = std::move(result)](DeliveryController* self) mutable {
                    self->finishJob(generation, root, std::move(status), std::move(error), std::move(result));
                });
        }));
}

QString DeliveryController::suggestedEndFrame(int sampleRate) const {
    if (!studio_) return QStringLiteral("0");
    const QJsonObject project = studio_->project();
    const auto projectClock = clockFromJson(project);
    const auto targetClock = clockFromJson(
        project, sampleRate > 0 ? static_cast<std::uint32_t>(sampleRate) : 0U);
    if (!projectClock || !targetClock) return QStringLiteral("0");

    QHash<QString, QString> trackKinds;
    for (const QJsonValue value : project.value(QStringLiteral("tracks")).toArray()) {
        const QJsonObject track = value.toObject();
        trackKinds.insert(track.value(QStringLiteral("id")).toString(),
                          track.value(QStringLiteral("kind")).toString());
    }
    std::uint64_t suggested = 0;
    for (const QJsonValue value : project.value(QStringLiteral("clips")).toArray()) {
        const QJsonObject clip = value.toObject();
        if (trackKinds.value(clip.value(QStringLiteral("track_id")).toString()) ==
            QStringLiteral("reference")) continue;
        try {
            std::optional<divisi::MusicalTime> end;
            if (clip.value(QStringLiteral("timebase")).toString() ==
                QStringLiteral("absolute")) {
                const std::uint64_t anchor = parseFrame(
                    clip.value(QStringLiteral("absolute_frame_anchor")), "absolute_frame_anchor");
                const std::uint64_t duration = parseFrame(
                    clip.value(QStringLiteral("absolute_duration_frames")), "absolute_duration_frames");
                if (duration > std::numeric_limits<std::uint64_t>::max() - anchor) continue;
                end = projectClock->time_at_frame(anchor + duration);
            } else {
                const auto start = musicalTime(clip.value(QStringLiteral("start")));
                const auto length = musicalTime(clip.value(QStringLiteral("length")));
                if (!start || !length) continue;
                end = *start + *length;
            }
            if (!end || end->numerator <= 0) continue;
            suggested = std::max(suggested, targetClock->frame_at(*end));
        } catch (const std::exception&) {
            continue;
        }
    }
    if (suggested == 0) {
        try {
            suggested = targetClock->frame_at_qn(projectClock->qn_at_bar(2.0L));
        } catch (const std::exception&) {
            return QStringLiteral("1");
        }
    }
    return frameString(suggested == 0 ? 1 : suggested);
}

QString DeliveryController::frameAtQuarterNotes(double quarterNotesValue, int sampleRate) const {
    if (!studio_ || !std::isfinite(quarterNotesValue) || quarterNotesValue < 0.0)
        return QStringLiteral("0");
    const auto clock = clockFromJson(studio_->project(),
        sampleRate > 0 ? static_cast<std::uint32_t>(sampleRate) : 0U);
    if (!clock) return QStringLiteral("0");
    try {
        return frameString(clock->frame_at_qn(static_cast<long double>(quarterNotesValue)));
    } catch (const std::exception&) {
        return QStringLiteral("0");
    }
}

QJsonObject DeliveryController::rangeInfo(const QString& startFrameText,
                                          const QString& endFrameText,
                                          int sampleRate) const {
    bool startOk = false;
    bool endOk = false;
    const qulonglong startFrame = startFrameText.toULongLong(&startOk);
    const qulonglong endFrame = endFrameText.toULongLong(&endOk);
    const auto invalid = [](const QString& reason) {
        return QJsonObject{{QStringLiteral("valid"), false},
                            {QStringLiteral("description"), reason}};
    };
    if (!startOk || !endOk || endFrame <= startFrame)
        return invalid(QStringLiteral("请输入有效的非空半开帧区间。"));
    const auto clock = studio_ ? clockFromJson(studio_->project(),
        sampleRate > 0 ? static_cast<std::uint32_t>(sampleRate) : 0U) : std::nullopt;
    if (!clock || clock->sample_rate() == 0)
        return invalid(QStringLiteral("工程时间图无效，无法标注小节。"));
    try {
        const auto startTime = clock->time_at_frame(startFrame);
        const auto endTime = clock->time_at_frame(endFrame);
        if (!startTime || !endTime)
            return invalid(QStringLiteral("帧位置超出工程时间图范围。"));
        const long double startQn = static_cast<long double>(startTime->numerator) /
                                    static_cast<long double>(startTime->denominator);
        const long double endQn = static_cast<long double>(endTime->numerator) /
                                  static_cast<long double>(endTime->denominator);
        const QString startBar = barLabel(clock->bar_at_qn(startQn));
        const QString endBar = barLabel(clock->bar_at_qn(endQn));
        const QString rateText = QString::number(static_cast<unsigned int>(clock->sample_rate()));
        const QString description = QStringLiteral("[%1, %2) · %3 帧 · %4 s · 小节 %5–%6 · %7 Hz")
            .arg(frameString(startFrame), frameString(endFrame), frameString(endFrame - startFrame),
                 QString::number(static_cast<double>(endFrame - startFrame) /
                                 static_cast<double>(clock->sample_rate()), 'f', 3),
                 startBar, endBar, rateText);
        return {
            {QStringLiteral("valid"), true},
            {QStringLiteral("startFrame"), frameString(startFrame)},
            {QStringLiteral("endFrame"), frameString(endFrame)},
            {QStringLiteral("frameCount"), frameString(endFrame - startFrame)},
            {QStringLiteral("startBar"), startBar},
            {QStringLiteral("endBar"), endBar},
            {QStringLiteral("description"), description},
        };
    } catch (const std::exception&) {
        return invalid(QStringLiteral("工程时间图无法转换所选帧位置。"));
    }
}


} // namespace divisi::desktop
