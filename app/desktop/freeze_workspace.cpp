#include "freeze_workspace.hpp"

#include <divisi/freeze_edit.hpp>

#include <QByteArray>
#include <QJsonValue>

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

namespace divisi::desktop {
namespace {

constexpr std::uint64_t kDefaultTailSeconds = 2;
constexpr std::uint64_t kMaximumTailSeconds = 30;
constexpr std::uint64_t kMaximumFreezeTailFrames = 10'000'000;
constexpr std::uint64_t kFreezeSeed = 0xD1A1515EEDULL;

QString qs(std::string_view value) {
    return QString::fromUtf8(value.data(), static_cast<qsizetype>(value.size()));
}

std::string utf8(const QString& value) {
    const QByteArray bytes = value.toUtf8();
    return std::string(bytes.constData(), static_cast<std::size_t>(bytes.size()));
}

std::optional<std::uint64_t> unsignedString(const QJsonValue& value) {
    if (!value.isString()) return std::nullopt;
    const QByteArray bytes = value.toString().toLatin1();
    if (bytes.isEmpty()) return std::nullopt;
    std::uint64_t result{};
    const char* const begin = bytes.constData();
    const char* const end = begin + bytes.size();
    const auto parsed = std::from_chars(begin, end, result, 10);
    if (parsed.ec != std::errc{} || parsed.ptr != end) return std::nullopt;
    return result;
}

std::optional<std::uint64_t> unsignedOption(const QJsonObject& options,
                                            const QString& key) {
    return unsignedString(options.value(key));
}

bool hasPinFields(const QJsonObject& options) {
    return options.contains(QStringLiteral("project_epoch")) ||
           options.contains(QStringLiteral("branch")) ||
           options.contains(QStringLiteral("expected_head")) ||
           options.contains(QStringLiteral("track_id"));
}

QString freezeError(const divisi::FreezeEditError& error) {
    using Code = divisi::FreezeEditError::Code;
    switch (error.code) {
    case Code::invalidRequest:
        return QStringLiteral("冻结请求或工程快照无效；工程未更改。");
    case Code::unsupportedTopology:
        return QStringLiteral("轨道或其输入依赖不支持安全冻结；请检查路由、侧链和设备链。");
    case Code::missingInput:
        return QStringLiteral("冻结所需的源素材不可用或校验失败；工程未更改。");
    case Code::renderFailure:
        return QStringLiteral("离线冻结渲染失败；源轨道保持不变。");
    case Code::cancelled:
        return QStringLiteral("冻结已取消；未发布冻结结果。");
    case Code::invalidArtifact:
        return QStringLiteral("冻结音频未通过完整性校验；工程未更改。");
    case Code::staleSnapshot:
    case Code::staleRevision:
        return QStringLiteral("工程版本已变化，已丢弃过期冻结结果。");
    case Code::permissionDenied:
        return QStringLiteral("当前 Studio 会话不允许冻结此分支。");
    case Code::gestureConflict:
        return QStringLiteral("源轨道仍有活动编辑手势；结束或取消手势后重试。");
    case Code::dependencyConflict:
        return QStringLiteral("冻结依赖已变化；请刷新工程状态后重试。");
    case Code::repositoryFailure:
        return QStringLiteral("冻结结果未能安全写入工程；源轨道保持不变。");
    }
    return QStringLiteral("冻结失败；工程未更改。");
}

QString sessionError(std::string_view code) {
    if (code == "PERMISSION_DENIED")
        return QStringLiteral("当前 Studio 会话不允许修改此分支。");
    if (code == "STALE_REVISION" || code == "STALE_FREEZE")
        return QStringLiteral("工程版本或冻结依赖已变化，未发布过期结果。");
    if (code == "HUMAN_OVERRIDE" || code == "GESTURE_CONFLICT")
        return QStringLiteral("源轨道仍有活动编辑手势；结束或取消手势后重试。");
    if (code == "NOT_FROZEN")
        return QStringLiteral("所选轨道当前没有冻结版本。");
    if (code == "UNRESOLVED_DEPENDENCY" || code == "UNSUPPORTED_TOPOLOGY")
        return QStringLiteral("源依赖不完整或不受支持；工程未更改。");
    if (code == "FROZEN_SOURCE_LOCKED")
        return QStringLiteral("该源编辑会影响已冻结轨道；请先解冻。");
    return QStringLiteral("工程未能安全提交冻结操作；源轨道保持不变。");
}

bool sameMount(const AudioWorkspaceHostContext& left,
               const AudioWorkspaceHostContext& right) {
    return left.session == right.session && left.live == right.live &&
           left.epoch == right.epoch &&
           left.sessionIdentity == right.sessionIdentity;
}

} // namespace

struct TrackFreezeWorkspace::Impl {
    struct Completion {
        std::mutex mutex;
        bool done{false};
        std::optional<std::expected<divisi::PreparedTrackFreeze,
                                    divisi::FreezeEditError>> result;
    };

