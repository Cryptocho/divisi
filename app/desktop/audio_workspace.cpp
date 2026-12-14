#include "audio_workspace.hpp"

#include <divisi/audio_input.hpp>
#include <divisi/audio_recording.hpp>
#include <divisi/audio_take.hpp>
#include <divisi/elastic_edit.hpp>
#include <divisi/timeline_clock.hpp>

#include <QByteArray>
#include <QJsonArray>
#include <QJsonValue>
#include <QUuid>
#include <QStringView>


#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <limits>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <utility>
#include <unistd.h>

namespace divisi::desktop {
namespace {

using Clock = std::chrono::steady_clock;

QString qs(std::string_view value) {
    return QString::fromUtf8(value.data(), static_cast<qsizetype>(value.size()));
}

QString decimal(std::uint64_t value) {
    return QString::number(static_cast<qulonglong>(value));
}

std::optional<std::uint64_t> unsignedOption(const QJsonObject& object, const char* key,
                                            bool required = true) {
    const QJsonValue value = object.value(QLatin1String(key));
    if (value.isUndefined() || value.isNull()) return required ? std::nullopt : std::optional<std::uint64_t>{0};
    if (!value.isString()) return std::nullopt;
    const QByteArray bytes = value.toString().toLatin1();
    if (bytes.isEmpty()) return std::nullopt;
    std::uint64_t result{};
    const char* begin = bytes.constData();
    const char* end = begin + bytes.size();
    const auto parsed = std::from_chars(begin, end, result, 10);
    if (parsed.ec != std::errc{} || parsed.ptr != end) return std::nullopt;
    return result;
}

bool pinned(const QJsonObject& options, const AudioWorkspaceHostContext& host,
            const SessionState& state, QString& error) {
    const QString branch = options.value(QStringLiteral("branch")).toString();
    const QString expectedHead = options.value(QStringLiteral("expected_head")).toString();
    const auto epoch = unsignedOption(options, "project_epoch");
    if (branch.isEmpty() || expectedHead.isEmpty() || !epoch) {
        error = QStringLiteral("工程分支、版本或工程代次信息无效。");
        return false;
    }
    if (*epoch != host.epoch || branch != qs(state.activeBranch) ||
        expectedHead != qs(state.headRevision)) {
        error = QStringLiteral("工程版本已变化，请刷新后重试。");
        return false;
    }
    return true;
}

QString modeName(AudioTakeMode mode) {
    return mode == AudioTakeMode::punch ? QStringLiteral("punch") : QStringLiteral("record");
}

QString takeStateName(AudioTakeState state) {
    switch (state) {
    case AudioTakeState::idle: return QStringLiteral("idle");
    case AudioTakeState::recording: return QStringLiteral("recording");
    case AudioTakeState::stopping: return QStringLiteral("stopping");
    case AudioTakeState::interrupted: return QStringLiteral("interrupted");
    case AudioTakeState::finalized: return QStringLiteral("finalized");
    case AudioTakeState::failed: return QStringLiteral("failed");
    }
    return QStringLiteral("failed");
}

QString takeReasonName(AudioTakeReason reason) {
    switch (reason) {
    case AudioTakeReason::none: return QStringLiteral("none");
    case AudioTakeReason::userStop: return QStringLiteral("userStop");
    case AudioTakeReason::rangeComplete: return QStringLiteral("rangeComplete");
    case AudioTakeReason::cancelled: return QStringLiteral("cancelled");
    case AudioTakeReason::sourceDisconnected: return QStringLiteral("sourceDisconnected");
    case AudioTakeReason::clockDiscontinuity: return QStringLiteral("clockDiscontinuity");
    case AudioTakeReason::clockMismatch: return QStringLiteral("clockMismatch");
    case AudioTakeReason::sampleRateMismatch: return QStringLiteral("sampleRateMismatch");
    case AudioTakeReason::outputUnavailable: return QStringLiteral("outputUnavailable");
    case AudioTakeReason::writerFailure: return QStringLiteral("writerFailure");
    case AudioTakeReason::inputOverflow: return QStringLiteral("inputOverflow");
    case AudioTakeReason::invalidInput: return QStringLiteral("invalidInput");
    }
    return QStringLiteral("invalidInput");
}

QString gapReasonName(AudioTakeGapReason reason) {
    switch (reason) {
    case AudioTakeGapReason::inputOverflow: return QStringLiteral("inputOverflow");
    case AudioTakeGapReason::missingInput: return QStringLiteral("missingInput");
    case AudioTakeGapReason::invalidChannel: return QStringLiteral("invalidChannel");
    case AudioTakeGapReason::clockUnavailable: return QStringLiteral("clockUnavailable");
    case AudioTakeGapReason::interrupted: return QStringLiteral("interrupted");
    }
    return QStringLiteral("missingInput");
}

QString localizedBakeError(QStringView code) {
    if (code == u"UNAVAILABLE") return QStringLiteral("未找到可用的时间拉伸处理器；原始素材未更改。");
    if (code == u"CANCELLED") return QStringLiteral("时间拉伸已取消；原始素材未更改。");
    if (code == u"STALE_REVISION" || code == u"STALE_CLIP")
        return QStringLiteral("工程或片段已变化，未发布过期的处理结果。");
    if (code == u"NOT_FOUND") return QStringLiteral("找不到所选音频片段。");
    if (code == u"UNSUPPORTED_LOOP") return QStringLiteral("循环片段不能直接进行时间拉伸。");
    if (code == u"MISSING_SOURCE" || code == u"STALE_SOURCE_HASH" || code == u"UNSAFE_SOURCE")
        return QStringLiteral("原始音频素材不可用或校验失败；工程未更改。");
    if (code == u"PERMISSION_DENIED") return QStringLiteral("当前工程分支不允许执行此音频操作。");
    return QStringLiteral("音频处理失败；工程未更改。");
}

QString recordingError(QStringView code) {
    if (code == u"STALE_REVISION") return QStringLiteral("工程版本已变化，请刷新后重新布防。");
    if (code == u"PERMISSION_DENIED") return QStringLiteral("当前工程分支不允许录音。");
    if (code == u"NOT_FOUND") return QStringLiteral("找不到所选录音或目标轨道。");
    if (code == u"CONFIRMATION_REQUIRED") return QStringLiteral("请先确认补录或恢复录音的风险提示。");
    return QStringLiteral("录音操作失败；已有录音数据会保留供检查。");
}

bool sameMount(const AudioWorkspaceHostContext& left, const AudioWorkspaceHostContext& right) {
    return left.session == right.session && left.live == right.live &&
           left.epoch == right.epoch && left.sessionIdentity == right.sessionIdentity;
}

std::optional<MusicalTime> musicalTimeFromDouble(double value) {
    constexpr std::int64_t denominator = 1'000'000;
    if (!std::isfinite(value) || value <= 0.0 ||
        value > static_cast<double>(std::numeric_limits<std::int64_t>::max() / denominator)) {
        return std::nullopt;
    }
    const long double scaled = static_cast<long double>(value) * denominator;
    if (!std::isfinite(scaled) || scaled < 1.0L ||
        scaled > static_cast<long double>(std::numeric_limits<std::int64_t>::max())) {
        return std::nullopt;
    }
    return MusicalTime(static_cast<std::int64_t>(std::llround(scaled)), denominator);
}

QString elasticModeName(ElasticEditMode mode) {
    switch (mode) {
    case ElasticEditMode::fixedDuration: return QStringLiteral("frames");
    case ElasticEditMode::durationRatio: return QStringLiteral("ratio");
    case ElasticEditMode::musicalDuration: return QStringLiteral("beats");
    }
    return QStringLiteral("frames");
}

bool hasElasticProvenance(const Clip& clip) {
    return clip.extensions.rawValues.contains("divisi.elastic_edit");
}

QJsonObject defaultRecipe() {
    return {{QStringLiteral("mode"), QStringLiteral("")},
            {QStringLiteral("source_frames"), QStringLiteral("0")},
            {QStringLiteral("target_frames"), QStringLiteral("0")},
            {QStringLiteral("target_qn"), 0.0},
            {QStringLiteral("stale"), false}};
}

} // namespace

struct AudioWorkspace::Impl {
    struct BakeCompletion {
        std::mutex mutex;
        bool done{false};
        std::optional<ElasticEditResult> result;
    };

    enum class TransportStart : std::uint8_t {
        none, waitingForPause, waitingForSeek, waitingForSource
    };

    AudioWorkspaceHostContext host;
    std::thread::id ownerThread;
    bool attached{false};
    bool closed{false};

    std::vector<AudioInputSource> inputSources;
    std::vector<AudioTakeSummary> takeSummaries;
    std::string takeListProjectId;
    std::string takeListBranch;
    std::vector<AudioTakeDiagnostic> takeDiagnostics;
    QJsonObject recordingProjection;
    QJsonObject bakeProjection;
    QJsonArray sourceProjection;
    QJsonArray takeProjection;
    QJsonArray diagnosticsProjection;
    QJsonObject bakeRecipe{defaultRecipe()};
    QString selectedBakeClip;
    std::string recipeBranch;
    std::string recipeHead;
    std::uint64_t recipeEpoch{};
    bool rubberBandAvailable{false};

    std::unique_ptr<AudioTakeStorage> takeStorage;
    std::optional<Project> captureProject;
    LiveRuntime* captureRuntime{};
    bool captureBegun{false};
    bool captureActive{false};
    bool captureTransportStarted{false};
    bool captureStopRequested{false};
    TransportStart transportStart{TransportStart::none};
    bool captureHasReport{false};
    std::uint64_t captureStartFrame{};
    std::uint64_t captureSeekFrame{};
    std::uint64_t captureEpoch{};
    std::uint64_t captureGraphRequest{};
    std::string captureProjectId;
    std::string captureBranch;
    std::string captureHead;
    std::optional<LiveAudioCaptureRequest> pendingCaptureRequest;
    std::optional<Project> pendingCaptureProject;
    std::string captureSessionIdentity;
    QJsonObject pendingCaptureOptions;
    std::uint64_t pendingSeekRequest{};
    bool pendingSeekIssued{false};
    bool transportRestartRequired{false};
    bool transportTrackerInitialized{false};
    bool workspacePlayIssued{false};
    bool lastTransportSeekPending{false};
    LiveTransportSnapshot::State lastTransportState{LiveTransportSnapshot::State::stopped};
    std::uint64_t lastTransportGeneration{};
    std::uint64_t lastActiveGraphRequest{};
    Clock::time_point capturePlayDeadline{};
    Clock::time_point transportDeadline{};
    AudioTakeReport lastCaptureReport;

