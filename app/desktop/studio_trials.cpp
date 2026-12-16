#include "studio_controller.hpp"
#include "studio_trials.hpp"

#include <divisi/session.hpp>
#include <divisi/trial_lab.hpp>

#include <QByteArray>
#include <QJsonArray>
#include <QJsonDocument>
#include <QMetaObject>
#include <QSet>
#include <QRunnable>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <string_view>
#include <utility>

namespace divisi::desktop {
namespace {
QString qString(const std::string& text) {
    return QString::fromUtf8(text.data(), static_cast<qsizetype>(text.size()));
}

QString sessionError(const divisi::SessionResult& result) {
    const QString code = qString(result.code);
    const QString message = qString(result.message);
    return code.isEmpty() ? message : QStringLiteral("%1：%2").arg(code, message);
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
        {QStringLiteral("sample_rate"), static_cast<qint64>(report.search.sampleRate)},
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

void postTrialFailure(const StudioTrialHost& host, const QString& jobId,
                      const QString& code, const QString& message) {
    if (!host.owner) return;
    const QPointer<StudioController> guard = host.owner;
    QMetaObject::invokeMethod(host.owner.data(), [guard, jobId, code, message] {
        if (guard) {
            auto* workspace = qobject_cast<TrialWorkspace*>(guard->trialWorkspace());
            if (workspace) workspace->reportFailure(jobId, code, message);
        }
    }, Qt::QueuedConnection);
}

void postTrialProgress(const QPointer<StudioController>& owner, const QString& jobId,
                       const divisi::TrialProgress& value) {
    if (!owner) return;
    const QString phase = trialProgressName(value.phase);
    QMetaObject::invokeMethod(owner.data(), [guard = owner, jobId, phase,
                                              done = static_cast<quint64>(value.completed),
                                              total = static_cast<quint64>(value.total)] {
        if (guard) {
            auto* workspace = qobject_cast<TrialWorkspace*>(guard->trialWorkspace());
            if (workspace) workspace->reportProgress(jobId, phase, done, total);
        }
    }, Qt::QueuedConnection);
}
} // namespace

struct StudioTrials::Job {
    enum class Kind : std::uint8_t { faust, reference };
    QString id;
    Kind kind{Kind::faust};
    quint64 epoch{};
    QString projectId;
    QString branch;
    QString expectedHead;
    std::stop_source stop;
    std::optional<divisi::PreparedFaustTrial> preparedFaust;
    std::optional<divisi::PreparedReferenceTrial> preparedReference;
};

struct StudioTrials::TaskResult {
    std::optional<divisi::PreparedFaustTrial> faust;
    std::optional<divisi::PreparedReferenceTrial> reference;
    std::optional<divisi::TrialLabError> error;
};

StudioTrials::~StudioTrials() {
    cancelAll();
}

QString StudioTrials::contextError(const StudioTrialHost& host, quint64 epoch,
                                   const QString& projectId, const QString& branch,
                                   const QString& head, bool mutation) const {
    if (!host.session) return QStringLiteral("没有打开的工程");
    if (epoch != host.projectEpoch ||
        (host.owner && epoch != host.owner->projectEpoch()))
        return QStringLiteral("工程已切换；拒绝使用过期的试验请求");
    const divisi::SessionState current = host.session->state(host.client);
    if (projectId != qString(current.projectId))
        return QStringLiteral("工程身份已变化；请重新选择片段");
    if (branch != qString(current.activeBranch))
        return QStringLiteral("当前工作分支已变化；请切回该分支后重新准备");
    if (head != qString(current.headRevision))
        return QStringLiteral("当前分支 HEAD 已变化；请基于新版本重新准备");
    if (mutation && host.owner &&
        host.owner->reviewBlind_.load(std::memory_order_acquire))
        return QStringLiteral("盲听状态下不允许运行、打印或应用试验结果");
    if (mutation && host.readOnlyRecovery)
        return QStringLiteral("只读恢复状态下不允许运行、打印或应用试验结果");
    if (mutation && branch == QStringLiteral("main"))
        return QStringLiteral("主分支受保护；此操作只能在试验分支进行");
    return {};
}

void StudioTrials::cancel(const QString& jobId) {
    if (!active_ || active_->id != jobId) return;
    active_->stop.request_stop();
    active_.reset();
}

void StudioTrials::cancelAll() {
    if (!active_) return;
    active_->stop.request_stop();
    active_.reset();
}

void StudioTrials::startFaust(const StudioTrialHost& host, const QString& jobId,
                              quint64 epoch, const QString& projectId,
                              const QString& branch, const QString& expectedHead,
                              const QString& trackId, const QString& clipId,
                              const QString& source, const QJsonObject& preset,
                              bool explicitlyAuthorized) {
    cancelAll();
    const QString requestContextError =
        contextError(host, epoch, projectId, branch, expectedHead, true);
    if (!requestContextError.isEmpty()) {
        postTrialFailure(host, jobId, branch == QStringLiteral("main")
            ? QStringLiteral("notAuthorized") : QStringLiteral("staleSnapshot"),
            requestContextError);
        return;
    }
    if (!explicitlyAuthorized) {
        postTrialFailure(host, jobId, QStringLiteral("notAuthorized"),
                         QStringLiteral("运行 Faust 必须明确勾选本次隔离测试授权"));
        return;
    }
    if (trackId.isEmpty() || clipId.isEmpty() || source.isEmpty()) {
        postTrialFailure(host, jobId, QStringLiteral("invalidRequest"),
                         QStringLiteral("轨道、音频片段和 Faust 源码不能为空"));
        return;
    }

    std::shared_ptr<Job> job;
    try {
        const auto state = host.session->state(host.client);
        divisi::Project snapshot = host.session->snapshot(
            host.client, branch.toStdString(), expectedHead.toStdString());
        if (qString(snapshot.id) != projectId || qString(snapshot.revisionId) != expectedHead ||
            qString(state.activeBranch) != branch || qString(state.headRevision) != expectedHead) {
            postTrialFailure(host, jobId, QStringLiteral("staleSnapshot"),
                QStringLiteral("快照与当前分支 HEAD 不一致；请重新选择并测试"));
            return;
        }
        const std::filesystem::path root = host.session->projectRoot();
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
                postTrialFailure(host, jobId, QStringLiteral("invalidRequest"),
                    QStringLiteral("参数配方格式无效；请选择经验证结果中的参数后重新运行"));
                return;
            }
            request.preset = *parsed;
        }