    struct OperationPin {
        divisi::Session* session{};
        divisi::LiveRuntime* live{};
        std::string sessionIdentity;
        std::string clientId;
        std::string projectId;
        std::string branch;
        std::string expectedHead;
        std::string trackId;
        std::filesystem::path managedRoot;
        std::uint64_t epoch{};
        std::uint64_t transportGeneration{};
        std::uint64_t timelineFrame{};
        std::uint64_t activeRequest{};
        std::uint64_t renderedTailFrames{};
        bool tailTruncated{false};
    };

    AudioWorkspaceHostContext host;
    std::thread::id ownerThread;
    bool attached{false};
    bool closed{false};

    std::jthread prepareThread;
    std::shared_ptr<Completion> completion;
    std::optional<OperationPin> pin;
    bool busy{false};
    bool cancelRequested{false};
    bool stale{false};
    QString status{QStringLiteral("就绪")};
    QString error;
    QString trackId;
    double progress{-1.0};
    QJsonObject projection;
    bool projectChanged{false};

    Impl() { syncProjection(); }

    void requireOwner() const {
        if (ownerThread != std::this_thread::get_id()) {
            throw std::logic_error(
                "TrackFreezeWorkspace must be used on its Studio worker thread");
        }
    }

    void syncProjection() {
        projection = {
            {QStringLiteral("busy"), busy},
            {QStringLiteral("cancellable"), busy && !cancelRequested && !stale},
            {QStringLiteral("track_id"), trackId},
            {QStringLiteral("status"), status},
            {QStringLiteral("error"), error},
            {QStringLiteral("progress"), progress}};
    }

    void requestCancel(bool isStale) {
        if (!busy) return;
        stale = stale || isStale;
        cancelRequested = true;
        if (prepareThread.joinable()) prepareThread.request_stop();
        if (isStale) {
            status = QStringLiteral("工程或宿主状态已变化，正在安全取消冻结。");
            error.clear();
        } else {
            status = QStringLiteral("正在取消冻结；完成前不会提交结果。");
        }
        syncProjection();
    }

    void cancelAndJoin() {
        if (prepareThread.joinable()) {
            cancelRequested = true;
            prepareThread.request_stop();
            prepareThread.join();
        }
        // Destroying a prepared result removes its private staging directory.
        completion.reset();
        pin.reset();
        busy = false;
        cancelRequested = false;
        stale = false;
        progress = -1.0;
        syncProjection();
    }

    bool hostGuardsHold(QString& message) const {
        if (closed || !attached || host.session == nullptr) {
            message = QStringLiteral("冻结工作区尚未连接到有效 Studio 会话。");
            return false;
        }
        if (!host.client.trustedUser || host.client.liveEditScope) {
            message = QStringLiteral("冻结仅允许由本地 Studio 用户执行。");
            return false;
        }
        if (host.sessionIdentity.empty()) {
            message = QStringLiteral("当前 Studio 会话身份尚未稳定，不能启动冻结。");
            return false;
        }
        if (host.transportPending) {
            message = QStringLiteral("传输操作或实时工程切换尚未完成，暂不能冻结或解冻轨道。");
            return false;
        }

        if (host.replacingOrShuttingDown) {
            message = QStringLiteral("工程正在切换或关闭，不能开始冻结。");
            return false;
        }
        if (host.activeMidiTake) {
            message = QStringLiteral("MIDI 录入进行中，暂不能冻结轨道。");
            return false;
        }
        if (host.gestureActive) {
            message = QStringLiteral("请先结束或取消当前编辑手势，再冻结轨道。");
            return false;
        }
        if (host.auditionOrBlind) {
            message = QStringLiteral("试听或盲听期间不能提交冻结操作。");
            return false;
        }
        return true;
    }