    std::jthread bakeThread;
    std::shared_ptr<BakeCompletion> bakeCompletion;
    bool bakeBusy{false};
    bool bakeCancelRequested{false};
    bool bakeStale{false};
    std::string bakeBranch;
    std::string bakeHead;
    std::string bakeProjectId;
    std::string bakeSessionIdentity;
    std::uint64_t bakeEpoch{};
    QString bakeClipId;
    QString bakeKind;
    QString bakeStatus{QStringLiteral("就绪")};
    QString bakeError;
    bool tickProjectChanged{false};

    void requireOwner() const {
        if (ownerThread != std::this_thread::get_id()) {
            throw std::logic_error("AudioWorkspace must be used on its Studio worker thread");
        }
    }

    void syncRecordingProjection(QString message = {}) {
        if (!message.isEmpty()) recordingProjection.insert(QStringLiteral("message"), message);
        if (!recordingProjection.contains(QStringLiteral("phase"))) {
            recordingProjection = {
                {QStringLiteral("active"), false},
                {QStringLiteral("phase"), QStringLiteral("idle")},
                {QStringLiteral("message"), QStringLiteral("未开始录音。")},
                {QStringLiteral("error"), QStringLiteral("")},
                {QStringLiteral("captured_frames"), QStringLiteral("0")},
                {QStringLiteral("dropped_frames"), QStringLiteral("0")},
                {QStringLiteral("start_frame"), QStringLiteral("0")},
                {QStringLiteral("end_frame"), QStringLiteral("0")},
                {QStringLiteral("sources"), sourceProjection},
                {QStringLiteral("takes"), takeProjection},
                {QStringLiteral("diagnostics"), diagnosticsProjection}};
            return;
        }
        recordingProjection.insert(QStringLiteral("sources"), sourceProjection);
        recordingProjection.insert(QStringLiteral("takes"), takeProjection);
        recordingProjection.insert(QStringLiteral("diagnostics"), diagnosticsProjection);
    }

    void setRecordingPhase(QString phase, bool active, QString message, QString error = {}) {
        recordingProjection.insert(QStringLiteral("active"), active);
        recordingProjection.insert(QStringLiteral("phase"), std::move(phase));
        recordingProjection.insert(QStringLiteral("message"), std::move(message));
        recordingProjection.insert(QStringLiteral("error"), std::move(error));
        syncRecordingProjection();
    }

    void setRecordingCounters(std::uint64_t captured, std::uint64_t dropped) {
        recordingProjection.insert(QStringLiteral("captured_frames"), decimal(captured));
        recordingProjection.insert(QStringLiteral("dropped_frames"), decimal(dropped));
    }

    void syncBakeProjection() {
        const bool restoreAvailable = bakeProjection.value(QStringLiteral("restore_available")).toBool();
        bakeProjection = {
            {QStringLiteral("busy"), bakeBusy},
            {QStringLiteral("kind"), bakeKind},
            {QStringLiteral("clip_id"), selectedBakeClip},
            {QStringLiteral("job_clip_id"), bakeBusy ? bakeClipId : QString()},
            {QStringLiteral("status"), bakeStatus},
            {QStringLiteral("error"), bakeError},
            {QStringLiteral("available"), rubberBandAvailable},
            {QStringLiteral("restore_available"), restoreAvailable},
            {QStringLiteral("recipe"), bakeRecipe},
            {QStringLiteral("progress"), -1.0},
            {QStringLiteral("cancellable"), bakeBusy && !bakeCancelRequested}};
    }

    void setTakeProjection() {
        QJsonArray rows;
        for (const AudioTakeSummary& take : takeSummaries) {
            QJsonArray tracks;
            for (const auto& route : take.routes) tracks.append(qs(route.trackId));
            QJsonArray gaps;
            for (const auto& gap : take.gaps) {
                QJsonArray gapTracks;
                for (std::size_t index = 0; index < take.routes.size() && index < 64; ++index) {
                    if ((gap.routeMask & (std::uint64_t{1} << index)) != 0) {
                        gapTracks.append(qs(take.routes[index].trackId));
                    }
                }
                gaps.append(QJsonObject{
                    {QStringLiteral("start_frame"), decimal(gap.startFrame)},
                    {QStringLiteral("end_frame"), decimal(gap.endFrame)},
                    {QStringLiteral("tracks"), gapTracks},
                    {QStringLiteral("reason"), gapReasonName(gap.reason)},
                    {QStringLiteral("exact"), gap.exact}});
            }
            rows.append(QJsonObject{
                {QStringLiteral("id"), qs(take.takeId)},
                {QStringLiteral("project_id"), qs(take.projectId)},
                {QStringLiteral("session_identity"), qs(take.sessionIdentity)},
                {QStringLiteral("session_epoch"), decimal(take.sessionEpoch)},
                {QStringLiteral("branch"), qs(take.branch)},
                {QStringLiteral("expected_head"), qs(take.expectedHead)},
                {QStringLiteral("mode"), modeName(take.mode)},
                {QStringLiteral("start_frame"), decimal(take.actualRange.startFrame)},
                {QStringLiteral("end_frame"), decimal(take.actualRange.endFrame)},
                {QStringLiteral("captured_frames"), decimal(take.capturedFrames)},
                {QStringLiteral("dropped_frames"), decimal(take.droppedFrames)},
                {QStringLiteral("partial"), take.partial},
                {QStringLiteral("recovered"),
                 take.recovered || take.sessionIdentity != host.sessionIdentity ||
                     take.sessionEpoch != host.epoch},
                {QStringLiteral("unknown_residual"), take.unknownResidual},
                {QStringLiteral("reason"), takeReasonName(take.reason)},
                {QStringLiteral("tracks"), tracks},
                {QStringLiteral("gaps"), gaps},
                {QStringLiteral("state"), takeStateName(take.state)}});
        }
        QJsonArray diagnostics;
        for (const AudioTakeDiagnostic& diagnostic : takeDiagnostics) {
            const QString message = qs(diagnostic.message);
            diagnostics.append(QJsonObject{
                {QStringLiteral("message"),
                 message.isEmpty()
                     ? QStringLiteral("有一项录音恢复记录暂不可用，已保留其他有效录音。")
                     : message}});
        }
        diagnosticsProjection = std::move(diagnostics);
        takeProjection = std::move(rows);
        syncRecordingProjection();
    }

    void refreshTakeList() {
        if (!host.session || !host.client.trustedUser || host.replacingOrShuttingDown ||
            captureActive) return;
        Session* const session = host.session;
        const ClientContext client = host.client;
        const std::uint64_t epoch = host.epoch;
        const std::string sessionIdentity = host.sessionIdentity;
        try {
            const SessionState before = session->state(client);
            const std::string projectId = before.projectId;
            const std::string branch = before.activeBranch;
            const AudioTakeListResult result = session->listRecoverableAudioTakes(client, branch);

            if (session != host.session || sessionIdentity != host.sessionIdentity ||
                epoch != host.epoch || host.replacingOrShuttingDown || captureActive ||
                !host.client.trustedUser) return;
            const SessionState current = session->state(host.client);
            if (current.projectId != projectId || current.activeBranch != branch) return;

            const bool projectChanged = projectId != takeListProjectId;
            const bool branchChanged = branch != takeListBranch;
            if (!result.ok) {
                // Never keep rows from another project/branch visible when that
                // context could not be enumerated. Preserve same-context verified
                // rows and diagnostics on a genuine store failure.
                if (projectChanged || branchChanged) {
                    takeSummaries.clear();
                    takeProjection = {};
                    if (projectChanged) {
                        takeDiagnostics.clear();
                        diagnosticsProjection = {};
                    }
                    setTakeProjection();
                }
                takeListProjectId = projectId;
                takeListBranch = branch;
                setRecordingPhase(QStringLiteral("error"), false,
                                  QStringLiteral("无法读取待检查的录音。"),
                                  QStringLiteral("录音恢复列表暂不可用。"));
                return;
            }

            // A successful listing is authoritative, including an empty list and
            // its verified partial/recovered flags; it replaces any report fallback.
            takeSummaries = result.takes;
            takeDiagnostics = result.diagnostics;
            takeListProjectId = projectId;
            takeListBranch = branch;
            setTakeProjection();
            if (recordingProjection.value(QStringLiteral("phase")).toString() == QStringLiteral("error") &&
                recordingProjection.value(QStringLiteral("error")).toString() == QStringLiteral("录音恢复列表暂不可用。")) {
                setRecordingPhase(QStringLiteral("idle"), false, QStringLiteral("录音恢复列表已更新。"));
            }
        } catch (...) {
            setRecordingPhase(QStringLiteral("error"), false,
                              QStringLiteral("无法读取待检查的录音。"),
                              QStringLiteral("录音恢复列表暂不可用。"));
        }
    }
    void refreshTakeListIfBranchChanged() {
        if (!host.session || !host.client.trustedUser || host.replacingOrShuttingDown ||
            captureActive) return;
        try {
            const SessionState state = host.session->state(host.client);
            if (state.projectId != takeListProjectId || state.activeBranch != takeListBranch)
                refreshTakeList();
        } catch (...) {}
    }

    void refreshSources() {
        if (captureActive) {
            recordingProjection.insert(QStringLiteral("error"),
                                      QStringLiteral("录音期间不能更换输入来源；当前录音仍在运行。"));
            recordingProjection.insert(QStringLiteral("message"),
                                      QStringLiteral("请先停止并检查当前录音。"));
            syncRecordingProjection();
            return;
        }
        try {
            inputSources = AudioInput::enumerate_sources();
            QJsonArray sources;
            for (const auto& source : inputSources) {
                sources.append(QJsonObject{
                    {QStringLiteral("serial"), qs(source.serial)},
                    {QStringLiteral("name"), qs(source.name.empty() ? source.description : source.name)},
                    {QStringLiteral("channels"), static_cast<int>(source.channel_count)}});
            }
            sourceProjection = std::move(sources);
            recordingProjection.insert(QStringLiteral("error"), QStringLiteral(""));
            syncRecordingProjection(inputSources.empty()
                ? QStringLiteral("未发现可用的音频输入来源。")
                : QStringLiteral("输入来源已刷新；请选择一个来源并明确设置轨道路由。"));
        } catch (...) {
            inputSources.clear();
            sourceProjection = {};
            recordingProjection.insert(QStringLiteral("error"),
                                      QStringLiteral("无法刷新音频输入来源；可稍后手动重试。"));
            syncRecordingProjection(QStringLiteral("无法刷新音频输入来源；可稍后手动重试。"));
        }
    }

