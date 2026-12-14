pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import "Style.js" as S

Item {
    id: root
    required property var studio
    required property var audioClip
    property string trackKind: "audio"
    property bool editorPending: false
    required property real densityScale
    required property color accent

    objectName: "audio.stretch"
    implicitWidth: 138 * densityScale
    implicitHeight: 26 * densityScale
    height: implicitHeight

    property string mode: "ratio"
    property string ratioText: "1.25"
    property string framesText: ""
    property string beatsText: "1"
    property string draftClipId: ""
    property string draftProjectId: ""
    property string draftBranch: ""
    property string draftHead: ""
    property string draftEpoch: ""
    property string localFeedback: ""
    property bool localSubmitting: false
    property bool requestSawBusy: false
    property string submittedStatus: ""
    property string submittedError: ""
    property string submittedClipId: ""
    property string submittedAction: ""
    property string observedJobClipId: ""
    property string lastCompletedClipId: ""
    property string lastCompletedStatus: ""
    property string lastCompletedError: ""
    property int clockRevision: 0

    readonly property var project: studio && studio.project ? studio.project : ({})
    readonly property var assets: Array.isArray(project.assets) ? project.assets : []
    readonly property var tempoMap: Array.isArray(project.tempo_map) ? project.tempo_map : []
    readonly property string clipId: audioClip && audioClip.id ? String(audioClip.id) : ""
    readonly property var asset: assets.find(item => item.id === String(audioClip?.asset_id || "")) || null
    readonly property real projectRate: Number(project.sample_rate || 0)
    readonly property real sourceRate: Number(asset?.sample_rate || 0)
    readonly property real assetFrames: Number(asset?.frames || 0)
    readonly property real sourceStartFrame: Number(audioClip?.source_start_frame || 0)
    readonly property real sourceEndFrame: Number(audioClip?.source_end_frame || 0) > 0
                                                  ? Number(audioClip.source_end_frame) : assetFrames
    readonly property var musicTime: studio?.musicTime || null
    readonly property var clockRange: clockRevision >= 0 && audioClip && musicTime ? musicTime.clipRange(audioClip) : null
    readonly property var bakeState: studio?.audioBake || ({})
    readonly property var audioBakeState: bakeState
    readonly property var recipe: bakeState.recipe || ({})
    readonly property bool stateForClip: !!clipId && String(bakeState.clip_id || "") === clipId
    readonly property string pendingBakeClipId: String(bakeState.job_clip_id || "")
    readonly property bool bakedForClip: stateForClip && bakeState.restore_available === true
    readonly property bool recipeForClip: stateForClip && !!recipe && Object.keys(recipe).length > 0
    readonly property bool hasCurrentBake: bakedForClip && Number.isSafeInteger(Number(recipe.target_frames)) && Number(recipe.target_frames) > 0
    readonly property bool globalBusy: bakeState.busy === true
    readonly property bool busyForClip: globalBusy && !!clipId && pendingBakeClipId === clipId
    readonly property bool busyForSubmittedClip: globalBusy && submittedClipId !== "" && pendingBakeClipId === submittedClipId
    readonly property bool otherJobBusy: globalBusy && !busyForClip
    readonly property bool recording: !!studio?.audioRecording?.active
    readonly property real clipStartQn: clockRange?.valid ? Number(clockRange.start) : NaN
    readonly property real clipEndQn: clockRange?.valid ? Number(clockRange.end) : NaN
    readonly property real clipStartFrame: frameAtQn(clipStartQn)
    readonly property real clockEndFrame: frameAtQn(clipEndQn)
    readonly property real clockDurationFrames: Number.isSafeInteger(clipStartFrame) && Number.isSafeInteger(clockEndFrame)
                                                    ? clockEndFrame - clipStartFrame : NaN
    readonly property real sourceProjectFrames: calculateSourceProjectFrames()
    readonly property var oldTiming: clockRevision >= 0 ? calculateOldTiming() : ({ valid: false, reason: "" })
    readonly property var proposal: clockRevision >= 0 ? calculateProposal() : ({ valid: false, reason: "" })
    readonly property string currentBranch: String(studio?.branchName || "")
    readonly property string currentHead: String(studio?.revisionId || "")
    readonly property string currentProjectId: String(project.id || "")
    readonly property string currentEpoch: String(studio?.projectEpoch ?? "")
    readonly property bool contextMatches: !dialog.opened ||
        (draftClipId === clipId && draftProjectId === currentProjectId && draftBranch === currentBranch &&
         draftHead === currentHead && draftEpoch === currentEpoch)
    readonly property bool contextReady: !!currentBranch && !!currentHead && !!currentProjectId &&
        /^\d+$/.test(currentEpoch)
    readonly property bool cliAvailable: bakeState.available === true
    readonly property bool canRestore: bakedForClip && !globalBusy && !recording && !editorPending &&
        !localSubmitting && contextMatches && contextReady
    readonly property bool canStretch: proposal.valid && cliAvailable && !globalBusy && !recording && !editorPending &&
        !localSubmitting && contextMatches && contextReady
    readonly property bool canRefit: recipeForClip && recipe.stale === true && Number(recipe.target_qn) > 0 &&
        mode === "beats" && Math.abs(decimalPositive(beatsText) - Number(recipe.target_qn)) < 0.000000001 &&
        proposal.valid && cliAvailable && !globalBusy && !recording && !editorPending && !localSubmitting &&
        contextMatches && contextReady
    readonly property real displayedProgress: Number.isFinite(Number(bakeState.progress))
        ? Math.max(0, Math.min(1, Number(bakeState.progress) > 1 ? Number(bakeState.progress) / 100 : Number(bakeState.progress))) : 0
    readonly property string operationStatus: globalBusy
        ? (busyForClip ? String(bakeState.status || "") : "")
        : (lastCompletedClipId === clipId ? lastCompletedStatus : "")
    readonly property string operationError: globalBusy
        ? (busyForClip ? String(bakeState.error || "") : "")
        : (lastCompletedClipId === clipId ? lastCompletedError : "")
    readonly property string visibleLocalFeedback: submittedClipId === clipId ? localFeedback : ""
    readonly property string guardReason: clockRevision >= 0 ? clipGuardReason() : ""
    readonly property string localPreviewReason: proposal.valid ? "" : proposal.reason

    function frameAtQn(position) {
        if (!musicTime || !Number.isFinite(position) || position < 0 || !(projectRate > 0) || !Number.isFinite(projectRate)) return NaN
        const text = String(musicTime.frameAtQuarterNotes(position, projectRate))
        if (!/^\d+$/.test(text)) return NaN
        const frame = Number(text)
        return Number.isSafeInteger(frame) ? frame : NaN
    }

    function qnAtFrame(frame) {
        if (!musicTime || !Number.isSafeInteger(frame) || frame < 0 || !(projectRate > 0) || !Number.isFinite(projectRate)) return NaN
        const value = Number(musicTime.quarterNotesAtFrame(String(frame), projectRate))
        return Number.isFinite(value) && value >= 0 ? value : NaN
    }
    function qnValue(value) {
        if (typeof value === "number") return Number.isFinite(value) ? value : NaN
        if (!value || Number(value.denominator) === 0) return NaN
        const result = Number(value.numerator) / Number(value.denominator)
        return Number.isFinite(result) ? result : NaN
    }


    function clipGuardReason() {
        if (!audioClip || !clipId || !audioClip.asset_id) return "请先选择有效的音频素材片段。"
        if (trackKind !== "audio") return "弹性拉伸仅支持普通音频轨道；此轨道暂不支持预览。"
        if (editorPending) return "音频编辑尚有未完成操作；请先完成或撤销后再预览。"
        if (recipeForClip && recipe.stale === true && !bakedForClip)
            return "工程中的弹性配方无法验证；为避免误处理，未生成预览。"
        if (!asset || !(sourceRate > 0) || !Number.isFinite(sourceRate) ||
                !Number.isSafeInteger(assetFrames) || assetFrames <= 0)
            return "音频素材元数据不可用，无法生成拉伸预览。"
        if (!Number.isSafeInteger(sourceStartFrame) || !Number.isSafeInteger(sourceEndFrame) ||
                sourceStartFrame < 0 || sourceEndFrame <= sourceStartFrame || sourceEndFrame > assetFrames)
            return "片段源帧区间无效；请先修复源入点 / 出点。"
        if (!(projectRate > 0) || !Number.isFinite(projectRate)) return "工程采样率不可用。"
        if (audioClip.loop === true) return "循环片段暂不支持弹性拉伸；先关闭“循环”再预览。"
        const timebase = String(audioClip.timebase || "musical")
        if (timebase !== "musical" && timebase !== "absolute") return "当前片段定位方式不受支持，未生成预览。"
        if (!clockRange || clockRange.valid !== true || !Number.isFinite(clipStartQn) ||
                !Number.isFinite(clipEndQn) || clipStartQn < 0 || clipEndQn <= clipStartQn)
            return "音乐时间映射无效；未生成预览。"
        if (!Number.isSafeInteger(clipStartFrame) || !Number.isSafeInteger(clockEndFrame) ||
                clockEndFrame <= clipStartFrame)
            return "无法从片段的真实起点换算工程帧；未生成预览。"
        return ""
    }

    function calculateSourceProjectFrames() {
        if (recipeForClip && Number.isSafeInteger(Number(recipe.source_frames)) && Number(recipe.source_frames) > 0)
            return Number(recipe.source_frames)
        if (!(sourceRate > 0) || !(projectRate > 0) || !Number.isSafeInteger(sourceStartFrame) ||
                !Number.isSafeInteger(sourceEndFrame) || sourceEndFrame <= sourceStartFrame) return NaN
        const result = Math.round((sourceEndFrame - sourceStartFrame) * projectRate / sourceRate)
        return Number.isSafeInteger(result) && result > 0 ? result : NaN
    }

    function calculateOldTiming() {
        if (guardReason !== "") return ({ valid: false, reason: guardReason })
        let duration = clockDurationFrames
        if (hasCurrentBake && Number.isSafeInteger(Number(recipe.target_frames)) && Number(recipe.target_frames) > 0)
            duration = Number(recipe.target_frames)
        if (!Number.isSafeInteger(duration) || duration <= 0) return ({ valid: false, reason: "当前片段时长无法精确换算为工程帧。" })
        const endFrame = clipStartFrame + duration
        const endQn = qnAtFrame(endFrame)
        if (!Number.isSafeInteger(endFrame) || !Number.isFinite(endQn) || endQn <= clipStartQn)
            return ({ valid: false, reason: "当前片段终点无法映射到音乐时间。" })
        return ({ valid: true, startFrame: clipStartFrame, endFrame: endFrame, frames: duration,
                  startQn: clipStartQn, endQn: endQn, qn: endQn - clipStartQn,
                  seconds: duration / projectRate })
    }

    function decimalPositive(text) {
        const valueText = String(text || "").trim()
        if (!/^(?:\d+(?:\.\d*)?|\.\d+)$/.test(valueText)) return NaN
        const value = Number(valueText)
        return Number.isFinite(value) && value > 0 ? value : NaN
    }
    function preflightSegments(targetFrames, targetDurationQn) {
        const sourceCount = sourceProjectFrames
        const sourceKnots = [0]
        const targetKnots = [0]
        if (mode === "beats") {
            const endQn = clipStartQn + targetDurationQn
            const interiorQns = []
            for (const point of tempoMap) {
                const at = qnValue(point?.at)
                if (!Number.isFinite(at)) return ({ valid: false, reason: "速度图包含不可解析的 QN 点，无法预检逐段拉伸比例。" })
                if (at > clipStartQn && at < endQn) interiorQns.push(at)
            }
            interiorQns.sort((a, b) => a - b)
            if (interiorQns.length > 64) return ({ valid: false, reason: "目标区间包含超过 64 个速度变化点，超过离线处理上限。" })
            let previousSource = 0
            let previousTarget = 0
            for (const at of interiorQns) {
                const absoluteTarget = frameAtQn(at)
                const sourceKnot = Math.floor(sourceCount * (at - clipStartQn) / targetDurationQn + 0.5)
                const targetKnot = absoluteTarget - clipStartFrame
                if (!Number.isSafeInteger(absoluteTarget) || !Number.isSafeInteger(sourceKnot) ||
                        targetKnot <= previousTarget || targetKnot >= targetFrames ||
                        sourceKnot <= previousSource || sourceKnot >= sourceCount)
                    return ({ valid: false, reason: "速度变化点无法映射到不同的源 / 目标帧；逐段预检失败。" })
                sourceKnots.push(sourceKnot)
                targetKnots.push(targetKnot)
                previousSource = sourceKnot
                previousTarget = targetKnot
            }
        }
        sourceKnots.push(sourceCount)
        targetKnots.push(targetFrames)
        const ratios = []
        for (let index = 1; index < sourceKnots.length; ++index) {
            const sourceLength = sourceKnots[index] - sourceKnots[index - 1]
            const targetLength = targetKnots[index] - targetKnots[index - 1]
            if (!(sourceLength > 0) || !(targetLength > 0))
                return ({ valid: false, reason: "逐段源 / 目标帧长度必须为正数。" })
            const ratio = targetLength / sourceLength
            if (ratio < 0.5 || ratio > 2.0)
                return ({ valid: false, reason: "第 " + index + " 段目标 / 源帧比例为 " +
                    ratio.toFixed(3) + "，超出音高保持范围 0.5–2.0。" })
            ratios.push(ratio)
        }
        return ({ valid: true, ratios: ratios,
                  minRatio: Math.min(...ratios), maxRatio: Math.max(...ratios) })
    }


    function calculateProposal() {
        if (guardReason !== "") return ({ valid: false, reason: guardReason })
        if (!Number.isSafeInteger(sourceProjectFrames) || sourceProjectFrames <= 0)
            return ({ valid: false, reason: "原始源区间无法换算为正整数工程帧。" })
        if (sourceProjectFrames > 10000000)
            return ({ valid: false, reason: "原始源区间超过离线处理上限 10,000,000 工程帧。" })
        let frames = NaN
        let requestedQn = NaN
        if (mode === "ratio") {
            const ratio = decimalPositive(ratioText)
            if (!Number.isFinite(ratio) || ratio < 0.5 || ratio > 2.0)
                return ({ valid: false, reason: "长度倍率必须在 0.5–2.0 之间（1.5 表示原始长度的 1.5 倍）。" })
            frames = Math.floor(sourceProjectFrames * ratio + 0.5)
        } else if (mode === "frames") {
            const raw = String(framesText || "").trim()
            if (!/^\d+$/.test(raw)) return ({ valid: false, reason: "目标帧数必须是正整数。" })
            frames = Number(raw)
            if (!Number.isSafeInteger(frames)) return ({ valid: false, reason: "目标帧数超出安全整数范围。" })
        } else if (mode === "beats") {
            requestedQn = decimalPositive(beatsText)
            if (!Number.isFinite(requestedQn)) return ({ valid: false, reason: "目标时长必须是正的四分音符 QN 数。" })
            const targetEnd = frameAtQn(clipStartQn + requestedQn)
            if (!Number.isSafeInteger(targetEnd) || targetEnd <= clipStartFrame)
                return ({ valid: false, reason: "目标 QN 在片段真实起点处无法换算为正帧数。" })
            frames = targetEnd - clipStartFrame
        } else {
            return ({ valid: false, reason: "不支持此拉伸单位。" })
        }
        if (!Number.isSafeInteger(frames) || frames <= 0)
            return ({ valid: false, reason: "目标时长必须至少为 1 帧。" })
        if (frames > 10000000)
            return ({ valid: false, reason: "目标超过离线拉伸上限 10,000,000 帧。" })
        const segmentFit = preflightSegments(frames, requestedQn)
        if (!segmentFit.valid) return segmentFit
        const endFrame = clipStartFrame + frames
        const endQn = qnAtFrame(endFrame)
        if (!Number.isSafeInteger(endFrame) || !Number.isFinite(endQn) || endQn <= clipStartQn)
            return ({ valid: false, reason: "目标工程帧终点无法精确映射到音乐时间。" })
        return ({ valid: true, startFrame: clipStartFrame, endFrame: endFrame, frames: frames,
                  startQn: clipStartQn, endQn: endQn, qn: endQn - clipStartQn,
                  requestedQn: requestedQn, seconds: frames / projectRate,
                  segmentRatios: segmentFit.ratios, minRatio: segmentFit.minRatio, maxRatio: segmentFit.maxRatio })
    }

    function formatQn(value) {
        return Number.isFinite(value) ? Number(value.toFixed(9)).toString() : "—"
    }

    function captureContext() {
        draftClipId = clipId
        draftProjectId = currentProjectId
        draftBranch = currentBranch
        draftHead = currentHead
        draftEpoch = currentEpoch
        localFeedback = ""
        const existingMode = recipeForClip && ["ratio", "frames", "beats"].includes(String(recipe.mode))
            ? String(recipe.mode) : "ratio"
        mode = recipeForClip && recipe.stale === true && Number(recipe.target_qn) > 0 ? "beats" : existingMode
        if (recipeForClip && Number(recipe.source_frames) > 0 && Number(recipe.target_frames) > 0)
            ratioText = String(Number(recipe.target_frames) / Number(recipe.source_frames))
        else ratioText = "1.25"
        framesText = recipeForClip && Number(recipe.target_frames) > 0 ? String(Math.round(Number(recipe.target_frames)))
                                                                       : String(Math.max(1, Math.round(clockDurationFrames || 1)))
        beatsText = recipeForClip && Number(recipe.target_qn) > 0 ? String(Number(recipe.target_qn))
                                                                  : formatQn(Math.max(0.000001, Number(clockRange?.end || 0) - Number(clockRange?.start || 0)))
    }

    function openEditor() {
        captureContext()
        dialog.open()
    }

    function actionContext() {
        return { clip_id: draftClipId, branch: draftBranch, expected_head: draftHead,
                 project_epoch: draftEpoch }
    }

    function issueAction(action, options) {
        submittedClipId = String(options.clip_id || "")
        submittedAction = action
        if (lastCompletedClipId === submittedClipId) {
            lastCompletedClipId = ""
            lastCompletedStatus = ""
            lastCompletedError = ""
        }
        if (!studio || typeof studio.audioBakeAction !== "function") {
            localFeedback = "宿主未提供弹性处理操作；未执行。"
            return false
        }
        localSubmitting = true
        requestSawBusy = busyForSubmittedClip
        submittedStatus = operationStatus
        submittedError = operationError
        localFeedback = "正在等待宿主 / Session 确认…"
        acknowledgementTimer.start()
        try {
            studio.audioBakeAction(action, options)
            return true
        } catch (error) {
            acknowledgementTimer.stop()
            localSubmitting = false
            requestSawBusy = false
            localFeedback = "无法提交弹性处理请求：" + String(error)
            return false
        }
    }

    function applyStretch() {
        if (!canStretch) return
        const options = actionContext()
        options.mode = mode
        if (mode === "ratio") options.ratio = decimalPositive(ratioText)
        else if (mode === "frames") options.target_frames = String(proposal.frames)
        else options.target_qn = decimalPositive(beatsText)
        issueAction("stretch", options)
    }

    function refitToCurrentTempo() {
        const qn = Number(recipe.target_qn)
        if (!canRefit || !Number.isFinite(qn) || qn <= 0) return
        mode = "beats"
        beatsText = String(qn)
        const options = actionContext()
        options.mode = "beats"
        options.target_qn = qn
        issueAction("stretch", options)
    }

    function restoreOriginal() {
        if (!canRestore) return
        issueAction("restore", actionContext())
    }

    function cancelProcessing() {
        if (!busyForClip || bakeState.cancellable !== true || !studio ||
                typeof studio.audioBakeAction !== "function") return
        submittedClipId = clipId
        submittedAction = "cancel"
        try {
            studio.audioBakeAction("cancel", { job_clip_id: pendingBakeClipId })
            localFeedback = "已请求取消；等待宿主确认。"
        } catch (error) {
            localFeedback = "无法取消当前处理：" + String(error)
        }
    }

    onAudioClipChanged: if (dialog.opened) dialog.close()
    onStudioChanged: if (dialog.opened) dialog.close()
    onVisibleChanged: if (!visible && dialog.opened) dialog.close()
    Component.onCompleted: if (globalBusy && pendingBakeClipId) observedJobClipId = pendingBakeClipId

    Connections {
        target: root.studio
        function onProjectChanged() {
            root.clockRevision = root.clockRevision >= 2147483646 ? 0 : root.clockRevision + 1
        }
        function onAudioBakeChanged() {
            if (root.globalBusy && root.pendingBakeClipId) {
                root.observedJobClipId = root.pendingBakeClipId
            } else if (!root.globalBusy && root.observedJobClipId) {
                root.lastCompletedClipId = root.observedJobClipId
                root.lastCompletedStatus = String(root.bakeState.status || "")
                root.lastCompletedError = String(root.bakeState.error || "")
                root.observedJobClipId = ""
                if (root.submittedAction === "cancel" &&
                        root.submittedClipId === root.lastCompletedClipId)
                    root.localFeedback = ""
            }
            if (!root.localSubmitting) return
            if (root.busyForSubmittedClip) {
                root.requestSawBusy = true
                acknowledgementTimer.stop()
            } else if (root.submittedAction === "restore" && !root.globalBusy &&
                       root.submittedClipId === root.clipId && root.stateForClip &&
                       root.bakeState.kind === "restore" && root.bakeState.restore_available !== true) {
                root.lastCompletedClipId = root.submittedClipId
                root.lastCompletedStatus = String(root.bakeState.status || "")
                root.lastCompletedError = String(root.bakeState.error || "")
                acknowledgementTimer.stop()
                root.localSubmitting = false
                root.requestSawBusy = false
                root.localFeedback = ""
            } else if (root.requestSawBusy || root.operationStatus !== root.submittedStatus ||
                       root.operationError !== root.submittedError) {
                acknowledgementTimer.stop()
                root.localSubmitting = false
                root.requestSawBusy = false
                root.localFeedback = ""
            }
        }
    }
    Timer {
        id: acknowledgementTimer
        interval: 15000
        repeat: false
        onTriggered: {
            if (!root.localSubmitting || root.requestSawBusy) return
            root.localSubmitting = false
            root.localFeedback = "宿主未确认请求；未报告成功。请检查处理状态后重试。"
        }
    }

    Pad {
        objectName: "audio.stretch.open"
        anchors.fill: parent
        label: root.width < 126 * root.densityScale ? "拉伸…" : "弹性拉伸…"
        pixels: 11
        accent: root.accent
        checked: dialog.opened
        enabled: !!root.audioClip
        hint: "音高保持的离线弹性拉伸；按长度设定，不是变速播放。打开后仅显示精确预览，不会自动启动处理。"
        onClicked: root.openEditor()
    }

    Popup {
        id: dialog
        objectName: "audio.stretch.dialog"
        parent: Overlay.overlay
        modal: true
        focus: true
        padding: 12 * root.densityScale
        closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside
        width: Math.max(240, Math.min(620 * root.densityScale, (parent ? parent.width : 900) - 24))
        height: Math.max(220, Math.min(520 * root.densityScale, (parent ? parent.height : 800) - 24))
        x: parent ? Math.max(8, (parent.width - width) / 2) : 8
        y: parent ? Math.max(8, (parent.height - height) / 2) : 8
        background: Rectangle { color: S.panel; border.color: S.hover; radius: 7 }

        contentItem: Flickable {
            id: scroller
            clip: true
            contentWidth: width
            contentHeight: content.implicitHeight
            boundsBehavior: Flickable.StopAtBounds
            ScrollBar.vertical: ScrollBar { policy: scroller.contentHeight > scroller.height ? ScrollBar.AsNeeded : ScrollBar.AlwaysOff }

            Column {
                id: content
                width: scroller.width
                spacing: 9 * root.densityScale

                Row {
                    width: parent.width
                    height: 30 * root.densityScale
                    spacing: 8 * root.densityScale
                    Ink {
                        width: Math.max(150 * root.densityScale, parent.width - closeButton.width - 12 * root.densityScale)
                        height: parent.height
                        text: "弹性拉伸 · 音高保持 · 离线处理"
                        color: root.accent
                        font.pixelSize: 15 * root.densityScale
                        font.weight: Font.DemiBold
                        elide: Text.ElideRight
                    }
                    Pad {
                        id: closeButton
                        objectName: "audio.stretch.close"
                        width: 30 * root.densityScale
                        height: 28 * root.densityScale
                        label: "×"
                        pixels: 16 * root.densityScale
                        flat: true
                        hint: "关闭弹性拉伸窗口（Esc）"
                        onClicked: dialog.close()
                    }
                }

                Ink {
                    objectName: "audio.stretch.context"
                    width: parent.width
                    height: 34 * root.densityScale
                    text: "按片段长度拉伸，不改播放速率。每个速度分段的目标 / 源帧比限 0.5–2.0。仅显示精确预览；点击执行后才启动离线渲染。"
                    color: S.sub
                    font.pixelSize: 11 * root.densityScale
                    wrapMode: Text.WordWrap
                    elide: Text.ElideNone
                }

                Rectangle {
                    width: parent.width
                    height: 1
                    color: S.line
                }

                Row {
                    width: parent.width
                    height: 31 * root.densityScale
                    spacing: 8 * root.densityScale
                    Ink { width: Math.min(94 * root.densityScale, parent.width * 0.30); height: parent.height; text: "目标单位"; color: S.sub; font.pixelSize: 12 * root.densityScale }
                    ComboBox {
                        id: modeBox
                        objectName: "audio.stretch.mode"
                        width: Math.max(120 * root.densityScale, parent.width - Math.min(94 * root.densityScale, parent.width * 0.30) - 8 * root.densityScale)
                        height: parent.height
                        model: ["长度倍率（原始源）", "目标工程帧", "目标四分音符 QN"]
                        currentIndex: root.mode === "frames" ? 1 : root.mode === "beats" ? 2 : 0
                        Accessible.name: "弹性拉伸目标单位"
                        onActivated: index => root.mode = index === 1 ? "frames" : index === 2 ? "beats" : "ratio"
                    }
                }

                Row {
                    width: parent.width
                    height: 34 * root.densityScale
                    spacing: 8 * root.densityScale
                    visible: root.mode === "ratio"
                    Ink { width: Math.min(94 * root.densityScale, parent.width * 0.30); height: parent.height; text: "长度倍率"; color: S.sub; font.pixelSize: 12 * root.densityScale }
                    TextField {
                        id: ratioField
                        objectName: "audio.stretch.ratio"
                        width: Math.max(100 * root.densityScale, parent.width - Math.min(94 * root.densityScale, parent.width * 0.30) - 8 * root.densityScale)
                        height: parent.height
                        text: root.ratioText
                        selectByMouse: true
                        inputMethodHints: Qt.ImhFormattedNumbersOnly
                        validator: RegularExpressionValidator { regularExpression: /^(?:\d+(?:\.\d*)?|\.\d+)$/ }
                        Accessible.name: "长度倍率（1.25 表示原始时长的 1.25 倍）"
                        onTextChanged: root.ratioText = text
                    }
                }

                Row {
                    width: parent.width
                    height: 34 * root.densityScale
                    spacing: 8 * root.densityScale
                    visible: root.mode === "frames"
                    Ink { width: Math.min(94 * root.densityScale, parent.width * 0.30); height: parent.height; text: "目标长度"; color: S.sub; font.pixelSize: 12 * root.densityScale }
                    TextField {
                        id: framesField
                        objectName: "audio.stretch.frames"
                        width: Math.max(100 * root.densityScale, parent.width - Math.min(94 * root.densityScale, parent.width * 0.30) - 8 * root.densityScale)
                        height: parent.height
                        text: root.framesText
                        selectByMouse: true
                        inputMethodHints: Qt.ImhDigitsOnly
                        validator: RegularExpressionValidator { regularExpression: /^\d+$/ }
                        Accessible.name: "目标工程帧数"
                        onTextChanged: root.framesText = text
                    }
                }

                Row {
                    width: parent.width
                    height: 34 * root.densityScale
                    spacing: 8 * root.densityScale
                    visible: root.mode === "beats"
                    Ink { width: Math.min(94 * root.densityScale, parent.width * 0.30); height: parent.height; text: "目标长度"; color: S.sub; font.pixelSize: 12 * root.densityScale }
                    TextField {
                        id: beatsField
                        objectName: "audio.stretch.targetQn"
                        width: Math.max(100 * root.densityScale, parent.width - Math.min(94 * root.densityScale, parent.width * 0.30) - 8 * root.densityScale)
                        height: parent.height
                        text: root.beatsText
                        selectByMouse: true
                        inputMethodHints: Qt.ImhFormattedNumbersOnly
                        validator: RegularExpressionValidator { regularExpression: /^(?:\d+(?:\.\d*)?|\.\d+)$/ }
                        Accessible.name: "目标长度，单位四分音符 QN"
                        onTextChanged: root.beatsText = text
                    }
                }

                Rectangle {
                    objectName: "audio.stretch.preview"
                    width: parent.width
                    height: previewColumn.implicitHeight + 16 * root.densityScale
                    radius: 4
                    color: "#191c21"
                    border.color: S.line
                    Column {
                        id: previewColumn
                        x: 9 * root.densityScale
                        y: 7 * root.densityScale
                        width: parent.width - 18 * root.densityScale
                        spacing: 3 * root.densityScale
                        Ink {
                            objectName: "audio.stretch.oldTime"
                            width: parent.width
                            color: S.ink
                            font.pixelSize: 11 * root.densityScale
                            numeric: true
                            wrapMode: Text.WordWrap
                            elide: Text.ElideNone
                            text: root.oldTiming.valid
                                ? "当前：" + root.oldTiming.startFrame + "–" + root.oldTiming.endFrame + " 帧 · " +
                                  root.oldTiming.frames + " 帧 / " + root.formatQn(root.oldTiming.qn) + " QN / " +
                                  root.oldTiming.seconds.toFixed(9) + " 秒"
                                : "当前：" + root.oldTiming.reason
                        }
                        Ink {
                            objectName: "audio.stretch.newTime"
                            width: parent.width
                            color: root.proposal.valid ? root.accent : S.sub
                            font.pixelSize: 11 * root.densityScale
                            numeric: true
                            wrapMode: Text.WordWrap
                            elide: Text.ElideNone
                            text: root.proposal.valid
                                ? "目标：" + root.proposal.startFrame + "–" + root.proposal.endFrame + " 帧 · " +
                                  root.proposal.frames + " 帧 / " + root.formatQn(root.proposal.qn) + " QN / " +
                                  root.proposal.seconds.toFixed(9) + " 秒" +
                                  (root.mode === "beats" ? "（请求 " + root.formatQn(root.proposal.requestedQn) + " QN）" : "")
                                : "目标预览不可用：" + root.proposal.reason
                        }
                        Ink {
                            objectName: "audio.stretch.sourceLength"
                            width: parent.width
                            color: S.dim
                            font.pixelSize: 10 * root.densityScale
                            numeric: true
                            wrapMode: Text.WordWrap
                            elide: Text.ElideNone
                            text: Number.isSafeInteger(root.sourceProjectFrames)
                                ? "源基准 " + root.sourceProjectFrames + " 帧 · " +
                                  (root.proposal.valid
                                    ? root.proposal.segmentRatios.length + " 段比例 " + root.proposal.minRatio.toFixed(3) +
                                      "–" + root.proposal.maxRatio.toFixed(3) + "（每段限 0.5–2.0）"
                                    : "每段比例限 0.5–2.0")
                                : "原始源区间工程帧数不可用"
                        }
                    }
                }

                Ink {
                    objectName: "audio.stretch.guard"
                    width: parent.width
                    visible: root.guardReason !== "" || root.recording
                    text: root.guardReason !== "" ? root.guardReason : "录音进行中；录音期间不启动拉伸或恢复。"
                    color: S.red
                    font.pixelSize: 11 * root.densityScale
                    wrapMode: Text.WordWrap
                    elide: Text.ElideNone
                }

                Ink {
                    objectName: "audio.stretch.stale"
                    width: parent.width
                    visible: root.recipeForClip && root.recipe.stale === true
                    text: "当前拍速图已变化；已烘焙音频保持原样。需明确执行“按当前节奏重适配”，不会自动重渲染。"
                    color: S.amber
                    font.pixelSize: 11 * root.densityScale
                    wrapMode: Text.WordWrap
                    elide: Text.ElideNone
                }

                Ink {
                    objectName: "audio.stretch.availability"
                    width: parent.width
                    visible: !root.cliAvailable
                    text: "系统弹性处理器不可用：新的拉伸 / 重适配已禁用。已有烘焙仍可恢复原始源。"
                    color: S.sub
                    font.pixelSize: 11 * root.densityScale
                    wrapMode: Text.WordWrap
                    elide: Text.ElideNone
                }
                Ink {
                    objectName: "audio.stretch.otherJob"
                    width: parent.width
                    visible: root.otherJobBusy
                    text: "另一个片段正在处理；当前片段的进度、状态和取消操作不会显示。"
                    color: S.sub
                    font.pixelSize: 11 * root.densityScale
                    wrapMode: Text.WordWrap
                    elide: Text.ElideNone
                }

                Row {
                    width: parent.width
                    height: 30 * root.densityScale
                    spacing: 8 * root.densityScale
                    visible: root.busyForClip
                    ProgressBar {
                        objectName: "audio.stretch.progress"
                        width: Math.max(80 * root.densityScale, parent.width - cancelButton.width - 18 * root.densityScale)
                        height: parent.height
                        from: 0
                        to: 1
                        value: root.displayedProgress
                        indeterminate: Number(root.bakeState.progress) < 0
                    }
                    Pad {
                        id: cancelButton
                        objectName: "audio.stretch.cancel"
                        width: 92 * root.densityScale
                        height: parent.height
                        label: "取消处理"
                        pixels: 11
                        hint: "请求取消当前片段的离线拉伸"
                        enabled: root.busyForClip && root.bakeState.cancellable === true
                        onClicked: root.cancelProcessing()
                    }
                }

                Ink {
                    objectName: "audio.stretch.progressLabel"
                    width: parent.width
                    visible: root.busyForClip && !!root.operationStatus
                    text: root.operationStatus
                    color: S.sub
                    font.pixelSize: 11 * root.densityScale
                    wrapMode: Text.WordWrap
                    elide: Text.ElideNone
                }

                Ink {
                    objectName: "audio.stretch.error"
                    width: parent.width
                    visible: !!root.operationError
                    text: root.operationError
                    color: S.red
                    font.pixelSize: 11 * root.densityScale
                    wrapMode: Text.WordWrap
                    elide: Text.ElideNone
                }

                Ink {
                    objectName: "audio.stretch.status"
                    width: parent.width
                    visible: !!root.visibleLocalFeedback || (!!root.operationStatus && !root.busyForClip)
                    text: root.visibleLocalFeedback || root.operationStatus
                    color: root.visibleLocalFeedback.indexOf("无法") >= 0 ? S.red : S.sub
                    font.pixelSize: 11 * root.densityScale
                    wrapMode: Text.WordWrap
                    elide: Text.ElideNone
                }

                Flow {
                    id: actionFlow
                    width: parent.width
                    height: childrenRect.height
                    spacing: 8 * root.densityScale
                    Pad {
                        objectName: "audio.stretch.apply"
                        width: Math.max(112 * root.densityScale,
                                        Math.min(actionFlow.width, actionFlow.width - restoreButton.width - refitButton.width - 16 * root.densityScale))
                        height: 34 * root.densityScale
                        label: root.localSubmitting && root.submittedClipId === root.clipId ? "等待确认…" : "执行拉伸"
                        pixels: 11
                        solid: true
                        accent: root.accent
                        enabled: root.canStretch
                        hint: "按当前预览显式提交离线拉伸；不会改变原始素材"
                        onClicked: root.applyStretch()
                    }
                    Pad {
                        id: refitButton
                        objectName: "audio.stretch.fit"
                        width: visible ? 150 * root.densityScale : 0
                        height: 34 * root.densityScale
                        visible: root.recipeForClip && root.recipe.stale === true && Number(root.recipe.target_qn) > 0
                        label: "按当前速度图重适配"
                        pixels: 10
                        accent: S.amber
                        enabled: root.canRefit
                        hint: "保留原目标 QN 时长，用当前速度图和片段真实起点重新计算帧终点；必须手动执行"
                        onClicked: root.refitToCurrentTempo()
                    }
                    Pad {
                        id: restoreButton
                        objectName: "audio.stretch.restore"
                        width: root.bakedForClip ? 106 * root.densityScale : 0
                        height: 34 * root.densityScale
                        visible: root.bakedForClip
                        label: "恢复原始源"
                        pixels: 11
                        accent: S.mint
                        enabled: root.canRestore
                        hint: "撤销此片段的弹性烘焙，恢复原始素材；不需要安装弹性处理器"
                        onClicked: root.restoreOriginal()
                    }
                }

                Ink {
                    objectName: "audio.stretch.contextWarning"
                    width: parent.width
                    visible: !root.contextMatches || !root.contextReady
                    text: !root.contextMatches
                        ? "工程、片段、分支或版本已变化；此草稿已失效，请关闭后重新打开。"
                        : "缺少有效工程 / 分支 / 版本上下文；不会提交操作。"
                    color: S.red
                    font.pixelSize: 11 * root.densityScale
                    wrapMode: Text.WordWrap
                    elide: Text.ElideNone
                }
            }
        }

        onOpened: {
            scroller.contentY = 0
            Qt.callLater(() => modeBox.forceActiveFocus())
        }
    }
}