    bool currentState(divisi::SessionState& state, QString& message) const {
        if (!hostGuardsHold(message)) return false;
        try {
            state = host.session->state(host.client);
        } catch (...) {
            message = QStringLiteral("无法安全读取当前工程版本。");
            return false;
        }
        if (state.projectId.empty() || state.activeBranch.empty() ||
            state.headRevision.empty()) {
            message = QStringLiteral("当前 Studio 会话尚无可冻结的工程版本。");
            return false;
        }
        if (state.dirty) {
            message = QStringLiteral("请先结束当前编辑手势，再冻结轨道。");
            return false;
        }
        return true;
    }

    bool activeHostMatches(const divisi::SessionState& state,
                           OperationPin* captured,
                           QString& message) const {
        if (!host.live) return true;
        try {
            const divisi::LiveTapContext context = host.live->active_live_tap_context();
            const auto& graph = context.graph;
            const auto& transport = context.transport;
            if (graph.compiling || graph.activeProjectId != state.projectId ||
                graph.activeBranch != state.activeBranch ||
                graph.activeRevision != state.headRevision ||
                transport.graphPending || transport.seekPending) {
                message = QStringLiteral("实时图尚未与当前工程版本同步，暂不能冻结。");
                return false;
            }
            if (transport.state != divisi::LiveTransportSnapshot::State::stopped) {
                message = QStringLiteral("请先停止播放，再冻结或解冻轨道。");
                return false;
            }
            if (!context.activeOverrides.empty()) {
                message = QStringLiteral("实时参数覆盖尚未结束，不能安全冻结源轨道。");
                return false;
            }
            if (captured) {
                captured->transportGeneration = transport.transportGeneration;
                captured->timelineFrame = transport.timelineFrame;
                captured->activeRequest = graph.activeRequest;
            } else if (pin &&
                       (transport.transportGeneration != pin->transportGeneration ||
                        transport.timelineFrame != pin->timelineFrame ||
                        graph.activeRequest != pin->activeRequest)) {
                message = QStringLiteral("播放位置或实时图已变化，正在丢弃过期冻结结果。");
                return false;
            }
        } catch (...) {
            message = QStringLiteral("无法确认实时工程图状态，冻结结果不会提交。");
            return false;
        }
        return true;
    }

    bool validateActionPin(const QJsonObject& options,
                           divisi::SessionState& state,
                           QString& branch, QString& expectedHead,
                           QString& targetTrack, QString& message) const {
        if (!currentState(state, message)) return false;
        branch = options.value(QStringLiteral("branch")).toString();
        expectedHead = options.value(QStringLiteral("expected_head")).toString();
        targetTrack = options.value(QStringLiteral("track_id")).toString();
        const auto epoch = unsignedOption(options, QStringLiteral("project_epoch"));
        if (!epoch || branch.isEmpty() || expectedHead.isEmpty() ||
            targetTrack.isEmpty()) {
            message = QStringLiteral("工程代次、分支、版本和轨道 ID 必须是有效字符串。");
            return false;
        }
        if (*epoch != host.epoch || utf8(branch) != state.activeBranch ||
            utf8(expectedHead) != state.headRevision) {
            message = QStringLiteral("工程版本已变化，请刷新后重试。");
            return false;
        }
        return activeHostMatches(state, nullptr, message);
    }