    std::optional<std::size_t> findSource(std::string_view serial) const {
        const auto found = std::find_if(inputSources.begin(), inputSources.end(), [&](const auto& source) {
            return source.serial == serial;
        });
        if (found == inputSources.end()) return std::nullopt;
        return static_cast<std::size_t>(std::distance(inputSources.begin(), found));
    }

    bool currentState(SessionState& state, QString& error) const {
        if (!host.session || !host.client.trustedUser || host.sessionIdentity.empty()) {
            error = QStringLiteral("没有可用的本地 Studio 工程会话。");
            return false;
        }
        if (host.replacingOrShuttingDown) {
            error = QStringLiteral("工程正在关闭或切换，暂不能执行音频操作。");
            return false;
        }
        try {
            state = host.session->state(host.client);
        } catch (...) {
            error = QStringLiteral("无法读取当前工程状态。");
            return false;
        }
        return true;
    }

    bool validateActionPin(const QJsonObject& options, SessionState& state, QString& error) const {
        if (!currentState(state, error)) return false;
        return pinned(options, host, state, error);
    }

    bool capturePreflight(const QJsonObject& options, SessionState& state,
                          Project& project, LiveGraphStatus& graph,
                          LiveTransportSnapshot& transport, QString& error) const {
        if (!currentState(state, error) || !pinned(options, host, state, error)) return false;
        if (!host.live || !host.audioAvailable) {
            error = QStringLiteral("音频输出图不可用，无法进行与工程时间同步的录音。");
            return false;
        }
        if (host.transportPending) {
            error = QStringLiteral("Studio 正在执行传输或工程切换，请等待完成后再录音。");
            return false;
        }
        if (host.activeMidiTake || host.gestureActive || host.auditionOrBlind) {
            error = QStringLiteral("请先结束 MIDI 录入、编辑手势或独立试听，再开始音频录音。");
            return false;
        }
        if (state.dirty) {
            error = QStringLiteral("请先结束当前编辑手势，再开始音频录音。");
            return false;
        }
        try {
            project = host.session->snapshot(host.client, state.activeBranch, state.headRevision);
            graph = host.live->graph_status();
            transport = host.live->transport();
        } catch (...) {
            error = QStringLiteral("无法核对当前音频图和工程版本。");
            return false;
        }
        if (project.id != state.projectId || project.revisionId != state.headRevision ||
            graph.compiling || graph.activeRequest == 0 || graph.request != graph.activeRequest ||
            graph.activeProjectId != state.projectId || graph.activeBranch != state.activeBranch ||
            graph.activeRevision != state.headRevision || transport.graphPending ||
            transport.seekPending) {
            error = QStringLiteral("当前发声音频图尚未匹配此工程版本，请等待图准备完成后重试。");
            return false;
        }
        if (project.sampleRate == 0 || transport.sampleRate != project.sampleRate) {
            error = QStringLiteral("音频图采样率与工程不一致，不能安全录音。");
            return false;
        }
        if (transport.loop) {
            error = QStringLiteral("录音区间必须有限且不能启用循环播放。");
            return false;
        }
        return true;
    }
    bool validatePlacement(const Project& project, LiveAudioCaptureRequest& request,
                          QString& error) const {
        request.take.routes.clear();
        request.take.routes.reserve(request.routes.size());
        for (const auto& route : request.routes) {
            AudioTakeRoute validationRoute;
            validationRoute.trackId = route.trackId;
            validationRoute.inputLeftChannel = static_cast<std::uint8_t>(route.leftSourceChannel);
            if (route.rightSourceChannel)
                validationRoute.inputRightChannel =
                    static_cast<std::uint8_t>(*route.rightSourceChannel);
            request.take.routes.push_back(std::move(validationRoute));
        }
        const auto placementError = validate_audio_take_placement(project, request.take);
        request.take.routes.clear();
        if (!placementError) return true;
        const QString reason = qs(*placementError);
        if (request.take.mode == AudioTakeMode::punch) {
            error = QStringLiteral("补录区间无法安全拆分现有音频片段；请调整区间后重试。");
        } else if (reason.contains(QStringLiteral("track"), Qt::CaseInsensitive) ||
                   reason.contains(QStringLiteral("route"), Qt::CaseInsensitive)) {
            error = QStringLiteral("请将每个输入路由连接到一个不同的现有音频轨道。");
        } else if (reason.contains(QStringLiteral("stale"), Qt::CaseInsensitive)) {
            error = QStringLiteral("工程版本已变化，请刷新后重新布防。");
        } else {
            error = QStringLiteral("录音区间、采样率或输入通道不符合当前工程要求。");
        }
        return false;
    }

    void observeTransportState() {
        if (!host.live) return;
        try {
            const LiveTransportSnapshot transport = host.live->transport();
            const LiveGraphStatus graph = host.live->graph_status();
            if (!transportTrackerInitialized) {
                transportTrackerInitialized = true;
                lastTransportState = transport.state;
                lastTransportGeneration = transport.transportGeneration;
                lastTransportSeekPending = transport.seekPending;
                lastActiveGraphRequest = graph.activeRequest;
                return;
            }
            if (lastTransportSeekPending && !transport.seekPending && !transport.graphPending &&
                graph.activeRequest == graph.request &&
                graph.activeRequest != lastActiveGraphRequest) {
                transportRestartRequired = false;
            } else if (transport.state == LiveTransportSnapshot::State::stopped &&
                       (lastTransportState != LiveTransportSnapshot::State::stopped ||
                        (transport.transportGeneration != lastTransportGeneration &&
                         graph.activeRequest == lastActiveGraphRequest &&
                         !transport.seekPending && !transport.graphPending &&
                         !workspacePlayIssued))) {
                transportRestartRequired = true;
            }
            if (transport.state == LiveTransportSnapshot::State::playing) {
                transportRestartRequired = false;
                workspacePlayIssued = false;
            }
            lastTransportState = transport.state;
            lastTransportGeneration = transport.transportGeneration;
            lastTransportSeekPending = transport.seekPending;
            lastActiveGraphRequest = graph.activeRequest;
        } catch (...) {}
    }

    bool pendingCaptureGuardsHold(LiveGraphStatus& graph, LiveTransportSnapshot& transport,
                                  QString& error) const {
        if (!captureRuntime || !host.session || !host.audioAvailable ||
            host.replacingOrShuttingDown || host.transportPending) {
            error = host.transportPending
                ? QStringLiteral("Studio 传输或工程切换仍在进行，录音准备已取消。")
                : QStringLiteral("音频输出或工程会话已关闭。");
            return false;
        }
        if (host.activeMidiTake || host.gestureActive || host.auditionOrBlind) {
            error = QStringLiteral("检测到相互冲突的录入、编辑或独立试听状态。");
            return false;
        }
        try {
            const SessionState state = host.session->state(host.client);
            graph = captureRuntime->graph_status();
            transport = captureRuntime->transport();
            if (state.projectId != captureProjectId || state.activeBranch != captureBranch ||
                state.headRevision != captureHead || host.epoch != captureEpoch ||
                host.sessionIdentity != captureSessionIdentity || state.dirty) {
                error = QStringLiteral("工程身份、分支、版本或编辑状态已变化，录音准备已取消。");
                return false;
            }
            if (!pendingCaptureProject ||
                (!pendingSeekIssued &&
                 (graph.activeRequest == 0 || graph.activeProjectId != captureProjectId ||
                  graph.activeBranch != captureBranch || graph.activeRevision != captureHead ||
                  transport.sampleRate != pendingCaptureProject->sampleRate))) {
                error = QStringLiteral("活动音频图或采样率已变化，录音准备已取消。");
                return false;
            }
            if (transport.loop) {
                error = QStringLiteral("播放循环已启用，录音准备已取消。");
                return false;
            }
            if (!pendingSeekIssued && (graph.compiling || transport.graphPending ||
                                       transport.seekPending || graph.activeRequest != graph.request)) {
                error = QStringLiteral("音频图在录音准备期间发生变化，请重新布防。");
                return false;
            }
            if (pendingSeekIssued && graph.request != pendingSeekRequest) {
                error = QStringLiteral("定位图请求已被替代，录音准备已取消。");
                return false;
            }
            if (pendingSeekIssued && !graph.compiling && graph.request != graph.activeRequest &&
                !graph.error.empty()) {
                error = QStringLiteral("录音起点定位图准备失败，输入来源尚未打开。");
                return false;
            }
        } catch (...) {
            error = QStringLiteral("无法确认录音准备期间的工程与音频图身份。");
            return false;
        }
        return true;
    }

    void cancelPendingCapture(QString message, bool isError) {
        if (!captureActive || captureBegun) return;
        if (pendingSeekIssued && captureRuntime) {
            const LiveGraphStatus graph = captureRuntime->graph_status();
            if (graph.request == pendingSeekRequest && graph.compiling)
                captureRuntime->cancel_pending_compile();
        }
        pendingCaptureRequest.reset();
        pendingCaptureProject.reset();
        pendingCaptureOptions = {};
        pendingSeekRequest = 0;
        pendingSeekIssued = false;
        captureRuntime = nullptr;
        captureActive = false;
        transportStart = TransportStart::none;
        if (isError) setRecordingPhase(QStringLiteral("error"), false, message, message);
        else setRecordingPhase(QStringLiteral("idle"), false, message);
    }

