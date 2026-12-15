#include "trial_workspace.hpp"

#include <QJsonArray>
#include <QUuid>

#include <algorithm>

namespace divisi::desktop {
namespace {
QString newId() {
    return QUuid::createUuid().toString(QUuid::WithoutBraces);
}
QString phaseLabel(const QString& phase) {
    if (phase == QStringLiteral("validatingSelection")) return QStringLiteral("校验显式选择");
    if (phase == QStringLiteral("loadingAudio")) return QStringLiteral("读取工程内已管理音频");
    if (phase == QStringLiteral("runningFaust")) return QStringLiteral("运行受限 Faust 沙盒");
    if (phase == QStringLiteral("verifyingStateRoundTrip")) return QStringLiteral("验证状态往返");
    if (phase == QStringLiteral("rankingReference")) return QStringLiteral("计算参考匹配");
    if (phase == QStringLiteral("complete")) return QStringLiteral("准备完成");
    return QStringLiteral("试验处理中");
}
QString errorLabel(const QString& code) {
    if (code == QStringLiteral("invalidRequest")) return QStringLiteral("请求参数无效");
    if (code == QStringLiteral("unsupportedSelection")) return QStringLiteral("所选音频条件不受支持");
    if (code == QStringLiteral("missingAsset")) return QStringLiteral("所选工程素材缺失");
    if (code == QStringLiteral("staleSnapshot")) return QStringLiteral("分支或版本已变化");
    if (code == QStringLiteral("notAuthorized")) return QStringLiteral("该操作未获本次明确授权");
    if (code == QStringLiteral("faustFailure")) return QStringLiteral("Faust 编译或验证失败");
    if (code == QStringLiteral("referenceFailure")) return QStringLiteral("参考匹配失败");
    if (code == QStringLiteral("cancelled")) return QStringLiteral("任务已取消");
    if (code == QStringLiteral("resourceLimit")) return QStringLiteral("任务超过资源限制");
    if (code == QStringLiteral("artifactFailure")) return QStringLiteral("试验产物准备失败");
    return QStringLiteral("试验失败");
}
QString formatTrialError(const QString& code, const QString& detail) {
    const QString title = errorLabel(code);
    return detail.isEmpty() ? title : QStringLiteral("%1：%2").arg(title, detail);
}
}

TrialWorkspace::TrialWorkspace(QObject* parent) : QObject(parent) {}

bool TrialWorkspace::contextAllowsMutation() const noexcept {
    return !loading_ && !projectId_.isEmpty() && !branch_.isEmpty() &&
           !head_.isEmpty() && branch_ != QStringLiteral("main");
}

QString TrialWorkspace::newJob(const QString& kind) {
    if (committing_) {
        errorText_ = QStringLiteral("Session 正在确认不可取消的提交；请等待结果后再开始新任务");
        statusText_ = QStringLiteral("提交处理中");
        emit changed();
        return {};
    }
    if (!contextAllowsMutation()) {
        errorText_ = loading_
            ? QStringLiteral("工程仍在加载，请稍后再试")
            : branch_ == QStringLiteral("main")
                ? QStringLiteral("主分支受保护；请先在“协作与版本”中新建并切换到试验分支")
                : QStringLiteral("请先打开工程并选定有效试验分支");
        statusText_ = QStringLiteral("未开始任务");
        emit changed();
        return {};
    }
    if (!activeJobId_.isEmpty()) {
        const QString old = activeJobId_;
        emit cancelRequested(old);
    }
    activeJobId_ = newId();
    activeKind_ = kind;
    busy_ = true;
    committing_ = false;
    faustVerified_ = false;
    referenceReady_ = false;
    faustReport_ = {};
    referenceReport_ = {};
    errorText_.clear();
    statusText_ = kind == QStringLiteral("faust")
        ? QStringLiteral("正在准备所选片段的 Faust 验证；不会自动打印")
        : QStringLiteral("正在分析明确选择的参考片段与候选片段");
    emit changed();
    emit jobStarted(activeJobId_, activeKind_);
    return activeJobId_;
}

QString TrialWorkspace::startFaustTest(const QString& trackId, const QString& clipId,
                                       const QString& source, const QVariantMap& preset,
                                       bool explicitlyAuthorized) {
    if (trackId.trimmed().isEmpty() || clipId.trimmed().isEmpty() || source.trimmed().isEmpty()) {
        errorText_ = QStringLiteral("请选择一个现有音频片段，并填写 Faust 源码");
        statusText_ = QStringLiteral("未开始任务");
        emit changed();
        return {};
    }
    if (!explicitlyAuthorized) {
        errorText_ = QStringLiteral("运行 Faust 前，请勾选“我明确授权本次隔离测试”");
        statusText_ = QStringLiteral("未开始任务");
        emit changed();
        return {};
    }
    const QString jobId = newJob(QStringLiteral("faust"));
    if (jobId.isEmpty()) return {};
    emit faustTestRequested(jobId, projectEpoch_, projectId_, branch_, head_,
                            trackId.trimmed(), clipId.trimmed(), source,
                            QJsonObject::fromVariantMap(preset), explicitlyAuthorized);
    return jobId;
}

QString TrialWorkspace::startReferenceSearch(const QString& referenceClipId,
                                             const QStringList& candidateClipIds) {
    return startReferenceSearch(referenceClipId, candidateClipIds, QVariantMap{});
}

QString TrialWorkspace::startReferenceSearch(const QString& referenceClipId,
                                             const QStringList& candidateClipIds,
                                             const QVariantMap& alignmentOptions) {
    QStringList candidates;
    for (const QString& id : candidateClipIds) {
        const QString trimmed = id.trimmed();
        if (!trimmed.isEmpty() && trimmed != referenceClipId && !candidates.contains(trimmed))
            candidates.append(trimmed);
    }
    if (referenceClipId.trimmed().isEmpty() || candidates.isEmpty()) {
        errorText_ = QStringLiteral("请显式选择一个参考片段和至少一个不同的候选片段");
        statusText_ = QStringLiteral("未开始分析");
        emit changed();
        return {};
    }
    const QString jobId = newJob(QStringLiteral("reference"));
    if (jobId.isEmpty()) return {};
    emit referenceSearchRequested(jobId, projectEpoch_, projectId_, branch_, head_,
                                  referenceClipId.trimmed(), candidates,
                                  QJsonObject::fromVariantMap(alignmentOptions));
    return jobId;
}

void TrialWorkspace::commitFaustTrial(const QString& jobId) {
    if (jobId.isEmpty() || jobId != activeJobId_ || activeKind_ != QStringLiteral("faust") ||
        busy_ || !faustVerified_ || !faustReport_.value(QStringLiteral("state_round_trip_verified")).toBool()) {
        errorText_ = QStringLiteral("只有当前版本上已验证通过的 Faust 结果才能打印；请重新运行并校验");
        emit changed();
        return;
    }
    if (!contextAllowsMutation() || faustReport_.value(QStringLiteral("branch")).toString() != branch_ ||
        faustReport_.value(QStringLiteral("expected_head")).toString() != head_) {
        invalidateCurrent(QStringLiteral("分支或版本已变化；旧的验证结果已作废，请重新测试"));
        return;
    }
    busy_ = true;
    committing_ = true;
    errorText_.clear();
    statusText_ = QStringLiteral("正在将已验证结果打印到当前试验分支；可用撤销恢复原片段");
    emit changed();
    emit commitRequested(activeJobId_, projectEpoch_, projectId_, branch_, head_);
}

void TrialWorkspace::applyReferenceProposal(const QString& jobId,
                                            const QString& candidateClipId,
                                            const QString& targetTrackId) {
    const QJsonArray ranked = referenceReport_.value(QStringLiteral("ranked_candidates")).toArray();
    const auto found = std::find_if(ranked.cbegin(), ranked.cend(), [&](const QJsonValue& value) {
        const QJsonObject candidate = value.toObject();
        return candidate.value(QStringLiteral("candidate_id")).toString() == candidateClipId &&
               candidate.value(QStringLiteral("usable_for_timbre_proposal")).toBool() &&
               !candidate.value(QStringLiteral("bands")).toArray().isEmpty();
    });
    if (jobId.isEmpty() || jobId != activeJobId_ || activeKind_ != QStringLiteral("reference") ||
        busy_ || !referenceReady_ || found == ranked.cend() || targetTrackId.trimmed().isEmpty()) {
        errorText_ = QStringLiteral("请选择一个可用匹配、目标轨道，并仅对当前匹配明确应用建议");
        emit changed();
        return;
    }
    if (!contextAllowsMutation() || referenceReport_.value(QStringLiteral("branch")).toString() != branch_ ||
        referenceReport_.value(QStringLiteral("expected_head")).toString() != head_) {
        invalidateCurrent(QStringLiteral("分支或版本已变化；旧的参考建议已作废，请重新分析"));
        return;
    }
    busy_ = true;
    committing_ = true;
    errorText_.clear();
    statusText_ = QStringLiteral("正在将所选参考建议作为可撤销的 mastering 设备应用到试验轨道");
    emit changed();
    emit applyRequested(activeJobId_, projectEpoch_, projectId_, branch_, head_,
                        candidateClipId, targetTrackId.trimmed());
}

void TrialWorkspace::invalidateCurrent(const QString& reason) {
    if (!activeJobId_.isEmpty()) emit cancelRequested(activeJobId_);
    activeJobId_.clear();
    activeKind_.clear();
    busy_ = false;
    committing_ = false;
    faustVerified_ = false;
    referenceReady_ = false;
    faustReport_ = {};
    referenceReport_ = {};
    recoveredRecipe_ = {};
    if (!reason.isEmpty()) {
        errorText_ = reason;
        statusText_ = reason;
    }
    emit changed();
}

void TrialWorkspace::updateContext(quint64 projectEpoch, QString projectId,
                                   QString branch, QString head, bool loading) {
    const bool changedContext = (projectEpoch_ != projectEpoch || projectId_ != projectId ||
                                 branch_ != branch || head_ != head);
    const bool hadResult = !activeJobId_.isEmpty() || faustVerified_ || referenceReady_;
    if (changedContext && hadResult && !committing_)
        invalidateCurrent(QStringLiteral("工程、分支或版本已变化；未提交的准备结果已作废"));
    if (projectEpoch_ != projectEpoch || projectId_ != projectId || branch_ != branch || head_ != head)
        recoveredRecipe_ = {};
    projectEpoch_ = projectEpoch;
    projectId_ = std::move(projectId);
    branch_ = std::move(branch);
    head_ = std::move(head);
    loading_ = loading;
    emit changed();
}

void TrialWorkspace::cancel(const QString& requestedJobId) {
    const QString jobId = requestedJobId.isEmpty() ? activeJobId_ : requestedJobId;
    if (jobId.isEmpty() || jobId != activeJobId_) return;
    if (committing_) {
        errorText_ = QStringLiteral("Session 提交已经开始，无法取消；请等待提交结果确认");
        statusText_ = QStringLiteral("提交仍在处理中");
        emit changed();
        return;
    }
    emit cancelRequested(jobId);
    activeJobId_.clear();
    activeKind_.clear();
    busy_ = false;
    committing_ = false;
    faustVerified_ = false;
    referenceReady_ = false;
    faustReport_ = {};
    referenceReport_ = {};
    errorText_.clear();
    statusText_ = QStringLiteral("已取消；未提交任何工程更改");
    emit jobCancelled(jobId);
    emit changed();
}

void TrialWorkspace::recoverRecipe(const QString& trackId, const QString& clipId) {
    recoveredRecipe_ = {};
    errorText_.clear();
    if (loading_ || projectId_.isEmpty() || branch_.isEmpty() || trackId.trimmed().isEmpty() ||
        clipId.trimmed().isEmpty()) {
        errorText_ = QStringLiteral("请选择当前工程中的音频片段后再恢复已保存配方");
        statusText_ = QStringLiteral("无法读取配方");
        emit changed();
        return;
    }
    statusText_ = QStringLiteral("正在读取所选片段中的惰性配方数据；不会编译或运行源码");
    emit changed();
    emit recipeRequested(projectEpoch_, projectId_, branch_, trackId.trimmed(), clipId.trimmed());
}

void TrialWorkspace::clearResults() {
    if (committing_) return;
    cancel();
    faustReport_ = {};
    referenceReport_ = {};
    recoveredRecipe_ = {};
    faustVerified_ = false;
    referenceReady_ = false;
    errorText_.clear();
    statusText_ = QStringLiteral("就绪；请明确选择音频并按需开始一次试验");
    emit changed();
}

void TrialWorkspace::reportProgress(const QString& jobId, const QString& phase,
                                    quint64 completed, quint64 total) {
    if (jobId != activeJobId_ || !busy_) return;
    const QString label = phaseLabel(phase);
    statusText_ = total > 0
        ? QStringLiteral("%1  ·  %2 / %3").arg(label).arg(completed).arg(total)
        : label;
    emit progress(jobId, phase, completed, total);
    emit changed();
}

void TrialWorkspace::reportFaustReady(const QString& jobId, const QJsonObject& report) {
    if (jobId != activeJobId_ || activeKind_ != QStringLiteral("faust") || !busy_) return;
    if (!report.value(QStringLiteral("state_round_trip_verified")).toBool()) {
        reportFailure(jobId, QStringLiteral("stateMismatch"),
                      QStringLiteral("Faust 状态往返未验证；拒绝显示参数或打印"));
        return;
    }
    faustReport_ = report;
    faustVerified_ = true;
    busy_ = false;
    committing_ = false;
    errorText_.clear();
    statusText_ = QStringLiteral("Faust 编译、输出有限性与状态往返均已验证；可调整参数并重新验证，或显式打印");
    emit faustReady(jobId, faustReport_);
    emit changed();
}

void TrialWorkspace::reportReferenceReady(const QString& jobId, const QJsonObject& report) {
    if (jobId != activeJobId_ || activeKind_ != QStringLiteral("reference") || !busy_) return;
    referenceReport_ = report;
    referenceReady_ = true;
    busy_ = false;
    committing_ = false;
    errorText_.clear();
    statusText_ = QStringLiteral("参考匹配已就绪；选择一项可用建议后，再显式应用到试验轨道");
    emit referenceReady(jobId, referenceReport_);
    emit changed();
}

void TrialWorkspace::reportFailure(const QString& jobId, const QString& code,
                                   const QString& message) {
    if (jobId != activeJobId_) return;
    const QString completedJob = activeJobId_;
    emit cancelRequested(completedJob);
    activeJobId_.clear();
    activeKind_.clear();
    busy_ = false;
    committing_ = false;
    faustVerified_ = false;
    referenceReady_ = false;
    faustReport_ = {};
    referenceReport_ = {};
    errorText_ = formatTrialError(code, message);
    statusText_ = QStringLiteral("任务未通过；未提交工程更改");
    emit jobFailed(completedJob, code, errorText_);
    emit changed();
}

void TrialWorkspace::reportCancelled(const QString& jobId) {
    if (jobId != activeJobId_) return;
    activeJobId_.clear();
    activeKind_.clear();
    busy_ = false;
    committing_ = false;
    faustVerified_ = false;
    referenceReady_ = false;
    faustReport_ = {};
    referenceReport_ = {};
    statusText_ = QStringLiteral("已取消；未提交任何工程更改");
    emit jobCancelled(jobId);
    emit changed();
}

void TrialWorkspace::reportFaustCommitted(const QString& jobId, const QString& branch,
                                         const QString& revisionId, const QString& clipId,
                                         const QString& assetId) {
    if (jobId != activeJobId_ || activeKind_ != QStringLiteral("faust")) return;
    const QString completedJob = activeJobId_;
    activeJobId_.clear();
    activeKind_.clear();
    busy_ = false;
    committing_ = false;
    faustVerified_ = false;
    faustReport_ = {};
    errorText_.clear();
    statusText_ = QStringLiteral("已在试验分支打印并保留原片段供撤销；可用 Studio 传输控件试听");
    emit trialCommitted(completedJob, branch, revisionId, clipId, assetId);
    emit changed();
}

void TrialWorkspace::reportReferenceApplied(const QString& jobId, const QString& branch,
                                            const QString& revisionId, const QString& deviceId) {
    if (jobId != activeJobId_ || activeKind_ != QStringLiteral("reference")) return;
    const QString completedJob = activeJobId_;
    activeJobId_.clear();
    activeKind_.clear();
    busy_ = false;
    committing_ = false;
    referenceReady_ = false;
    referenceReport_ = {};
    errorText_.clear();
    statusText_ = QStringLiteral("已将选定建议作为 mastering 设备应用到试验分支；可用 Studio 传输控件试听");
    emit proposalApplied(completedJob, branch, revisionId, deviceId);
    emit changed();
}

void TrialWorkspace::reportRecoveredRecipe(quint64 epoch, const QString& projectId,
                                           const QString& branch, const QString& head,
                                           const QJsonObject& recipe) {
    if (epoch != projectEpoch_ || projectId != projectId_ || branch != branch_ || head != head_) return;
    recoveredRecipe_ = recipe;
    errorText_.clear();
    statusText_ = recipe.value(QStringLiteral("available")).toBool()
        ? QStringLiteral("已恢复惰性配方数据；源码未编译或运行。需显式授权后才可测试")
        : QStringLiteral("此片段没有可恢复的 Faust 配方；未执行任何源码");
    emit changed();
}

void TrialWorkspace::reportFaustWorkerStarted() {
    ++faustWorkerRuns_;
    emit changed();
}

} // namespace divisi::desktop