    bool operationPinHolds(QString& message) const {
        if (!pin) {
            message = QStringLiteral("冻结操作上下文已失效。");
            return false;
        }
        const OperationPin& operation = *pin;
        if (closed || !attached || host.session != operation.session ||
            host.live != operation.live || host.epoch != operation.epoch ||
            host.sessionIdentity != operation.sessionIdentity ||
            host.client.clientId != operation.clientId) {
            message = QStringLiteral("工程会话已切换，冻结结果已失效。");
            return false;
        }
        divisi::SessionState state;
        if (!currentState(state, message)) return false;
        if (state.projectId != operation.projectId ||
            state.activeBranch != operation.branch ||
            state.headRevision != operation.expectedHead) {
            message = QStringLiteral("工程头或分支已变化，冻结结果已失效。");
            return false;
        }
        try {
            if (host.session->projectRoot() != operation.managedRoot) {
                message = QStringLiteral("托管根目录已变化，冻结结果已失效。");
                return false;
            }
        } catch (...) {
            message = QStringLiteral("无法确认托管根目录，冻结结果已失效。");
            return false;
        }
        return activeHostMatches(state, nullptr, message);
    }

    bool optionalCancelPinMatches(const QJsonObject& options,
                                  QString& message) const {
        if (!hasPinFields(options)) return true;
        if (!pin || !options.contains(QStringLiteral("project_epoch")) ||
            !options.contains(QStringLiteral("branch")) ||
            !options.contains(QStringLiteral("expected_head")) ||
            !options.contains(QStringLiteral("track_id"))) {
            message = QStringLiteral("取消请求的工程 pin 不完整。");
            return false;
        }
        const auto epoch = unsignedOption(options, QStringLiteral("project_epoch"));
        if (!epoch || *epoch != pin->epoch ||
            utf8(options.value(QStringLiteral("branch")).toString()) != pin->branch ||
            utf8(options.value(QStringLiteral("expected_head")).toString()) != pin->expectedHead ||
            utf8(options.value(QStringLiteral("track_id")).toString()) != pin->trackId) {
            message = QStringLiteral("取消请求不匹配正在处理的冻结轨道。");
            return false;
        }
        return true;
    }