    void beginPreparedCapture() {
        if (!pendingCaptureRequest || !pendingCaptureProject || !captureRuntime) {
            cancelPendingCapture(QStringLiteral("录音准备状态已失效；没有打开输入来源。"), true);
            return;
        }
        SessionState state;
        Project currentProject;
        LiveGraphStatus graph;
        LiveTransportSnapshot transport;
        QString error;
        if (!capturePreflight(pendingCaptureOptions, state, currentProject, graph, transport, error) ||
            state.projectId != captureProjectId || state.activeBranch != captureBranch ||
            state.headRevision != captureHead || host.epoch != captureEpoch ||
            host.sessionIdentity != captureSessionIdentity ||
            transport.state == LiveTransportSnapshot::State::playing ||
            transport.timelineFrame != captureSeekFrame) {
            if (error.isEmpty()) error = QStringLiteral("定位后的工程或播放位置已变化，录音准备已取消。");
            cancelPendingCapture(error, true);
            return;
        }
        if (pendingSeekIssued && graph.activeRequest != pendingSeekRequest) {
            cancelPendingCapture(QStringLiteral("定位图尚未成为稳定活动图，输入来源尚未打开。"), true);
            return;
        }
        if (!validatePlacement(*pendingCaptureProject, *pendingCaptureRequest, error)) {
            cancelPendingCapture(error, true);
            return;
        }

        std::unique_ptr<AudioTakeStorage> storage;
        try {
            storage = make_audio_take_storage(host.session->projectRoot());
        } catch (...) {
            cancelPendingCapture(QStringLiteral("无法准备工程的私有录音存储区。"), true);
            return;
        }
        if (!storage) {
            cancelPendingCapture(QStringLiteral("无法准备工程的私有录音存储区。"), true);
            return;
        }
        captureProject.emplace(std::move(*pendingCaptureProject));
        pendingCaptureProject.reset();
        takeStorage = std::move(storage);
        pendingCaptureRequest->graphRequest = graph.activeRequest;
        captureGraphRequest = graph.activeRequest;
        std::string beginError;
        if (!captureRuntime->audio_capture().begin(*pendingCaptureRequest, *captureProject,
                                                    *takeStorage, beginError)) {
            captureProject.reset();
            takeStorage.reset();
            pendingCaptureRequest.reset();
            pendingCaptureOptions = {};
            pendingSeekRequest = 0;
            pendingSeekIssued = false;
            captureRuntime = nullptr;
            captureActive = false;
            transportStart = TransportStart::none;
            refreshTakeList();
            setRecordingFailure(QStringLiteral("无法启动所选输入来源；请检查来源并手动刷新后重试。"));
            return;
        }
        const LiveAudioCaptureRequest& request = *pendingCaptureRequest;
        captureBegun = true;
        captureTransportStarted = false;
        captureStopRequested = false;
        captureHasReport = false;
        transportStart = TransportStart::waitingForSource;
        captureStartFrame = request.take.startFrame;
        captureSeekFrame = transport.timelineFrame;
        captureProjectId = state.projectId;
        captureBranch = state.activeBranch;
        captureHead = state.headRevision;
        captureEpoch = host.epoch;
        capturePlayDeadline = Clock::time_point::max();
        pendingCaptureRequest.reset();
        pendingCaptureOptions = {};
        pendingSeekRequest = 0;
        pendingSeekIssued = false;
        setRecordingPhase(QStringLiteral("preparing"), true,
                          QStringLiteral("定位图已稳定，正在连接明确选择的输入来源；输入就绪前不会启动播放。"));
    }

    void advancePendingCapture() {
        if (!captureActive || captureBegun || !pendingCaptureRequest || !captureRuntime) return;
        observeTransportState();
        LiveGraphStatus graph;
        LiveTransportSnapshot transport;
        QString error;
        if (!pendingCaptureGuardsHold(graph, transport, error)) {
            cancelPendingCapture(error, true);
            return;
        }
        if (transportStart == TransportStart::waitingForPause) {
            if (transport.state == LiveTransportSnapshot::State::playing) {
                if (Clock::now() >= transportDeadline)
                    cancelPendingCapture(QStringLiteral("播放未能安全暂停，录音输入尚未打开。"), true);
                return;
            }
            transportStart = TransportStart::waitingForSeek;
        }
        if (transport.state == LiveTransportSnapshot::State::playing) {
            cancelPendingCapture(QStringLiteral("播放状态在录音定位期间发生变化，录音输入尚未打开。"), true);
            return;
        }
        if (!pendingSeekIssued) {
            captureSeekFrame = std::min(captureStartFrame, transport.timelineFrame);
            const bool needsSeek = transport.timelineFrame != captureSeekFrame ||
                                   transportRestartRequired;
            if (!needsSeek) {
                beginPreparedCapture();
                return;
            }
            if (!captureRuntime->seek(captureSeekFrame)) {
                cancelPendingCapture(QStringLiteral("无法安全定位到录音起点，输入来源尚未打开。"), true);
                return;
            }
            const LiveGraphStatus requested = captureRuntime->graph_status();
            if (requested.request == 0 || requested.request == requested.activeRequest) {
                cancelPendingCapture(QStringLiteral("音频图未接受录音起点定位，输入来源尚未打开。"), true);
                return;
            }
            pendingSeekRequest = requested.request;
            pendingSeekIssued = true;
            transportDeadline = Clock::now() + std::chrono::seconds(15);
            setRecordingPhase(QStringLiteral("preparing"), true,
                              QStringLiteral("正在准备录音起点的活动音频图；输入来源尚未打开。"));
            return;
        }
        if (graph.request != pendingSeekRequest) {
            cancelPendingCapture(QStringLiteral("录音起点定位被新的音频图请求取代，输入来源尚未打开。"), true);
            return;
        }
        if (Clock::now() >= transportDeadline) {
            cancelPendingCapture(QStringLiteral("录音起点定位超时，输入来源尚未打开。"), true);
            return;
        }
        if (graph.compiling || graph.activeRequest != graph.request ||
            transport.graphPending || transport.seekPending) {
            return;
        }
        if (graph.activeProjectId != captureProjectId || graph.activeBranch != captureBranch ||
            graph.activeRevision != captureHead) {
            cancelPendingCapture(QStringLiteral("定位后的活动音频图身份与录音工程不匹配。"), true);
            return;
        }
        if (!pendingCaptureProject || transport.sampleRate != pendingCaptureProject->sampleRate ||
            transport.timelineFrame != captureSeekFrame) {
            // Seek publication and its transport clock can settle on adjacent
            // owner ticks; the existing deadline bounds this wait before source open.
            return;
        }
        transportRestartRequired = false;
        beginPreparedCapture();
    }

    void setRecordingFailure(QString message) {
        captureActive = false;
        setRecordingPhase(QStringLiteral("error"), false, message, message);
    }

    void stopOwnedTransport() noexcept {
        if (captureTransportStarted && captureRuntime) {
            (void)captureRuntime->stop(false);
            captureTransportStarted = false;
            transportRestartRequired = true;
            workspacePlayIssued = false;
        }
    }

    void interruptCapture(AudioTakeReason reason) {
        if (!captureBegun || !captureRuntime) {
            if (captureActive)
                cancelPendingCapture(QStringLiteral("录音准备已中断；输入来源尚未打开。"), true);
            return;
        }
        captureRuntime->audio_capture().interrupt(reason);
        captureStopRequested = true;
        transportStart = TransportStart::none;
        stopOwnedTransport();
        setRecordingPhase(QStringLiteral("stopping"), true,
                          QStringLiteral("录音已中断，正在安全收尾并保留可恢复数据。"));
    }

    AudioTakeSummary summaryFromReport(const AudioTakeReport& report) const {
        AudioTakeSummary summary;
        summary.takeId = report.takeId;
        summary.projectId = report.projectId;
        summary.sessionIdentity = report.sessionIdentity;
        summary.sessionEpoch = report.sessionEpoch;
        summary.branch = report.branch;
        summary.expectedHead = report.expectedHead;
        summary.mode = report.mode;
        summary.requestedRange = report.requestedRange;
        summary.actualRange = report.actualRange;
        summary.state = report.state;
        summary.reason = report.reason;
        summary.sampleRate = report.sampleRate;
        summary.capturedFrames = report.capturedFrames;
        summary.droppedFrames = report.droppedFrames;
        summary.routes = report.routes;
        summary.gaps = report.gaps;
        summary.unknownResidual = report.unknownResidual;
        summary.residualFromFrame = report.residualFromFrame;
        // If the verified service listing is unavailable, require explicit partial
        // confirmation rather than claiming a complete take from an unverified report.
        summary.partial = true;
        summary.recovered = report.state == AudioTakeState::interrupted ||
                            (report.reason != AudioTakeReason::none &&
                             report.reason != AudioTakeReason::userStop &&
                             report.reason != AudioTakeReason::rangeComplete);
        return summary;
    }

    void finalizeCapture() {
        if (!captureBegun || !captureRuntime) return;
        stopOwnedTransport();
        try {
            lastCaptureReport = captureRuntime->audio_capture().drain();
            captureHasReport = true;
        } catch (...) {
            captureHasReport = false;
        }
        captureBegun = false;
        captureActive = false;
        captureRuntime = nullptr;
        transportStart = TransportStart::none;
        captureStopRequested = false;
        if (captureHasReport) {
            AudioTakeSummary completed = summaryFromReport(lastCaptureReport);
            auto existing = std::find_if(takeSummaries.begin(), takeSummaries.end(), [&](const auto& take) {
                return take.takeId == completed.takeId;
            });
            if (existing == takeSummaries.end()) takeSummaries.push_back(completed);
        }
        // The service's verified, path-free listing supplies authoritative partial/recovered flags.
        if (host.session && !host.replacingOrShuttingDown) refreshTakeList();
        else setTakeProjection();
        takeStorage.reset();
        captureProject.reset();
        if (captureHasReport && lastCaptureReport.state == AudioTakeState::finalized &&
            lastCaptureReport.reason == AudioTakeReason::rangeComplete) {
            setRecordingPhase(QStringLiteral("review"), false,
                              QStringLiteral("录音已完成，请检查区间、缺口和目标轨道后明确接受或丢弃。"));
        } else if (captureHasReport &&
                   (lastCaptureReport.capturedFrames != 0 || lastCaptureReport.unknownResidual ||
                    !lastCaptureReport.gaps.empty())) {
            setRecordingPhase(QStringLiteral("review"), false,
                              QStringLiteral("录音已安全收尾；这是待检查的部分录音，未自动接受。"));
        } else if (captureHasReport && lastCaptureReport.state == AudioTakeState::finalized) {
            setRecordingPhase(QStringLiteral("review"), false,
                              QStringLiteral("录音已停止，请检查并明确接受或丢弃。"));
        } else {
            setRecordingPhase(QStringLiteral("error"), false,
                              QStringLiteral("录音未能正常完成；请在恢复列表中检查是否有可保留数据。"),
                              QStringLiteral("录音中断，数据已安全收尾；没有自动接受。"));
        }
    }