        job = std::make_shared<Job>();
        job->id = jobId;
        job->kind = Job::Kind::faust;
        job->epoch = epoch;
        job->projectId = projectId;
        job->branch = branch;
        job->expectedHead = expectedHead;
        active_ = job;

        auto outcome = std::make_shared<TaskResult>();
        const QPointer<StudioController> lifetime = host.owner;
        if (lifetime) {
            QMetaObject::invokeMethod(lifetime.data(), [lifetime] {
                if (lifetime && lifetime->trialWorkspace_)
                    lifetime->trialWorkspace_->reportFaustWorkerStarted();
            }, Qt::QueuedConnection);
        }
        const StudioTrialDispatcher dispatch = host.dispatchToWorker;
        if (!lifetime || !dispatch) {
            cancel(jobId);
            postTrialFailure(host, jobId, QStringLiteral("artifactFailure"),
                             QStringLiteral("试验工作器已关闭"));
            return;
        }
        lifetime->trialPool_.start(QRunnable::create(
            [this, lifetime, job, outcome, dispatch, snapshot = std::move(snapshot), root,
             request = std::move(request)]() mutable {
                try {
                    auto prepared = divisi::prepare_faust_trial(snapshot, root, request,
                        job->stop.get_token(), [lifetime, jobId = job->id](const auto& value) {
                            postTrialProgress(lifetime, jobId, value);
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
                dispatch([this, job, outcome](const StudioTrialHost& currentHost) {
                    finishPreparation(currentHost, job, outcome);
                });
            }));
    } catch (const std::exception& error) {
        if (job && active_ == job) active_.reset();
        postTrialFailure(host, jobId, QStringLiteral("artifactFailure"),
                         QString::fromUtf8(error.what()));
    }
}

void StudioTrials::startReference(const StudioTrialHost& host, const QString& jobId,
                                  quint64 epoch, const QString& projectId,
                                  const QString& branch, const QString& expectedHead,
                                  const QString& referenceClipId,
                                  const QStringList& candidateClipIds,
                                  const QJsonObject& alignmentOptions) {
    cancelAll();
    const QString requestContextError =
        contextError(host, epoch, projectId, branch, expectedHead, true);
    if (!requestContextError.isEmpty()) {
        postTrialFailure(host, jobId, branch == QStringLiteral("main")
            ? QStringLiteral("notAuthorized") : QStringLiteral("staleSnapshot"),
            requestContextError);
        return;
    }
    if (referenceClipId.isEmpty() || candidateClipIds.isEmpty() ||
        candidateClipIds.size() > 16) {
        postTrialFailure(host, jobId, QStringLiteral("invalidRequest"),
            QStringLiteral("必须明确选择一个参考片段和 1–16 个候选片段"));
        return;
    }

    std::shared_ptr<Job> job;
    try {
        const auto state = host.session->state(host.client);
        divisi::Project snapshot = host.session->snapshot(
            host.client, branch.toStdString(), expectedHead.toStdString());
        if (qString(snapshot.id) != projectId || qString(snapshot.revisionId) != expectedHead ||
            qString(state.activeBranch) != branch || qString(state.headRevision) != expectedHead) {
            postTrialFailure(host, jobId, QStringLiteral("staleSnapshot"),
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
            postTrialFailure(host, jobId, QStringLiteral("invalidRequest"), alignmentError);
            return;
        }
        const std::filesystem::path root = host.session->projectRoot();
        job = std::make_shared<Job>();
        job->id = jobId;
        job->kind = Job::Kind::reference;
        job->epoch = epoch;
        job->projectId = projectId;
        job->branch = branch;
        job->expectedHead = expectedHead;
        active_ = job;

        auto outcome = std::make_shared<TaskResult>();
        const QPointer<StudioController> lifetime = host.owner;
        const StudioTrialDispatcher dispatch = host.dispatchToWorker;
        if (!lifetime || !dispatch) {
            cancel(jobId);
            postTrialFailure(host, jobId, QStringLiteral("artifactFailure"),
                             QStringLiteral("试验工作器已关闭"));
            return;
        }
        lifetime->trialPool_.start(QRunnable::create(
            [this, lifetime, job, outcome, dispatch, snapshot = std::move(snapshot), root,
             request = std::move(request)]() mutable {
                try {
                    auto prepared = divisi::prepare_reference_trial(snapshot, root, request,
                        job->stop.get_token(), [lifetime, jobId = job->id](const auto& value) {
                            postTrialProgress(lifetime, jobId, value);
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
                dispatch([this, job, outcome](const StudioTrialHost& currentHost) {
                    finishPreparation(currentHost, job, outcome);
                });
            }));
    } catch (const std::exception& error) {
        if (job && active_ == job) active_.reset();
        postTrialFailure(host, jobId, QStringLiteral("artifactFailure"),
                         QString::fromUtf8(error.what()));
    }
}

void StudioTrials::finishPreparation(const StudioTrialHost& host,
                                    const std::shared_ptr<Job>& job,
                                    const std::shared_ptr<TaskResult>& outcome) {
    if (!job || !outcome) return;
    if (active_ != job) return;
    const QString stale = contextError(host, job->epoch, job->projectId,
                                       job->branch, job->expectedHead, true);
    if (!stale.isEmpty()) {
        if (active_ == job) active_.reset();
        postTrialFailure(host, job->id, QStringLiteral("staleSnapshot"), stale);
        return;
    }
    if (outcome->error) {
        const QString code = trialErrorCodeName(outcome->error->code);
        const QString message = QString::fromUtf8(outcome->error->message.data(),
            static_cast<qsizetype>(outcome->error->message.size()));
        if (active_ == job) active_.reset();
        postTrialFailure(host, job->id, code, message);
        return;
    }
    if (job->kind == Job::Kind::faust && outcome->faust) {
        job->preparedFaust.emplace(std::move(*outcome->faust));
        const QJsonObject report = faustTrialReportJson(job->preparedFaust->report());
        if (host.owner) {
            const QPointer<StudioController> guard = host.owner;
            QMetaObject::invokeMethod(host.owner.data(), [guard, id = job->id, report] {
                if (guard && guard->trialWorkspace_)
                    guard->trialWorkspace_->reportFaustReady(id, report);
            }, Qt::QueuedConnection);
        }
    } else if (job->kind == Job::Kind::reference && outcome->reference) {
        job->preparedReference.emplace(std::move(*outcome->reference));
        const QJsonObject report = referenceTrialReportJson(job->preparedReference->report());
        if (host.owner) {
            const QPointer<StudioController> guard = host.owner;
            QMetaObject::invokeMethod(host.owner.data(), [guard, id = job->id, report] {
                if (guard && guard->trialWorkspace_)
                    guard->trialWorkspace_->reportReferenceReady(id, report);
            }, Qt::QueuedConnection);
        }
    } else {
        if (active_ == job) active_.reset();
        postTrialFailure(host, job->id, QStringLiteral("artifactFailure"),
            QStringLiteral("试验工作器没有返回有效的已验证结果"));
    }
}

void StudioTrials::commitFaust(const StudioTrialHost& host, const QString& jobId,
                               quint64 epoch, const QString& projectId,
                               const QString& branch, const QString& expectedHead) {
    if (!active_ || active_->id != jobId || !active_->preparedFaust ||
        active_->kind != Job::Kind::faust) {
        postTrialFailure(host, jobId, QStringLiteral("invalidRequest"),
                         QStringLiteral("找不到当前验证结果；请重新运行 Faust 测试"));
        return;
    }
    const auto job = active_;
    const QString stale = contextError(host, epoch, projectId, branch, expectedHead, true);
    if (!stale.isEmpty() || job->epoch != epoch || job->projectId != projectId ||
        job->branch != branch || job->expectedHead != expectedHead) {
        job->stop.request_stop();
        if (active_ == job) active_.reset();
        postTrialFailure(host, jobId, QStringLiteral("staleSnapshot"),
            stale.isEmpty() ? QStringLiteral("已验证结果与当前快照不一致") : stale);
        return;
    }
    active_.reset();
    try {
        auto result = host.session->commitFaustTrial(host.client,
            std::move(*job->preparedFaust), expectedHead.toStdString());
        job->preparedFaust.reset();
        if (!result.ok) {
            postTrialFailure(host, jobId, qString(result.code), sessionError(result));
            return;
        }
        if (host.publishMutation) host.publishMutation();
        if (host.owner) {
            const QPointer<StudioController> guard = host.owner;
            const QString committedBranch = qString(result.branch);
            const QString revision = qString(result.revisionId);
            const QString clip = qString(result.clipId);
            const QString asset = qString(result.assetId);
            QMetaObject::invokeMethod(host.owner.data(),
                [guard, jobId, committedBranch, revision, clip, asset] {
                    if (guard && guard->trialWorkspace_)
                        guard->trialWorkspace_->reportFaustCommitted(
                            jobId, committedBranch, revision, clip, asset);
                }, Qt::QueuedConnection);
        }
    } catch (const std::exception& error) {
        postTrialFailure(host, jobId, QStringLiteral("artifactFailure"),
                         QString::fromUtf8(error.what()));
    }
}

void StudioTrials::applyReference(const StudioTrialHost& host, const QString& jobId,
                                  quint64 epoch, const QString& projectId,
                                  const QString& branch, const QString& expectedHead,
                                  const QString& candidateClipId,
                                  const QString& targetTrackId) {
    if (!active_ || active_->id != jobId || !active_->preparedReference ||
        active_->kind != Job::Kind::reference) {
        postTrialFailure(host, jobId, QStringLiteral("invalidRequest"),
                         QStringLiteral("找不到当前参考建议；请重新进行明确选择和分析"));
        return;
    }
    const auto job = active_;
    const QString stale = contextError(host, epoch, projectId, branch, expectedHead, true);
    if (!stale.isEmpty() || job->epoch != epoch || job->projectId != projectId ||
        job->branch != branch || job->expectedHead != expectedHead) {
        job->stop.request_stop();
        if (active_ == job) active_.reset();
        postTrialFailure(host, jobId, QStringLiteral("staleSnapshot"),
            stale.isEmpty() ? QStringLiteral("参考建议与当前快照不一致") : stale);
        return;
    }
    active_.reset();
    try {
        auto result = host.session->applyReferenceTrial(host.client,
            std::move(*job->preparedReference), candidateClipId.toStdString(),
            targetTrackId.toStdString(), expectedHead.toStdString());
        job->preparedReference.reset();
        if (!result.ok) {
            postTrialFailure(host, jobId, qString(result.code), sessionError(result));
            return;
        }
        if (host.publishMutation) host.publishMutation();
        if (host.owner) {
            const QPointer<StudioController> guard = host.owner;
            const QString appliedBranch = qString(result.branch);
            const QString revision = qString(result.revisionId);
            const QString device = qString(result.deviceId);
            QMetaObject::invokeMethod(host.owner.data(),
                [guard, jobId, appliedBranch, revision, device] {
                    if (guard && guard->trialWorkspace_)
                        guard->trialWorkspace_->reportReferenceApplied(
                            jobId, appliedBranch, revision, device);
                }, Qt::QueuedConnection);
        }
    } catch (const std::exception& error) {
        postTrialFailure(host, jobId, QStringLiteral("referenceFailure"),
                         QString::fromUtf8(error.what()));
    }
}

void StudioTrials::readFaustRecipe(const StudioTrialHost& host, quint64 epoch,
                                   const QString& projectId, const QString& branch,
                                   const QString& trackId, const QString& clipId) {
    if (!host.owner) return;
    QJsonObject projection{{QStringLiteral("available"), false},
                           {QStringLiteral("track_id"), trackId},
                           {QStringLiteral("clip_id"), clipId}};
    const auto current = host.session ? host.session->state(host.client) : divisi::SessionState{};
    const QString head = qString(current.headRevision);
    if (const QString stale = contextError(host, epoch, projectId, branch, head, false);
        !stale.isEmpty()) {
        projection.insert(QStringLiteral("error"), stale);
    } else {
        try {
            const divisi::Project snapshot = host.session->snapshot(
                host.client, branch.toStdString(), head.toStdString());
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
    const QPointer<StudioController> guard = host.owner;
    QMetaObject::invokeMethod(host.owner.data(),
        [guard, epoch, projectId, branch, head, projection] {
            if (guard && guard->trialWorkspace_)
                guard->trialWorkspace_->reportRecoveredRecipe(
                    epoch, projectId, branch, head, projection);
        }, Qt::QueuedConnection);
}

} // namespace divisi::desktop