    bool startFreeze(const QJsonObject& options, QString& message) {
        if (busy) {
            message = QStringLiteral("已有冻结任务正在处理。");
            return false;
        }
        divisi::SessionState state;
        QString branchValue;
        QString headValue;
        QString targetValue;
        if (!validateActionPin(options, state, branchValue, headValue,
                               targetValue, message)) return false;

        const std::string targetId = utf8(targetValue);
        divisi::Project snapshot;
        std::filesystem::path managedRoot;
        try {
            snapshot = host.session->snapshot(host.client, utf8(branchValue),
                                              utf8(headValue));
            managedRoot = host.session->projectRoot();
        } catch (...) {
            message = QStringLiteral("无法读取不可变工程快照；工程未更改。");
            return false;
        }
        if (snapshot.id != state.projectId || snapshot.revisionId != state.headRevision ||
            snapshot.revisionId != utf8(headValue)) {
            message = QStringLiteral("工程快照与确认版本不一致，请刷新后重试。");
            return false;
        }
        const auto target = std::find_if(snapshot.tracks.begin(), snapshot.tracks.end(),
            [&](const divisi::Track& item) { return item.id == targetId; });
        if (target == snapshot.tracks.end() ||
            (target->kind != divisi::TrackKind::audio &&
             target->kind != divisi::TrackKind::instrument)) {
            message = QStringLiteral("仅支持冻结音频轨或乐器轨。");
            return false;
        }
        if (target->preFaderFreeze) {
            message = QStringLiteral("此轨道已经冻结；请先解冻后再重新冻结。");
            return false;
        }
        if (snapshot.sampleRate == 0 || snapshot.sampleRate > 768'000) {
            message = QStringLiteral("工程采样率不受支持，无法换算冻结尾长。");
            return false;
        }

        std::uint64_t tailFrames = 0;
        if (options.contains(QStringLiteral("tail_frames"))) {
            const auto parsed = unsignedOption(options, QStringLiteral("tail_frames"));
            if (!parsed) {
                message = QStringLiteral("尾音帧数必须是十进制无符号整数字符串。");
                return false;
            }
            tailFrames = *parsed;
        } else {
            tailFrames = static_cast<std::uint64_t>(snapshot.sampleRate) *
                         kDefaultTailSeconds;
        }
        const std::uint64_t thirtySecondLimit =
            static_cast<std::uint64_t>(snapshot.sampleRate) * kMaximumTailSeconds;
        if (tailFrames > thirtySecondLimit) {
            message = QStringLiteral("尾音必须在 0 至 30 秒内。");
            return false;
        }
        const bool tailTruncated = tailFrames > kMaximumFreezeTailFrames;
        const std::uint64_t renderedTailFrames =
            std::min(tailFrames, kMaximumFreezeTailFrames);

        OperationPin newPin;
        newPin.session = host.session;
        newPin.live = host.live;
        newPin.sessionIdentity = host.sessionIdentity;
        newPin.clientId = host.client.clientId;
        newPin.projectId = snapshot.id;
        newPin.branch = state.activeBranch;
        newPin.expectedHead = state.headRevision;
        newPin.trackId = targetId;
        newPin.epoch = host.epoch;
        newPin.managedRoot = managedRoot;
        newPin.renderedTailFrames = renderedTailFrames;
        newPin.tailTruncated = tailTruncated;
        QString activeError;
        if (!activeHostMatches(state, &newPin, activeError)) {
            message = activeError;
            return false;
        }

        divisi::TrackFreezeRequest request;
        request.branch = newPin.branch;
        request.expectedHead = newPin.expectedHead;
        request.trackId = newPin.trackId;
        request.algorithmVersion = 1;
        request.seed = kFreezeSeed;
        request.tailFrames = renderedTailFrames;
        request.tailTruncated = tailTruncated;

        auto done = std::make_shared<Completion>();
        pin = std::move(newPin);
        completion = done;
        trackId = qs(pin->trackId);
        status = QStringLiteral("正在从固定工程快照准备冻结音频。");
        error.clear();
        progress = -1.0;
        busy = true;
        cancelRequested = false;
        stale = false;

        try {
            prepareThread = std::jthread([done,
                                          immutableSource = std::move(snapshot),
                                          root = std::move(managedRoot),
                                          typedRequest = std::move(request)](
                                             std::stop_token stop) mutable {
                std::expected<divisi::PreparedTrackFreeze, divisi::FreezeEditError> result =
                    std::unexpected(divisi::FreezeEditError{
                        divisi::FreezeEditError::Code::renderFailure, {}});
                try {
                    result = divisi::prepare_track_freeze(immutableSource, root,
                                                          typedRequest, stop);
                } catch (...) {
                    result = std::unexpected(divisi::FreezeEditError{
                        divisi::FreezeEditError::Code::renderFailure, {}});
                }
                std::lock_guard lock(done->mutex);
                done->result.emplace(std::move(result));
                done->done = true;
            });
        } catch (...) {
            busy = false;
            pin.reset();
            completion.reset();
            status = QStringLiteral("无法启动冻结后台任务；工程未更改。");
            error = status;
            progress = -1.0;
            message = status;
            syncProjection();
            return false;
        }

        syncProjection();
        return true;
    }