    void startCapture(const QJsonObject& options, QString& error) {
        observeTransportState();
        if (captureActive || bakeBusy) {
            error = QStringLiteral("已有录音或音频处理正在进行。");
            return;
        }
        SessionState state;
        Project project;
        LiveGraphStatus graph;
        LiveTransportSnapshot transport;
        if (!capturePreflight(options, state, project, graph, transport, error)) return;

        const QString sourceSerial = options.value(QStringLiteral("source_serial")).toString();
        if (sourceSerial.isEmpty()) {
            error = QStringLiteral("请先手动刷新并选择一个音频输入来源。");
            return;
        }
        const auto sourceIndex = findSource(sourceSerial.toStdString());
        if (!sourceIndex) {
            error = QStringLiteral("所选来源已过期；请手动刷新来源并重新选择。");
            return;
        }
        const AudioInputSource& source = inputSources[*sourceIndex];
        if (source.serial.empty() || source.channel_count == 0 || source.channel_count > 64) {
            error = QStringLiteral("所选来源没有可用的物理输入通道。");
            return;
        }

        const QString modeText = options.value(QStringLiteral("mode")).toString();
        AudioTakeMode mode{};
        if (modeText == QStringLiteral("record")) mode = AudioTakeMode::record;
        else if (modeText == QStringLiteral("punch")) mode = AudioTakeMode::punch;
        else {
            error = QStringLiteral("录音模式无效。");
            return;
        }
        if (mode == AudioTakeMode::punch && !options.value(QStringLiteral("punch_confirmed")).toBool()) {
            error = QStringLiteral("补录会替换已有音频区间；请先明确确认。");
            return;
        }

        const auto start = unsignedOption(options, "start_frame");
        const auto end = unsignedOption(options, "end_frame");
        const auto placementDelay = unsignedOption(options, "placement_delay_frames", false);
        if (!start || !end || !placementDelay || *start >= *end) {
            error = QStringLiteral("录音必须使用有效的有限帧区间 [开始, 结束)。");
            return;
        }
        const QJsonValue routeValue = options.value(QStringLiteral("routes"));
        if (!routeValue.isArray() || routeValue.toArray().isEmpty() ||
            routeValue.toArray().size() > 64) {
            error = QStringLiteral("请至少为一个音频轨道明确设置输入通道路由。");
            return;
        }

        LiveAudioCaptureRequest request;
        request.take.takeId = QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString();
        request.take.projectId = state.projectId;
        request.take.sessionIdentity = host.sessionIdentity;
        request.take.branch = state.activeBranch;
        request.take.expectedHead = state.headRevision;
        request.take.sessionEpoch = host.epoch;
        request.take.sourceSerial = source.serial;
        request.take.mode = mode;
        request.take.startFrame = *start;
        request.take.endFrame = *end;
        request.take.sampleRate = project.sampleRate;
        request.take.sourceChannels = source.channel_count;
        request.take.placementDelayFrames = *placementDelay;
        request.graphRequest = 0; // Pinned only after the prepared seek graph is stable.
        std::vector<LiveAudioCaptureRoute> routes;
        routes.reserve(static_cast<std::size_t>(routeValue.toArray().size()));
        for (const QJsonValue& value : routeValue.toArray()) {
            if (!value.isObject()) {
                error = QStringLiteral("轨道路由格式无效。");
                return;
            }
            const QJsonObject route = value.toObject();
            const QString trackId = route.value(QStringLiteral("track_id")).toString();
            const QJsonValue leftValue = route.value(QStringLiteral("left"));
            const QJsonValue rightValue = route.value(QStringLiteral("right"));
            if (trackId.isEmpty() || !leftValue.isDouble() ||
                leftValue.toDouble() < 0.0 || leftValue.toDouble() >= source.channel_count ||
                std::floor(leftValue.toDouble()) != leftValue.toDouble()) {
                error = QStringLiteral("输入通道必须是所选来源中有效的物理通道索引。");
                return;
            }
            LiveAudioCaptureRoute mapped;
            mapped.trackId = trackId.toStdString();
            mapped.leftSourceChannel = static_cast<std::uint32_t>(leftValue.toDouble());
            if (!rightValue.isUndefined() && !rightValue.isNull()) {
                if (!rightValue.isDouble() || rightValue.toDouble() < 0.0 ||
                    rightValue.toDouble() >= source.channel_count ||
                    std::floor(rightValue.toDouble()) != rightValue.toDouble()) {
                    error = QStringLiteral("右声道必须是所选来源中有效的物理通道索引。");
                    return;
                }
                mapped.rightSourceChannel = static_cast<std::uint32_t>(rightValue.toDouble());
            }
            routes.push_back(std::move(mapped));
        }
        request.routes = std::move(routes);
        if (!validatePlacement(project, request, error)) return;

        // Freeze identities and the immutable project, but do not enumerate/open
        // the native input or allocate private take storage yet.
        pendingCaptureRequest.emplace(std::move(request));
        pendingCaptureProject.emplace(std::move(project));
        pendingCaptureOptions = options;
        captureRuntime = host.live;
        captureActive = true;
        captureBegun = false;
        captureTransportStarted = false;
        captureStopRequested = false;
        captureHasReport = false;
        captureStartFrame = *start;
        captureSeekFrame = 0;
        captureGraphRequest = 0;
        captureProjectId = state.projectId;
        captureBranch = state.activeBranch;
        captureHead = state.headRevision;
        captureSessionIdentity = host.sessionIdentity;
        captureEpoch = host.epoch;
        pendingSeekRequest = 0;
        pendingSeekIssued = false;
        transportStart = transport.state == LiveTransportSnapshot::State::playing
            ? TransportStart::waitingForPause : TransportStart::waitingForSeek;
        transportDeadline = Clock::now() + std::chrono::seconds(10);
        capturePlayDeadline = Clock::time_point::max();
        recordingProjection.insert(QStringLiteral("session_epoch"), decimal(host.epoch));
        recordingProjection.insert(QStringLiteral("start_frame"), decimal(*start));
        recordingProjection.insert(QStringLiteral("end_frame"), decimal(*end));
        setRecordingCounters(0, 0);
        setRecordingPhase(QStringLiteral("preparing"), true,
                          QStringLiteral("正在准备精确录音起点；输入来源尚未打开。"));
        if (transport.state == LiveTransportSnapshot::State::playing &&
            !host.live->pause()) {
            error = QStringLiteral("无法暂停当前播放以安全准备录音起点。");
            cancelPendingCapture(error, true);
        }
    }

    bool stopCapture(QString& error) {
        if (!captureActive) {
            error = QStringLiteral("当前没有正在进行的录音。");
            return false;
        }
        if (!captureBegun) {
            cancelPendingCapture(QStringLiteral("录音准备已取消；输入来源尚未打开。"), false);
            return true;
        }
        if (!captureRuntime || !captureRuntime->audio_capture().stop()) {
            interruptCapture(AudioTakeReason::outputUnavailable);
            return true;
        }
        captureStopRequested = true;
        transportStart = TransportStart::none;
        stopOwnedTransport();
        setRecordingPhase(QStringLiteral("stopping"), true,
                          QStringLiteral("正在停止并写完已捕获音频；请等待安全收尾。"));
        return true;
    }
    bool activeCaptureGuardsHold(QString& message) const {
        if (!captureRuntime || !host.session || !host.audioAvailable ||
            host.transportPending || host.replacingOrShuttingDown) {
            message = host.transportPending
                ? QStringLiteral("Studio 传输或工程切换仍在进行。")
                : QStringLiteral("音频输出或工程会话已关闭。");
            return false;
        }
        if (host.activeMidiTake || host.gestureActive || host.auditionOrBlind) {
            message = QStringLiteral("检测到相互冲突的录入、编辑或独立试听状态。");
            return false;
        }
        try {
            const SessionState state = host.session->state(host.client);
            const LiveGraphStatus graph = captureRuntime->graph_status();
            const LiveTransportSnapshot transport = captureRuntime->transport();
            if (state.projectId != captureProjectId || state.activeBranch != captureBranch ||
                state.headRevision != captureHead || host.epoch != captureEpoch ||
                host.sessionIdentity != captureSessionIdentity || state.dirty) {
                message = QStringLiteral("工程身份、分支、版本或编辑状态已变化。");
                return false;
            }
            if (graph.compiling || graph.activeRequest != captureGraphRequest ||
                graph.activeProjectId != captureProjectId || graph.activeBranch != captureBranch ||
                graph.activeRevision != captureHead || transport.graphPending || transport.seekPending ||
                transport.sampleRate == 0 || !captureProject ||
                transport.sampleRate != captureProject->sampleRate) {
                message = QStringLiteral("发声音频图或采样时钟已变化。");
                return false;
            }
            if (transport.loop) {
                message = QStringLiteral("播放循环已启用。");
                return false;
            }
        } catch (...) {
            message = QStringLiteral("无法确认当前工程或音频图身份。");
            return false;
        }
        return true;
    }

    void progressCaptureStart(const LiveAudioCaptureStatus& status) {
        if (!captureBegun || !captureRuntime || captureStopRequested ||
            transportStart != TransportStart::waitingForSource || !status.sourcePrimed) return;
        QString guardError;
        if (!activeCaptureGuardsHold(guardError)) {
            interruptCapture(AudioTakeReason::cancelled);
            return;
        }
        const LiveGraphStatus graph = captureRuntime->graph_status();
        const LiveTransportSnapshot transport = captureRuntime->transport();
        if (graph.activeRequest != captureGraphRequest || graph.request != graph.activeRequest ||
            graph.compiling || transport.graphPending || transport.seekPending ||
            transport.state == LiveTransportSnapshot::State::playing) {
            interruptCapture(AudioTakeReason::clockMismatch);
            return;
        }
        if (!captureRuntime->play()) {
            interruptCapture(AudioTakeReason::outputUnavailable);
            return;
        }
        captureTransportStarted = true;
        workspacePlayIssued = true;
        transportStart = TransportStart::none;
        capturePlayDeadline = Clock::now() + std::chrono::seconds(10);
        const LiveGraphStatus afterGraph = captureRuntime->graph_status();
        const LiveTransportSnapshot afterTransport = captureRuntime->transport();
        if (afterGraph.activeRequest != captureGraphRequest ||
            afterGraph.request != captureGraphRequest || afterGraph.compiling ||
            afterTransport.graphPending || afterTransport.seekPending) {
            interruptCapture(AudioTakeReason::clockMismatch);
            return;
        }
        setRecordingPhase(QStringLiteral("priming"), true,
                          QStringLiteral("输入已就绪，等待真实播放时钟确认。"));
    }

    void updateCapture() {
        if (!captureActive) return;
        observeTransportState();
        if (!captureBegun) {
            advancePendingCapture();
            return;
        }
        if (!captureRuntime) return;
        QString guardError;
        if (!captureStopRequested && !activeCaptureGuardsHold(guardError)) {
            interruptCapture(guardError.contains(QStringLiteral("时钟"))
                ? AudioTakeReason::clockMismatch : AudioTakeReason::cancelled);
        }
        LiveAudioCaptureStatus status;
        try {
            status = captureRuntime->audio_capture().poll();
        } catch (...) {
            interruptCapture(AudioTakeReason::writerFailure);
            return;
        }
        if (!captureStopRequested) progressCaptureStart(status);
        const AudioTakeReport& report = status.take;
        if (!report.takeId.empty()) {
            setRecordingCounters(report.capturedFrames, report.droppedFrames);
            recordingProjection.insert(QStringLiteral("start_frame"), decimal(report.requestedRange.startFrame));
            recordingProjection.insert(QStringLiteral("end_frame"), decimal(report.requestedRange.endFrame));
        }
        if (captureStopRequested) {
            setRecordingPhase(QStringLiteral("stopping"), true,
                              QStringLiteral("正在安全收尾并保留已捕获数据。"));
        } else if (status.waitingFor == LiveAudioCaptureWait::source ||
                   (status.state == LiveAudioCaptureState::connecting && !status.sourcePrimed)) {
            setRecordingPhase(QStringLiteral("priming"), true,
                              QStringLiteral("正在等待所选输入来源稳定；不会自动切换来源。"));
        } else if (status.waitingFor == LiveAudioCaptureWait::transport ||
                   status.state == LiveAudioCaptureState::waitingForTransport) {
            setRecordingPhase(QStringLiteral("priming"), true,
                              QStringLiteral("输入已就绪，等待真实播放时钟确认。"));
            if (captureTransportStarted && !status.transportObserved &&
                Clock::now() >= capturePlayDeadline)
                interruptCapture(AudioTakeReason::outputUnavailable);
        } else if (status.state == LiveAudioCaptureState::recording) {
            setRecordingPhase(QStringLiteral("recording"), true,
                              QStringLiteral("正在录音；输入数据写入工程私有暂存区。"));
        } else if (status.state == LiveAudioCaptureState::stopping) {
            setRecordingPhase(QStringLiteral("stopping"), true,
                              QStringLiteral("正在写完已捕获音频并核对缺口。"));
        }
        if (status.state == LiveAudioCaptureState::complete ||
            status.state == LiveAudioCaptureState::interrupted ||
            status.state == LiveAudioCaptureState::failed) {
            if (status.state == LiveAudioCaptureState::complete) stopOwnedTransport();
            finalizeCapture();
        }
    }


    void refreshRecipe(std::string_view clipId) {
        if (!host.session || clipId.empty() || host.replacingOrShuttingDown) {
            selectedBakeClip.clear();
            bakeRecipe = defaultRecipe();
            bakeProjection.insert(QStringLiteral("restore_available"), false);
            recipeBranch.clear();
            recipeHead.clear();
            recipeEpoch = host.epoch;
            syncBakeProjection();
            return;
        }
        try {
            const SessionState state = host.session->state(host.client);
            const Project project = host.session->snapshot(host.client, state.activeBranch, state.headRevision);
            const auto clipIt = std::find_if(project.clips.begin(), project.clips.end(), [&](const Clip& clip) {
                return clip.id == clipId;
            });
            selectedBakeClip = qs(clipId);
            std::uint64_t sourceFrames{};
            std::uint64_t targetFrames{};
            double targetQn{};
            QString mode = QStringLiteral("ratio");
            bool stale = false;
            bool restore = false;

            if (clipIt != project.clips.end()) {
                const auto provenance = read_elastic_edit_provenance(*clipIt);
                if (provenance) {
                    sourceFrames = provenance->sourceProjectFrames;
                    if (provenance->targetEndFrame >= provenance->targetStartFrame)
                        targetFrames = provenance->targetEndFrame - provenance->targetStartFrame;
                    mode = elasticModeName(provenance->mode);
                    if (provenance->targetQn)
                        targetQn = static_cast<double>(provenance->targetQn->quarterNotes());
                    const auto recipeStale = elastic_edit_recipe_is_stale(project, *clipIt);
                    stale = !recipeStale || *recipeStale;
                    restore = true;
                } else if (hasElasticProvenance(*clipIt)) {
                    // Unknown or malformed persisted provenance fails closed.
                    stale = true;
                } else {
                    ElasticEditRequest request;
                    request.branch = state.activeBranch;
                    request.expectedHead = state.headRevision;
                    request.clipId = std::string(clipId);
                    request.mode = ElasticEditMode::durationRatio;
                    request.durationRatio = 1.0;
                    const auto plan = plan_elastic_edit(project, request);
                    if (plan) {
                        sourceFrames = plan->sourceProjectFrames;
                        targetFrames = plan->targetEndFrame - plan->targetStartFrame;
                        targetQn = static_cast<double>((plan->endQn - plan->startQn).quarterNotes());
                    } else {
                        stale = true;
                    }
                }
            } else {
                stale = true;
            }

            bakeRecipe = {
                {QStringLiteral("mode"), mode},
                {QStringLiteral("source_frames"), decimal(sourceFrames)},
                {QStringLiteral("target_frames"), decimal(targetFrames)},
                {QStringLiteral("target_qn"), targetQn},
                {QStringLiteral("stale"), stale}};
            bakeProjection.insert(QStringLiteral("restore_available"), restore);
            recipeBranch = state.activeBranch;
            recipeHead = state.headRevision;
            recipeEpoch = host.epoch;
            syncBakeProjection();
        } catch (...) {
            selectedBakeClip = qs(clipId);
            bakeRecipe = defaultRecipe();
            bakeRecipe.insert(QStringLiteral("stale"), true);
            bakeProjection.insert(QStringLiteral("restore_available"), false);
            syncBakeProjection();
        }
    }

    bool bakeGuardsHold(QString& error) const {
        if (!host.session || !host.client.trustedUser || host.replacingOrShuttingDown) {
            error = QStringLiteral("没有可用的本地工程会话。");
            return false;
        }
        if (captureActive || host.activeMidiTake || host.gestureActive || host.auditionOrBlind) {
            error = QStringLiteral("录音、MIDI 录入、编辑手势或独立试听期间不能处理音频片段。");
            return false;
        }
        return true;
    }

    bool bakePin(const QJsonObject& options, SessionState& state, QString& error) const {
        if (!bakeGuardsHold(error) || !currentState(state, error) || !pinned(options, host, state, error)) return false;
        if (state.dirty) {
            error = QStringLiteral("请先结束当前编辑手势，再处理音频片段。");
            return false;
        }
        return true;
    }

    void setBakeFailure(QString message) {
        bakeError = std::move(message);
        bakeStatus = bakeError;
        bakeBusy = false;
        bakeCancelRequested = false;
        syncBakeProjection();
    }

    void cancelBake(bool wait) {
        if (bakeThread.joinable()) {
            bakeCancelRequested = true;
            bakeThread.request_stop();
            if (wait) bakeThread.join();
        }
        if (wait) {
            bakeCompletion.reset();
            bakeBusy = false;
            bakeCancelRequested = false;
        }
        syncBakeProjection();
    }

    void startBake(const QJsonObject& options, QString& error) {
        if (bakeBusy || captureActive) {
            error = QStringLiteral("已有录音或音频处理正在进行。");
            return;
        }
        SessionState state;
        if (!bakePin(options, state, error)) return;
        const QString clipId = options.value(QStringLiteral("clip_id")).toString();
        if (clipId.isEmpty()) {
            error = QStringLiteral("请先选择一个音频片段。");
            return;
        }
        const QString mode = options.value(QStringLiteral("mode")).toString();
        ElasticEditRequest request;
        request.branch = state.activeBranch;
        request.expectedHead = state.headRevision;
        request.clipId = clipId.toStdString();
        if (mode == QStringLiteral("ratio")) {
            const QJsonValue ratio = options.value(QStringLiteral("ratio"));
            if (!ratio.isDouble() || !std::isfinite(ratio.toDouble()) || ratio.toDouble() <= 0.0) {
                error = QStringLiteral("时长倍率必须是大于零的有限数值。");
                return;
            }
            request.mode = ElasticEditMode::durationRatio;
            request.durationRatio = ratio.toDouble();
        } else if (mode == QStringLiteral("frames")) {
            const auto frames = unsignedOption(options, "target_frames");
            if (!frames || *frames == 0) {
                error = QStringLiteral("目标帧数必须是大于零的十进制整数。");
                return;
            }
            request.mode = ElasticEditMode::fixedDuration;
            request.fixedDurationFrames = *frames;
        } else if (mode == QStringLiteral("beats")) {
            const QJsonValue qn = options.value(QStringLiteral("target_qn"));
            if (!qn.isDouble()) {
                error = QStringLiteral("目标拍数必须是大于零的有限数值。");
                return;
            }
            const auto musicalDuration = musicalTimeFromDouble(qn.toDouble());
            if (!musicalDuration) {
                error = QStringLiteral("目标拍数必须是大于零的有限数值。");
                return;
            }
            request.mode = ElasticEditMode::musicalDuration;
            request.musicalDuration = *musicalDuration;
        } else {
            error = QStringLiteral("时间拉伸模式无效。");
            return;
        }

        Project snapshot;
        std::filesystem::path managedRoot;
        try {
            snapshot = host.session->snapshot(host.client, state.activeBranch, state.headRevision);
            managedRoot = host.session->projectRoot();
        } catch (...) {
            error = QStringLiteral("无法冻结当前工程快照。");
            return;
        }
        if (snapshot.id != state.projectId || snapshot.revisionId != state.headRevision) {
            error = QStringLiteral("工程版本已变化，请刷新后重试。");
            return;
        }
        const auto plan = plan_elastic_edit(snapshot, request);
        if (!plan) {
            error = localizedBakeError(qs(plan.error().code));
            return;
        }
        selectedBakeClip = clipId;
        refreshRecipe(clipId.toStdString());
        bakeClipId = clipId;
        bakeKind = QStringLiteral("stretch");
        bakeStatus = QStringLiteral("正在准备不可变工程快照并启动后台处理。 ");
        bakeError.clear();
        bakeBusy = true;
        bakeCancelRequested = false;
        bakeStale = false;
        bakeBranch = state.activeBranch;
        bakeHead = state.headRevision;
        bakeProjectId = state.projectId;
        bakeSessionIdentity = host.sessionIdentity;
        bakeEpoch = host.epoch;
        recipeBranch = state.activeBranch;
        recipeHead = state.headRevision;
        recipeEpoch = host.epoch;
        auto completion = std::make_shared<BakeCompletion>();
        bakeCompletion = completion;
        if (bakeThread.joinable()) bakeThread.join();
        bakeThread = std::jthread([completion,
                                   project = std::move(snapshot),
                                   root = std::move(managedRoot),
                                   request = std::move(request)](std::stop_token stop) mutable {
            ElasticEditResult result = std::unexpected(ElasticEditError{"PREPARE_FAILED", ""});
            try {
                result = prepare_elastic_edit(project, root, request, stop);
            } catch (...) {
                result = std::unexpected(ElasticEditError{"PREPARE_FAILED", ""});
            }
            std::lock_guard lock(completion->mutex);
            completion->result.emplace(std::move(result));
            completion->done = true;
        });
        syncBakeProjection();
    }