    bool unfreeze(const QJsonObject& options, bool& changed, QString& message) {
        if (busy) {
            message = QStringLiteral("冻结任务进行中，暂不能解冻。");
            return false;
        }
        divisi::SessionState state;
        QString branchValue;
        QString headValue;
        QString targetValue;
        if (!validateActionPin(options, state, branchValue, headValue,
                               targetValue, message)) return false;

        divisi::Project snapshot;
        try {
            snapshot = host.session->snapshot(host.client, utf8(branchValue),
                                              utf8(headValue));
        } catch (...) {
            message = QStringLiteral("无法安全读取冻结轨道状态；工程未更改。");
            return false;
        }
        const auto target = std::find_if(snapshot.tracks.begin(), snapshot.tracks.end(),
            [&](const divisi::Track& item) { return item.id == utf8(targetValue); });
        if (target == snapshot.tracks.end() || !target->preFaderFreeze) {
            message = QStringLiteral("所选轨道当前没有冻结版本。");
            return false;
        }

        divisi::SessionResult result;
        try {
            result = host.session->unfreezeTrack(host.client, utf8(branchValue),
                                                  utf8(headValue), utf8(targetValue));
        } catch (...) {
            message = QStringLiteral("无法安全解冻此轨道；工程未更改。");
            return false;
        }
        if (!result.ok) {
            message = sessionError(result.code);
            return false;
        }
        changed = result.revisionId != state.headRevision;
        trackId = targetValue;
        status = QStringLiteral("源轨道已恢复为可编辑状态。");
        error.clear();
        progress = 1.0;
        syncProjection();
        return true;
    }