    void pollBake() {
        if (!bakeBusy || !bakeCompletion) return;
        if (!bakeStale) {
            try {
                const SessionState state = host.session->state(host.client);
                if (host.epoch != bakeEpoch || host.sessionIdentity != bakeSessionIdentity ||
                    state.projectId != bakeProjectId || state.activeBranch != bakeBranch ||
                    state.headRevision != bakeHead || state.dirty ||
                    host.replacingOrShuttingDown || host.gestureActive ||
                    host.auditionOrBlind || captureActive) {
                    bakeStale = true;
                    bakeThread.request_stop();
                    bakeCancelRequested = true;
                }
            } catch (...) {
                bakeStale = true;
                bakeThread.request_stop();
                bakeCancelRequested = true;
            }
        }
        std::optional<ElasticEditResult> completed;
        {
            std::lock_guard lock(bakeCompletion->mutex);
            if (!bakeCompletion->done) {
                syncBakeProjection();
                return;
            }
            completed = std::move(bakeCompletion->result);
        }
        if (bakeThread.joinable()) bakeThread.join();
        bakeCompletion.reset();
        const bool cancelled = bakeCancelRequested;
        bakeBusy = false;
        bakeCancelRequested = false;
        if (bakeStale) {
            bakeError = QStringLiteral("工程版本或会话已变化，已丢弃过期处理结果。");
            bakeStatus = bakeError;
            syncBakeProjection();
            return;
        }
        if (cancelled) {
            bakeStatus = QStringLiteral("处理已取消；原始素材保持不变。");
            bakeError.clear();
            syncBakeProjection();
            return;
        }
        if (!completed || !*completed) {
            const QString code = completed && !*completed ? qs(completed->error().code) : QStringLiteral("PREPARE_FAILED");
            setBakeFailure(localizedBakeError(code));
            return;
        }
        QString guardError;
        SessionState state;
        if (!bakeGuardsHold(guardError) || !currentState(state, guardError) ||
            state.projectId != bakeProjectId || state.activeBranch != bakeBranch ||
            state.headRevision != bakeHead || host.epoch != bakeEpoch ||
            host.sessionIdentity != bakeSessionIdentity) {
            bakeStale = true;
            setBakeFailure(QStringLiteral("工程版本或会话已变化，未发布过期处理结果。"));
            return;
        }
        SessionResult committed;
        try {
            committed = host.session->commitElasticEdit(host.client, **completed);
        } catch (...) {
            setBakeFailure(QStringLiteral("音频处理结果无法安全提交；工程未更改。"));
            return;
        }
        if (!committed.ok) {
            setBakeFailure(localizedBakeError(qs(committed.code)));
            return;
        }
        const bool changed = !committed.revisionId.empty() && committed.revisionId != bakeHead;
        tickProjectChanged = changed;
        bakeStatus = changed ? QStringLiteral("时间拉伸已提交；原始音频仍可恢复。")
                             : QStringLiteral("所选片段已符合目标时长；未创建重复版本。");
        bakeError.clear();
        if (!selectedBakeClip.isEmpty())
            refreshRecipe(selectedBakeClip.toStdString());
        else {
            bakeRecipe = defaultRecipe();
            bakeProjection.insert(QStringLiteral("restore_available"), false);
        }
        syncBakeProjection();
    }


    void markRecipeStaleIfNeeded() {
        if (selectedBakeClip.isEmpty() || !host.session || bakeBusy ||
            host.replacingOrShuttingDown) return;
        try {
            const SessionState state = host.session->state(host.client);
            const bool contextChanged = host.epoch != recipeEpoch ||
                                        state.activeBranch != recipeBranch ||
                                        state.headRevision != recipeHead;
            if (!contextChanged) return;

            // Branch/head only pin the projection snapshot. Recompute semantic
            // staleness from committed provenance; unrelated revisions must not
            // hide a stale persisted tempo-knot recipe.
            recipeBranch = state.activeBranch;
            recipeHead = state.headRevision;
            recipeEpoch = host.epoch;
            refreshRecipe(selectedBakeClip.toStdString());
        } catch (...) {
            // Preserve the last semantic stale result if context cannot be read.
        }
    }

    bool dispatchRecording(const QString& action, const QJsonObject& options,
                           bool& projectChanged, QString& error) {
        if (action == QStringLiteral("refreshSources")) {
            refreshSources();
            return true;
        }
        if (action == QStringLiteral("refreshTakes")) {
            if (captureActive) {
                error = QStringLiteral("录音进行中，待检查列表会在安全收尾后刷新。");
                return false;
            }
            refreshTakeList();
            return true;
        }
        if (action == QStringLiteral("start")) {
            startCapture(options, error);
            return error.isEmpty();
        }
        if (action == QStringLiteral("stop")) {
            return stopCapture(error);
        }
        if (action == QStringLiteral("accept")) {
            if (captureActive) {
                error = QStringLiteral("录音进行中，不能同时接受或丢弃其他录音。");
                return false;
            }
            if (host.activeMidiTake || host.gestureActive || host.auditionOrBlind) {
                error = QStringLiteral("请先结束 MIDI 录入、编辑手势或独立试听，再处理录音。");
                return false;
            }
            SessionState state;
            if (!validateActionPin(options, state, error)) return false;
            const QString takeId = options.value(QStringLiteral("take_id")).toString();
            auto found = std::find_if(takeSummaries.begin(), takeSummaries.end(), [&](const auto& item) {
                return item.takeId == takeId.toStdString();
            });
            if (takeId.isEmpty() || found == takeSummaries.end() ||
                found->projectId != state.projectId || found->branch != state.activeBranch ||
                found->expectedHead != state.headRevision) {
                error = QStringLiteral("录音检查项已过期或不属于当前工程版本；请刷新恢复列表。");
                return false;
            }
            const bool requiresRecoveredConfirmation =
                found->recovered || found->sessionIdentity != host.sessionIdentity ||
                found->sessionEpoch != host.epoch;
            const bool acceptPartial = options.value(QStringLiteral("accept_partial")).toBool();
            const bool acceptRecovered = options.value(QStringLiteral("accept_recovered")).toBool();
            if (found->partial && !acceptPartial) {
                error = QStringLiteral("部分录音需要再次明确确认后才能接受。");
                return false;
            }
            if (requiresRecoveredConfirmation && !acceptRecovered) {
                error = QStringLiteral("恢复得到的录音需要再次明确确认后才能接受。");
                return false;
            }
            AudioTakeAcceptance request;
            request.takeId = found->takeId;
            request.projectId = found->projectId;
            request.sessionIdentity = found->sessionIdentity;
            request.sessionEpoch = found->sessionEpoch;
            request.branch = found->branch;
            request.expectedHead = state.headRevision;
            request.acceptPartial = acceptPartial;
            request.acceptRecovered = acceptRecovered;
            const std::string oldHead = state.headRevision;
            SessionResult result;
            try { result = host.session->acceptAudioTake(host.client, request); }
            catch (...) {
                error = QStringLiteral("录音无法安全提交；原始录音仍保留供检查。");
                return false;
            }
            if (!result.ok) {
                error = recordingError(qs(result.code));
                return false;
            }
            projectChanged = !result.revisionId.empty() && result.revisionId != oldHead;
            refreshTakeList();
            setRecordingPhase(QStringLiteral("review"), false,
                              QStringLiteral("录音已明确接受并提交为一个工程操作。"));
            return true;
        }
        if (action == QStringLiteral("discard")) {
            if (captureActive) {
                error = QStringLiteral("录音进行中，不能同时接受或丢弃其他录音。");
                return false;
            }
            if (host.activeMidiTake || host.gestureActive || host.auditionOrBlind) {
                error = QStringLiteral("请先结束 MIDI 录入、编辑手势或独立试听，再处理录音。");
                return false;
            }
            SessionState state;
            if (!validateActionPin(options, state, error)) return false;
            if (!options.value(QStringLiteral("confirmed")).toBool()) {
                error = QStringLiteral("丢弃录音前必须明确确认。");
                return false;
            }
            const QString takeId = options.value(QStringLiteral("take_id")).toString();
            auto found = std::find_if(takeSummaries.begin(), takeSummaries.end(), [&](const auto& item) {
                return item.takeId == takeId.toStdString();
            });
            if (takeId.isEmpty() || found == takeSummaries.end() ||
                found->projectId != state.projectId || found->branch != state.activeBranch) {
                error = QStringLiteral("录音检查项已过期；请刷新恢复列表。");
                return false;
            }
            AudioTakeDiscard request{found->takeId, found->projectId, found->sessionIdentity,
                                    found->sessionEpoch, found->branch, state.headRevision,
                                    found->expectedHead};
            SessionResult result;
            try { result = host.session->discardAudioTake(host.client, request); }
            catch (...) {
                error = QStringLiteral("无法安全丢弃此录音。");
                return false;
            }
            if (!result.ok) {
                error = recordingError(qs(result.code));
                return false;
            }
            refreshTakeList();
            setRecordingPhase(QStringLiteral("review"), false,
                              QStringLiteral("已明确丢弃所选录音。"));
            return true;
        }
        error = QStringLiteral("未知的录音操作。");
        return false;
    }