    void poll() {
        if (!busy || !completion) return;
        QString pinError;
        if (!stale && !cancelRequested && !operationPinHolds(pinError)) {
            requestCancel(true);
        }

        std::optional<std::expected<divisi::PreparedTrackFreeze,
                                    divisi::FreezeEditError>> completed;
        {
            std::lock_guard lock(completion->mutex);
            if (!completion->done) {
                syncProjection();
                return;
            }
            completed = std::move(completion->result);
        }
        if (prepareThread.joinable()) prepareThread.join();
        const bool wasCancelled = cancelRequested;
        const bool wasStale = stale;
        const auto operation = pin;
        completion.reset();
        busy = false;
        cancelRequested = false;
        stale = false;
        progress = -1.0;

        if (wasStale) {
            status = QStringLiteral("工程或宿主状态已变化，已丢弃过期冻结结果。");
            error = status;
            pin.reset();
            syncProjection();
            return;
        }
        if (wasCancelled) {
            status = QStringLiteral("冻结已取消；源轨道和工程保持不变。");
            error.clear();
            pin.reset();
            syncProjection();
            return;
        }
        if (!completed || !*completed) {
            error = completed && !*completed
                ? freezeError(completed->error())
                : QStringLiteral("冻结准备未能返回有效结果；工程未更改。");
            status = error;
            pin.reset();
            syncProjection();
            return;
        }

        divisi::PreparedTrackFreeze prepared = std::move(**completed);
        if (!operation || prepared.branch() != operation->branch ||
            prepared.expectedHead() != operation->expectedHead ||
            prepared.trackId() != operation->trackId) {
            status = QStringLiteral("冻结结果与原始轨道或版本不匹配，未提交。");
            error = status;
            pin.reset();
            syncProjection();
            return;
        }
        if (!operationPinHolds(pinError)) {
            status = QStringLiteral("工程或宿主状态已变化，已丢弃过期冻结结果。");
            error = status;
            pin.reset();
            syncProjection();
            return;
        }

        divisi::SessionResult result;
        try {
            result = host.session->commitTrackFreeze(host.client,
                                                      std::move(prepared));
        } catch (...) {
            status = QStringLiteral("冻结结果无法安全提交；源轨道保持不变。");
            error = status;
            pin.reset();
            syncProjection();
            return;
        }
        if (!result.ok) {
            error = sessionError(result.code);
            status = error;
            pin.reset();
            syncProjection();
            return;
        }
        projectChanged = result.revisionId != operation->expectedHead;
        progress = 1.0;
        if (operation->tailTruncated) {
            status = QStringLiteral("冻结已提交；尾音达到安全帧数上限并标记为截断。");
        } else {
            status = QStringLiteral("冻结已提交；源轨道保持可解冻和可恢复。");
        }
        error.clear();
        pin.reset();
        syncProjection();
    }
};

TrackFreezeWorkspace::TrackFreezeWorkspace()
    : impl_(std::make_unique<Impl>()) {}

TrackFreezeWorkspace::~TrackFreezeWorkspace() {
    if (!impl_) return;
    try {
        close();
    } catch (...) {
        // Even if destroyed off-owner, the worker has no Session/Qt access.
        // Request stop and join before its immutable result is released.
        if (impl_->prepareThread.joinable()) {
            impl_->prepareThread.request_stop();
            impl_->prepareThread.join();
        }
    }
}

void TrackFreezeWorkspace::attach(AudioWorkspaceHostContext host) {
    if (!impl_->attached) impl_->ownerThread = std::this_thread::get_id();
    else impl_->requireOwner();
    impl_->cancelAndJoin();
    impl_->host = std::move(host);
    impl_->attached = true;
    impl_->closed = false;
    impl_->status = QStringLiteral("就绪");
    impl_->error.clear();
    impl_->trackId.clear();
    impl_->progress = -1.0;
    impl_->syncProjection();
}

void TrackFreezeWorkspace::reset(AudioWorkspaceHostContext host) {
    if (!impl_->attached) impl_->ownerThread = std::this_thread::get_id();
    else impl_->requireOwner();
    impl_->cancelAndJoin();
    impl_->host = std::move(host);
    impl_->attached = true;
    impl_->closed = false;
    impl_->status = QStringLiteral("就绪");
    impl_->error.clear();
    impl_->trackId.clear();
    impl_->progress = -1.0;
    impl_->syncProjection();
}

void TrackFreezeWorkspace::updateHostContext(AudioWorkspaceHostContext host) {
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
    if (impl_->host.replacingOrShuttingDown ||
        (impl_->busy && [&] {
            QString ignored;
            return !impl_->operationPinHolds(ignored);
        }())) {
        impl_->requestCancel(true);
    }
    impl_->syncProjection();
}

AudioWorkspaceResult TrackFreezeWorkspace::dispatch(const QString& action,
                                                    const QJsonObject& options) {
    impl_->requireOwner();
    if (impl_->closed || !impl_->attached) {
        return {false, false, false,
                QStringLiteral("冻结工作区尚未连接到 Studio 会话。")};
    }
    const QJsonObject oldProjection = impl_->projection;
    bool projectChanged = false;
    QString message;
    bool accepted = false;

    if (action == QStringLiteral("cancel")) {
        if (!impl_->busy || !impl_->prepareThread.joinable()) {
            message = QStringLiteral("当前没有可取消的冻结任务。");
        } else if (!impl_->optionalCancelPinMatches(options, message)) {
            // A mismatched cancel must never retarget the active operation.
        } else {
            impl_->requestCancel(false);
            accepted = true;
        }
    } else if (action == QStringLiteral("freeze")) {
        accepted = impl_->startFreeze(options, message);
    } else if (action == QStringLiteral("unfreeze")) {
        accepted = impl_->unfreeze(options, projectChanged, message);
    } else {
        message = QStringLiteral("未知的 Studio 冻结操作。");
    }

    if (!message.isEmpty() && !impl_->busy) {
        impl_->error = message;
        impl_->status = message;
        impl_->progress = -1.0;
    }
    impl_->syncProjection();
    return {accepted, projectChanged, oldProjection != impl_->projection, message};
}

AudioWorkspaceResult TrackFreezeWorkspace::tick() {
    impl_->requireOwner();
    if (impl_->closed || !impl_->attached) {
        return {false, false, false,
                QStringLiteral("冻结工作区尚未连接到 Studio 会话。")};
    }
    const QJsonObject oldProjection = impl_->projection;
    impl_->projectChanged = false;
    impl_->poll();
    impl_->syncProjection();
    return {true, impl_->projectChanged,
            oldProjection != impl_->projection, {}};
}

void TrackFreezeWorkspace::close() {
    if (!impl_->attached || impl_->closed) return;
    impl_->requireOwner();
    impl_->cancelAndJoin();
    impl_->closed = true;
    impl_->host = {};
    impl_->status = QStringLiteral("冻结工作区已关闭。");
    impl_->error.clear();
    impl_->progress = -1.0;
    impl_->syncProjection();
}

QJsonObject TrackFreezeWorkspace::trackFreeze() const {
    impl_->requireOwner();
    return impl_->projection;
}

} // namespace divisi::desktop