    bool dispatchBake(const QString& action, const QJsonObject& options,
                      bool& projectChanged, QString& error) {
        if (action == QStringLiteral("cancel")) {
            if (!bakeBusy || !bakeThread.joinable()) {
                error = QStringLiteral("当前没有可取消的时间拉伸任务。");
                return false;
            }
            const QString jobId = options.value(QStringLiteral("job_clip_id")).toString();
            const QString clipId = options.value(QStringLiteral("clip_id")).toString();
            if ((!jobId.isEmpty() && jobId != bakeClipId) ||
                (jobId.isEmpty() && !clipId.isEmpty() && clipId != bakeClipId)) {
                error = QStringLiteral("取消请求与正在处理的片段不匹配；未取消任何任务。");
                return false;
            }
            bakeCancelRequested = true;
            bakeThread.request_stop();
            bakeStatus = QStringLiteral("正在取消后台处理；完成前不会发布结果。");
            syncBakeProjection();
            return true;
        }
        if (action == QStringLiteral("refresh")) {
            SessionState state;
            if (!currentState(state, error)) return false;
            const QString clipId = options.value(QStringLiteral("clip_id")).toString();
            if (clipId.isEmpty()) {
                refreshRecipe({});
                return true;
            }
            refreshRecipe(clipId.toStdString());
            return true;
        }
        if (action == QStringLiteral("stretch")) {
            startBake(options, error);
            return error.isEmpty();
        }
        if (action == QStringLiteral("restore")) {
            if (bakeBusy || captureActive) {
                error = QStringLiteral("录音或时间拉伸期间不能恢复片段。");
                return false;
            }
            SessionState state;
            if (!bakePin(options, state, error)) return false;
            const QString clipId = options.value(QStringLiteral("clip_id")).toString();
            if (clipId.isEmpty()) {
                error = QStringLiteral("请先选择要恢复的音频片段。");
                return false;
            }
            const Project project = host.session->snapshot(host.client, state.activeBranch, state.headRevision);
            const auto clip = std::find_if(project.clips.begin(), project.clips.end(), [&](const Clip& item) {
                return item.id == clipId.toStdString();
            });
            if (clip == project.clips.end() || !read_elastic_edit_provenance(*clip)) {
                error = QStringLiteral("所选片段没有可恢复的原始音频版本。");
                return false;
            }
            RestoreElasticEditRequest request;
            request.branch = state.activeBranch;
            request.expectedHead = state.headRevision;
            request.clipId = clipId.toStdString();
            SessionResult result;
            try { result = host.session->restoreElasticSource(host.client, request); }
            catch (...) {
                error = QStringLiteral("无法安全恢复原始音频；工程未更改。");
                return false;
            }
            if (!result.ok) {
                error = localizedBakeError(qs(result.code));
                return false;
            }
            projectChanged = !result.revisionId.empty() && result.revisionId != state.headRevision;
            bakeClipId = clipId;
            selectedBakeClip = clipId;
            bakeKind = QStringLiteral("restore");
            bakeStatus = QStringLiteral("原始音频已恢复；没有重新运行处理器。");
            bakeError.clear();
            refreshRecipe(clipId.toStdString());
            return true;
        }
        error = QStringLiteral("未知的音频处理操作。");
        return false;
    }

    void clearForReset() {
        cancelBake(true);
        if (captureActive && !captureBegun)
            cancelPendingCapture(QStringLiteral("工程切换；录音准备已取消，输入来源尚未打开。"), false);
        if (captureBegun && captureRuntime) {
            interruptCapture(AudioTakeReason::cancelled);
            try { lastCaptureReport = captureRuntime->audio_capture().drain(); } catch (...) {}
        }
        captureBegun = false;
        captureActive = false;
        captureRuntime = nullptr;
        pendingCaptureRequest.reset();
        pendingCaptureProject.reset();
        pendingCaptureOptions = {};
        takeStorage.reset();
        captureProject.reset();
        captureTransportStarted = false;
        captureStopRequested = false;
        transportStart = TransportStart::none;
        pendingSeekRequest = 0;
        pendingSeekIssued = false;
        captureSessionIdentity.clear();
        transportRestartRequired = false;
        transportTrackerInitialized = false;
        inputSources.clear();
        sourceProjection = {};
        takeSummaries.clear();
        takeDiagnostics.clear();
        takeListProjectId.clear();
        takeListBranch.clear();
        takeProjection = {};
        diagnosticsProjection = {};
        selectedBakeClip.clear();
        recipeBranch.clear();
        recipeHead.clear();
        recipeEpoch = 0;
        bakeRecipe = defaultRecipe();
        bakeClipId.clear();
        bakeKind.clear();
        bakeStatus = QStringLiteral("就绪");
        bakeError.clear();
        bakeStale = false;
        recordingProjection = {};
        syncRecordingProjection();
        syncBakeProjection();
    }
};

AudioWorkspace::AudioWorkspace() : impl_(std::make_unique<Impl>()) {
    impl_->syncRecordingProjection();
    impl_->syncBakeProjection();
}

AudioWorkspace::~AudioWorkspace() {
    if (!impl_) return;
    try { close(); } catch (...) {}
}

void AudioWorkspace::attach(AudioWorkspaceHostContext host) {
    if (!impl_->attached) impl_->ownerThread = std::this_thread::get_id();
    else impl_->requireOwner();
    impl_->clearForReset();
    impl_->host = std::move(host);
    impl_->observeTransportState();
    impl_->attached = true;
    impl_->closed = false;
    impl_->rubberBandAvailable = ::access("/usr/bin/rubberband", X_OK) == 0;
    impl_->syncBakeProjection();
    impl_->refreshTakeList();
}

void AudioWorkspace::reset(AudioWorkspaceHostContext host) {
    if (!impl_->attached) impl_->ownerThread = std::this_thread::get_id();
    else impl_->requireOwner();
    impl_->clearForReset();
    impl_->host = std::move(host);
    impl_->attached = true;
    impl_->observeTransportState();
    impl_->closed = false;
    impl_->rubberBandAvailable = ::access("/usr/bin/rubberband", X_OK) == 0;
    impl_->syncBakeProjection();
    impl_->refreshTakeList();
}

void AudioWorkspace::updateHostContext(AudioWorkspaceHostContext host) {
    if (!impl_->attached) {
        attach(std::move(host));
        return;
    }
    impl_->requireOwner();
    if (!sameMount(impl_->host, host)) {
        reset(std::move(host));
        return;
    }
    impl_->host = std::move(host);
    impl_->observeTransportState();
    if (impl_->host.replacingOrShuttingDown) {
        if (impl_->captureActive) {
            if (impl_->captureBegun)
                impl_->interruptCapture(AudioTakeReason::cancelled);
            else
                impl_->cancelPendingCapture(
                    QStringLiteral("工程正在关闭或切换；录音准备已取消，输入来源未打开。"), true);
        }
        if (impl_->bakeBusy && impl_->bakeThread.joinable()) {
            impl_->bakeStale = true;
            impl_->bakeThread.request_stop();
            impl_->bakeCancelRequested = true;
        }
    }
    impl_->refreshTakeListIfBranchChanged();
}

AudioWorkspaceResult AudioWorkspace::dispatch(const QString& action, const QJsonObject& options) {
    impl_->requireOwner();
    if (impl_->closed || !impl_->attached) {
        return {false, false, false, QStringLiteral("音频工作区尚未连接到 Studio 会话。")};
    }
    const QJsonObject oldRecording = impl_->recordingProjection;
    const QJsonObject oldBake = impl_->bakeProjection;
    bool projectChanged = false;
    QString error;
    bool accepted = false;
    if (action.startsWith(QStringLiteral("recording."))) {
        accepted = impl_->dispatchRecording(action.mid(10), options, projectChanged, error);
    } else if (action.startsWith(QStringLiteral("bake."))) {
        accepted = impl_->dispatchBake(action.mid(5), options, projectChanged, error);
    } else {
        error = QStringLiteral("未知的 Studio 音频操作。");
    }
    if (!error.isEmpty()) {
        if (action.startsWith(QStringLiteral("recording."))) {
            if (impl_->captureActive) {
                impl_->recordingProjection.insert(QStringLiteral("message"), error);
                impl_->recordingProjection.insert(QStringLiteral("error"), error);
                impl_->syncRecordingProjection();
            } else {
                impl_->setRecordingPhase(QStringLiteral("error"), false, error, error);
            }
        } else {
            if (impl_->bakeBusy) {
                impl_->bakeError = error;
                impl_->bakeStatus = error;
                impl_->syncBakeProjection();
            } else {
                impl_->setBakeFailure(error);
            }
        }
    }
    impl_->syncRecordingProjection();
    impl_->syncBakeProjection();
    return {accepted, projectChanged,
            oldRecording != impl_->recordingProjection || oldBake != impl_->bakeProjection,
            error};
}

AudioWorkspaceResult AudioWorkspace::tick() {
    impl_->requireOwner();
    if (impl_->closed || !impl_->attached) {
        return {false, false, false, QStringLiteral("音频工作区尚未连接到 Studio 会话。")};
    }
    const QJsonObject oldRecording = impl_->recordingProjection;
    const QJsonObject oldBake = impl_->bakeProjection;
    impl_->tickProjectChanged = false;
    impl_->updateCapture();
    impl_->pollBake();
    impl_->markRecipeStaleIfNeeded();
    impl_->syncRecordingProjection();
    impl_->syncBakeProjection();
    return {true, impl_->tickProjectChanged,
            oldRecording != impl_->recordingProjection || oldBake != impl_->bakeProjection,
            {}};
}

void AudioWorkspace::close() {
    if (!impl_->attached || impl_->closed) return;
    impl_->requireOwner();
    if (impl_->captureActive && !impl_->captureBegun) {
        impl_->cancelPendingCapture(QStringLiteral("Studio 正在关闭；录音准备已取消，输入来源未打开。"), false);
    } else if (impl_->captureBegun && impl_->captureRuntime) {
        impl_->interruptCapture(AudioTakeReason::cancelled);
        impl_->finalizeCapture();
    }
    impl_->cancelBake(true);
    impl_->closed = true;
    impl_->host = {};
    impl_->syncRecordingProjection();
    impl_->syncBakeProjection();
}

QJsonObject AudioWorkspace::audioRecording() const {
    impl_->requireOwner();
    return impl_->recordingProjection;
}

QJsonObject AudioWorkspace::audioBake() const {
    impl_->requireOwner();
    return impl_->bakeProjection;
}

} // namespace divisi::desktop
