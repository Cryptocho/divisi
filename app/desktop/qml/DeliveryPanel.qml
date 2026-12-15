pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import QtQuick.Dialogs
import QtQuick.Layouts
import "Style.js" as S

Rectangle {
    id: root
    objectName: "delivery.panel"
    required property var studio
    property real densityScale: 1
    property var delivery: studio ? studio.delivery : null
    readonly property string projectContextKey: JSON.stringify([
        String(studio.project?.id || ""), Number(studio.projectEpoch || 0)
    ])
    property string observedProjectContextKey: ""
    property string lastOperationContextKey: ""
    readonly property bool operationContextCurrent: lastOperationContextKey === projectContextKey
    readonly property var currentResult: operationContextCurrent && delivery ? delivery.result : ({})
    readonly property string externalReadinessRequestContextKey: JSON.stringify([
        projectContextKey, String(studio.projectPath || ""), String(studio.branchName || ""),
        String(studio.revisionId || ""), Number(sampleRate), String(endFrameText),
        !!exportDryStems
    ])
    readonly property string externalConsentContextKey: JSON.stringify([
        projectContextKey, String(studio.projectPath || ""), String(studio.branchName || ""),
        String(studio.revisionId || ""), Number(sampleRate),
        String(startFrameText), String(endFrameText), String(destinationPath()),
        !!exportMasterMix, !!exportMidi, !!exportDryStems, !!exportWetStems,
        !!exportBuses, !!exportFxReturns, !!allTracksSelected,
        allTracksSelected ? [] : selectedTrackIds.slice(),
        String(tailMode), String(fixedTailText), String(minimumTailText),
        String(thresholdDbText), String(quietFramesText), String(maxTailText)
    ])
    property bool externalFrozenConsent: false
    property string externalFrozenConsentContextKey: ""
    property string externalReadinessContextKey: ""
    readonly property var externalReadiness: delivery?.externalSourceReadiness || ({})
    readonly property var externalDependencyDevices: studio.externalRecoveryStatus?.devices || []
    readonly property bool hasUnresolvedExternalDevices:
        !!studio.externalRecoveryStatus?.has_unresolved_external_devices
    property int sampleRate: Number(studio?.project?.sample_rate || 0)
    property bool sampleRateCustomized: false
    property string rangeMode: "project"
    property string startFrameText: "0"
    property string endFrameText: "0"
    property string rangeError: ""
    property string outputParent: ""
    property string exportName: "Delivery"
    property string packPath: ""
    property string restoreArchive: ""
    property string restoreName: "Restored Project"
    property bool restoreAllowMissingAssets: false
    property string packScope: "snapshot"
    property string packMode: "personal"
    property bool packInventoryDirty: true
    property bool packInventoryAutoRefreshPending: false
    readonly property int reviewBranchCount: delivery && delivery.packAssetsBranches ? delivery.packAssetsBranches.length : 0
    readonly property real reviewBranchListUnits: Math.min(82, Math.max(46, reviewBranchCount * 22 + 2))
    readonly property real reviewBranchSectionUnits: Math.min(100, Math.max(70, reviewBranchListUnits + 18))
    property bool allowMissingAssets: false
    property bool confirmNonPortable: false
    property bool manifestExpanded: false
    property bool exportMasterMix: true
    property bool exportMidi: false
    property bool exportDryStems: false
    property bool exportWetStems: false
    property bool exportBuses: false
    property bool exportFxReturns: false
    property string tailMode: "none"
    property string fixedTailText: "0"
    property string minimumTailText: "0"
    property string thresholdDbText: "-80"
    property string quietFramesText: String(sampleRate)
    property bool quietFramesCustomized: false
    property string maxTailText: "0"
    property bool allTracksSelected: true
    property var selectedTrackIds: []
    property var assetDecisions: ({})
    property var availableTracks: {
        const tracks = studio && studio.project && studio.project.tracks ? studio.project.tracks : []
        return tracks.filter(track => track.kind === "instrument" || track.kind === "audio" || track.kind === "bus")
    }

    color: S.panel
    clip: true

    function updateSuggestedRange() {
        if (!delivery) return
        if (rangeMode === "project") {
            startFrameText = "0"
            endFrameText = delivery.suggestedEndFrame(sampleRate)
        } else if (rangeMode === "loop") {
            startFrameText = delivery.frameAtQuarterNotes(studio.loopStartQuarterNotes, sampleRate)
            endFrameText = delivery.frameAtQuarterNotes(studio.loopEndQuarterNotes, sampleRate)
        }
    }
    function useProjectRange() {
        rangeMode = "project"
        rangeError = ""
        updateSuggestedRange()
    }
    function useLoopRange() {
        if (!loopRangeAvailable) return
        rangeMode = "loop"
        rangeError = ""
        updateSuggestedRange()
    }
    function useExactFrames() {
        rangeMode = "frames"
        rangeError = ""
    }
    function commitSampleRate(value) {
        const next = Number(value)
        if (!Number.isInteger(next) || next < 8000 || next > 384000) {
            rangeError = "采样率须为 8,000–384,000 Hz。"
            return
        }
        sampleRateCustomized = true
        sampleRate = next
        rangeError = ""
        updateSuggestedRange()
    }
    function commitStartFrame(value) {
        if (!/^[0-9]+$/.test(value)) { rangeError = "帧位置必须是非负整数。"; return }
        startFrameText = value
        rangeMode = "frames"
        rangeError = ""
    }
    function commitEndFrame(value) {
        if (!/^[0-9]+$/.test(value)) { rangeError = "帧位置必须是非负整数。"; return }
        endFrameText = value
        rangeMode = "frames"
        rangeError = ""
    }
    function rangeInfo() {
        if (!delivery) return ({ valid: false, description: "尚无已提交修订。" })
        return delivery.rangeInfo(startFrameText, endFrameText, sampleRate)
    }
    function rangeDescription() {
        const info = rangeInfo()
        if (!info.valid) return info.description || "请输入有效的半开帧区间。"
        return "帧区间 [" + info.startFrame + ", " + info.endFrame + ")  ·  " + info.frameCount +
               " 帧  ·  小节 " + info.startBar + "–" + info.endBar + "  ·  " + sampleRate + " Hz"
    }
    function refreshExternalReadiness(force) {
        if (!delivery || !visible || !hasUnresolvedExternalDevices || !validRange) return
        if (force) {
            externalFrozenConsent = false
            externalFrozenConsentContextKey = ''
        }
        externalReadinessContextKey = externalReadinessRequestContextKey
        delivery.inspectExternalFrozenSources(endFrameText, sampleRate, exportDryStems, !!force)
    }
    readonly property bool validRange: rangeInfo().valid
    readonly property bool externalReadinessCurrent:
        externalReadinessContextKey === externalReadinessRequestContextKey &&
        !!externalReadiness.available && !externalReadiness.pending &&
        String(externalReadiness.branch || '') === String(studio.branchName || '') &&
        String(externalReadiness.revision_id || '') === String(studio.revisionId || '') &&
        Number(externalReadiness.sample_rate) === Number(sampleRate) &&
        String(externalReadiness.exclusive_end_frame || '') === String(endFrameText) &&
        !!externalReadiness.force_original_sources === !!exportDryStems
    readonly property bool canUseFrozenExternalSources:
        hasUnresolvedExternalDevices && !exportDryStems && validRange &&
        externalReadinessCurrent && !!externalReadiness.ready
    readonly property bool externalFrozenConsentCurrent:
        externalFrozenConsent && externalFrozenConsentContextKey === externalConsentContextKey &&
        canUseFrozenExternalSources
    function externalDependencySummary() {
        return externalDependencyDevices.map(device => {
            const tracks = (device.track_ids || []).map(id =>
                S.byId(studio.project?.tracks || [], id)?.name || id)
            const identity = [String(device.format || '插件').toUpperCase(),
                             String(device.class_id || device.device_id || '未知插件'),
                             '版本 ' + String(device.version || '未知')].join(' · ')
            const policy = device.fallback_policy === 'refuse' ? ' · 策略：拒绝冻结回退' : ''
            return (tracks.length ? tracks.join('、') : '未绑定轨道') + '  /  ' + identity + policy
        }).join('\n')
    }
    function externalReadinessMessage() {
        if (!hasUnresolvedExternalDevices) return ''
        if (!validRange) return '请先修正导出帧区间。'
        if (!externalReadinessCurrent) return '默认拒绝导出。先校验当前工程修订的冻结音频；校验不等于授权。'
        if (externalReadiness.ready)
            return '冻结音频已通过内容校验与离线图编译；仍需逐次明确勾选。'
        const reason = String(externalReadiness.reason || '')
        if (exportDryStems || reason.includes('original-source'))
            return '当前干声/范围需要原插件源；缺失插件不会执行，请取消该选项或修复源。'
        if (reason.includes('frozen-only fallback'))
            return '插件策略拒绝冻结回退；此选项不可用，请取消或在可用环境恢复源。'
        if (reason.includes('no current validated freeze') ||
            reason.includes('freeze dependencies have changed'))
            return '至少一条受影响轨没有当前有效冻结绑定；先修复依赖或取消导出。'
        if (reason.includes('could not verify frozen PCM for '))
            return '冻结音频缺失或 SHA-256 校验失败；请检查工程素材。'
        if (reason.includes('did not compile') || reason.includes('graph'))
            return '冻结音频图与当前工程不兼容；请取消或重新冻结。'
        return '冻结音频预检未通过；请取消导出并检查工程状态。'
    }
    readonly property bool loopRangeAvailable: Number(studio.loopEndQuarterNotes) > Number(studio.loopStartQuarterNotes) &&
                                               Number(studio.loopStartQuarterNotes) >= 0
    function loopRangeLabel() {
        if (!loopRangeAvailable || !delivery) return "当前循环未设置"
        const first = delivery.frameAtQuarterNotes(studio.loopStartQuarterNotes, sampleRate)
        const last = delivery.frameAtQuarterNotes(studio.loopEndQuarterNotes, sampleRate)
        const info = delivery.rangeInfo(first, last, sampleRate)
        return info.valid ? "循环 · 小节 " + info.startBar + "–" + info.endBar : "当前循环无效"
    }
    function isTrackSelected(id) {
        return allTracksSelected || selectedTrackIds.indexOf(id) >= 0
    }
    function toggleTrack(id, checked) {
        let ids = allTracksSelected ? availableTracks.map(track => track.id) : selectedTrackIds.slice(0)
        const index = ids.indexOf(id)
        if (checked && index < 0) ids.push(id)
        if (!checked && index >= 0) ids.splice(index, 1)
        allTracksSelected = ids.length === availableTracks.length
        selectedTrackIds = allTracksSelected ? [] : ids
        if (!allTracksSelected && ids.length === 0) {
            exportMidi = false
            exportDryStems = false
            exportWetStems = false
            exportBuses = false
            exportFxReturns = false
        }
    }
    function reconcileSelectedTracks() {
        if (allTracksSelected) return
        const allowed = availableTracks.map(track => track.id)
        const retained = selectedTrackIds.filter(id => allowed.includes(id))
        if (retained.length === selectedTrackIds.length) return
        selectedTrackIds = retained
        if (retained.length === 0) allTracksSelected = true
    }
    onAvailableTracksChanged: reconcileSelectedTracks()
    onSampleRateChanged: {
        if (!quietFramesCustomized && sampleRate > 0) quietFramesText = String(sampleRate)
        if (visible) Qt.callLater(() => root.refreshExternalReadiness(false))
    }
    onEndFrameTextChanged: if (visible) Qt.callLater(() => root.refreshExternalReadiness(false))
    onExportDryStemsChanged: if (visible) Qt.callLater(() => root.refreshExternalReadiness(false))
    onExternalConsentContextKeyChanged: {
        externalFrozenConsent = false
        externalFrozenConsentContextKey = ''
    }
    onExternalReadinessRequestContextKeyChanged: {
        if (visible) Qt.callLater(() => root.refreshExternalReadiness(false))
    }
    function localPath(url) {
        const encoded = url.toString()
        return encoded.startsWith("file://") ? decodeURIComponent(encoded.slice(7)) : ""
    }
    function parentDirectory() {
        return outputParent.endsWith("/") ? outputParent.slice(0, -1) : outputParent
    }
    function safeChild(name) {
        const value = String(name || "").trim()
        return value && value !== "." && value !== ".." && value.indexOf("/") < 0 && value.indexOf("\\") < 0
            ? value : ""
    }
    function destinationPath() {
        const child = safeChild(exportName)
        return parentDirectory() && child ? parentDirectory() + "/" + child : ""
    }
    function restorePath() {
        const child = safeChild(restoreName)
        return parentDirectory() && child ? parentDirectory() + "/" + child + ".divisi" : ""
    }
    function runExport() {
        if (!delivery || !destinationPath() || !validRange) return
        lastOperationContextKey = projectContextKey
        const useFrozenSources = externalFrozenConsentCurrent
        delivery.startExport({
            startFrame: startFrameText,
            endFrame: endFrameText,
            sampleRate: sampleRate,
            destination: destinationPath(),
            stereoMix: exportMasterMix,
            midi: exportMidi,
            dryStems: exportDryStems,
            wetStems: exportWetStems,
            buses: exportBuses,
            effectReturns: exportFxReturns,
            trackIds: allTracksSelected ? [] : selectedTrackIds,
            tailMode: tailMode,
            tailFrames: tailMode === "threshold" ? minimumTailText : fixedTailText,
            thresholdDb: Number(thresholdDbText),
            quietFrames: quietFramesText,
            maxTailFrames: maxTailText,
            useFrozenExternalSources: useFrozenSources,
            externalConsentRequestKey: useFrozenSources ? String(externalReadiness.request_key || '') : ''
        })
        externalFrozenConsent = false
        externalFrozenConsentContextKey = ''
    }
    function choosePackScope(scope) {
        if (delivery && delivery.busy) return
        packScope = scope
        refreshPackAssets()
    }
    function choosePackMode(mode) {
        if (delivery && delivery.busy) return
        packMode = mode
        refreshPackAssets()
    }
    function schedulePackInventoryScan() {
        packInventoryDirty = true
        packInventoryAutoRefreshPending = true
        assetDecisions = ({})
        confirmNonPortable = false
        if (delivery && visible && !delivery.busy && !delivery.packAssetsBusy)
            packInventoryScanTimer.restart()
    }
    function refreshPackAssets() {
        packInventoryDirty = true
        packInventoryAutoRefreshPending = false
        assetDecisions = ({})
        confirmNonPortable = false
        if (delivery) delivery.previewPackAssets(packScope)
    }
    function decisionFor(hash) {
        return hash ? String(assetDecisions[hash] || "") : ""
    }
    function setAssetDecision(hash, decision) {
        const next = Object.assign({}, assetDecisions)
        next[hash] = decision
        assetDecisions = next
        confirmNonPortable = false
    }
    function selectedHashes(decision) {
        const hashes = []
        const assets = packInventoryReady ? delivery.packAssets : []
        for (let i = 0; i < assets.length; ++i) {
            const asset = assets[i]
            if (asset.validHash && decisionFor(asset.hash) === decision) hashes.push(asset.hash)
        }
        return hashes
    }
    function hasUnverifiedReferences() {
        return packInventoryReady && delivery.packAssets.some(asset => !asset.validHash)
    }
    function needsNonPortableConfirmation() {
        return selectedHashes("exclude").length > 0 || allowMissingAssets
    }
    function allDistributionChoicesResolved() {
        if (!packInventoryReady || !delivery || delivery.packAssetsBusy || delivery.packAssetsError ||
            (packScope === "all" && delivery.packAssetsBranches.length === 0))
            return false
        const assets = delivery.packAssets
        for (let i = 0; i < assets.length; ++i) {
            const asset = assets[i]
            if (asset.validHash && decisionFor(asset.hash) !== "include" && decisionFor(asset.hash) !== "exclude")
                return false
        }
        return true
    }
    function packScopeLabel(scope) {
        if (scope === "history") return "当前历史"
        if (scope === "all") return "全部分支历史（扫描时冻结）"
        return "当前快照"
    }
    function reasonLabel(reason) {
        if (reason === "excluded-reference-only") return "已排除字节，仅保留项目引用"
        if (reason === "missing-or-sha256-mismatch") return "素材缺失或 SHA-256 不匹配"
        if (reason === "external-or-unhashed-reference") return "外部/无哈希引用；未跟随外部路径"
        return "未打包引用 · " + String(reason || "原因未知")
    }
    function projectFileOmissionLabel(reason) {
        if (reason === "private-or-credential") return "私密或凭据文件"
        if (reason === "plugin-binary") return "插件二进制"
        if (reason === "project-files-not-included") return "附属文件未纳入"
        return "其他非分享项目文件"
    }
    function reviewAssetName(asset) {
        const bindings = asset && asset.names ? asset.names : []
        if (!bindings.length) return asset?.name || asset?.assetIds?.[0] || "未命名素材"
        let selected = String(bindings[0])
        for (let i = 0; i < bindings.length; ++i) {
            const candidate = String(bindings[i])
            const pieces = candidate.split(" · ")
            const tail = pieces[pieces.length - 1]
            if (tail.startsWith("MIDI ") || tail.startsWith("波表槽 ") || tail.startsWith("设备素材 ")) {
                selected = candidate
                break
            }
        }
        const parts = selected.split(" · ")
        const tail = parts[parts.length - 1]
        let label = ""
        if (tail.startsWith("MIDI "))
            label = (parts.length > 1 ? parts[parts.length - 2] + " · " : "") + tail
        else if (tail.startsWith("波表槽 "))
            label = (parts.length > 2 && parts[parts.length - 3] === "合成器" ? "合成器 · " : "") + tail
        else if (tail.startsWith("设备素材 "))
            label = tail
        else
            label = parts.slice(-2).join(" · ")
        return label + (bindings.length > 1 ? " · +" + (bindings.length - 1) + "处绑定" : "")
    }
    function openPackReview() {
        if (!canCreatePack) return
        packReview.open()
    }
    function confirmPack() {
        const included = packMode === "distribution" ? selectedHashes("include") : []
        const excluded = packMode === "distribution" ? selectedHashes("exclude") : []
        const allowMissing = allowMissingAssets || (packMode === "distribution" && excluded.length > 0)
        lastOperationContextKey = projectContextKey
        delivery.createPackScoped(destinationPackPath(), packScope, packMode === "distribution",
                                  included, excluded, allowMissing, true)
        packReview.close()
    }
    function destinationPackPath() {
        return packPath.trim()
    }
    function runRestore() {
        if (delivery && restoreArchive && restorePath()) {
            lastOperationContextKey = projectContextKey
            delivery.restorePack(restoreArchive, restorePath(), restoreAllowMissingAssets)
        }
    }
    readonly property bool packInventoryReady: !!delivery && !packInventoryDirty &&
        !delivery.packAssetsBusy && !delivery.packAssetsError &&
        delivery.packAssetsScope === packScope && delivery.packAssetsRevision === studio.revisionId
    readonly property bool canCreatePack: packInventoryReady && !delivery.busy && destinationPackPath().length > 0 &&
        (packScope !== "all" || delivery.packAssetsBranches.length > 0) &&
        (!hasUnverifiedReferences() || allowMissingAssets ||
         (packMode === "distribution" && selectedHashes("exclude").length > 0)) &&
        (packMode !== "distribution" || allDistributionChoicesResolved())
    function resetForProjectContext() {
        packInventoryScanTimer.stop()
        if (packReview.opened) packReview.close()
        outputFolderDialog.close()
        packSaveDialog.close()
        restoreOpenDialog.close()
        lastOperationContextKey = ""
        rangeMode = "project"
        sampleRateCustomized = false
        sampleRate = Number(studio.project?.sample_rate || 0)
        startFrameText = "0"; endFrameText = "0"; rangeError = ""
        outputParent = ""; exportName = "Delivery"
        packPath = ""; restoreArchive = ""; restoreName = "Restored Project"
        restoreAllowMissingAssets = false
        packScope = "snapshot"; packMode = "personal"
        packInventoryDirty = true; packInventoryAutoRefreshPending = true
        allowMissingAssets = false; confirmNonPortable = false
        manifestExpanded = false; assetDecisions = ({})
        exportMasterMix = true; exportMidi = false; exportDryStems = false
        exportWetStems = false; exportBuses = false; exportFxReturns = false
        tailMode = "none"; fixedTailText = "0"; minimumTailText = "0"
        thresholdDbText = "-80"; quietFramesCustomized = false; quietFramesText = String(sampleRate); maxTailText = "0"
        allTracksSelected = true; selectedTrackIds = []
        externalFrozenConsent = false
        externalFrozenConsentContextKey = ''
        externalReadinessContextKey = ''
        updateSuggestedRange()
        if (visible && delivery && !delivery.busy && !delivery.packAssetsBusy)
            packInventoryScanTimer.restart()
    }

    Component.onCompleted: {
        observedProjectContextKey = projectContextKey
        updateSuggestedRange()
        if (studio.loopEnabled && loopRangeAvailable) useLoopRange()
        if (visible) refreshPackAssets()
        if (visible) refreshExternalReadiness(false)
    }
    onProjectContextKeyChanged: {
        if (!observedProjectContextKey) {
            observedProjectContextKey = projectContextKey
            return
        }
        if (observedProjectContextKey === projectContextKey) return
        observedProjectContextKey = projectContextKey
        resetForProjectContext()
    }
    onVisibleChanged: {
        if (!visible) {
            packInventoryScanTimer.stop()
            if (packReview.opened) packReview.close()
            outputFolderDialog.close()
            packSaveDialog.close()
            restoreOpenDialog.close()
            allowMissingAssets = false
            confirmNonPortable = false
            externalFrozenConsent = false
            externalFrozenConsentContextKey = ''
            restoreAllowMissingAssets = false
        } else if (packInventoryDirty) {
            packInventoryAutoRefreshPending = true
            if (delivery && !delivery.busy && !delivery.packAssetsBusy)
                packInventoryScanTimer.restart()
        }
        if (visible) Qt.callLater(() => root.refreshExternalReadiness(false))
    }
    Timer {
        id: packInventoryScanTimer
        interval: 220
        repeat: false
        onTriggered: {
            if (!root.visible || !root.packInventoryAutoRefreshPending || !root.delivery) return
            if (root.delivery.busy || root.delivery.packAssetsBusy) return
            root.refreshPackAssets()
        }
    }
    Connections {
        target: root.studio
        function onProjectChanged() {
            if (packReview.opened) packReview.close()
            if (!root.sampleRateCustomized && Number(root.studio.project?.sample_rate) > 0)
                root.sampleRate = Number(root.studio.project.sample_rate)
            if (root.rangeMode === "project") root.updateSuggestedRange()
            root.schedulePackInventoryScan()
        }
        function onLoopChanged() {
            if (root.rangeMode === "loop") root.updateSuggestedRange()
        }
        function onRevisionChanged() {
            if (packReview.opened) packReview.close()
            root.assetDecisions = ({})
            root.confirmNonPortable = false
            if (root.rangeMode === "loop") root.updateSuggestedRange()
            root.schedulePackInventoryScan()
        }
    }
    Connections {
        target: root.delivery
        function onChanged() {
            if (!root.delivery) return
            if (!root.delivery.packAssetsScope) {
                root.packInventoryDirty = true
                const scanError = root.delivery.packAssetsError
                const stalePin = scanError.indexOf("工程修订已变化") >= 0 ||
                                 scanError.indexOf("扫描期间工程修订发生变化") >= 0 ||
                                 scanError.indexOf("已审阅分支已变更") >= 0
                if (!root.packInventoryAutoRefreshPending)
                    root.packInventoryAutoRefreshPending = !scanError || stalePin
                root.assetDecisions = ({})
                root.confirmNonPortable = false
                if (packReview.opened) packReview.close()
            } else if (!root.delivery.packAssetsBusy && !root.delivery.packAssetsError &&
                       root.delivery.packAssetsScope === root.packScope &&
                       root.delivery.packAssetsRevision === root.studio.revisionId) {
                root.packInventoryDirty = false
                root.packInventoryAutoRefreshPending = false
            }
            if (root.packInventoryAutoRefreshPending && root.visible &&
                !root.delivery.busy && !root.delivery.packAssetsBusy)
                packInventoryScanTimer.restart()
        }
    }

    ColumnLayout {
        anchors.fill: parent
        anchors.margins: 9 * root.densityScale
        spacing: 8 * root.densityScale

        RowLayout {
            Layout.fillWidth: true
            spacing: 8 * root.densityScale
            Rectangle { Layout.preferredWidth: 3 * root.densityScale; Layout.preferredHeight: 32 * root.densityScale; radius: 2; color: S.amber }
            ColumnLayout {
                Layout.fillWidth: true
                spacing: 0
                Ink { text: "交付 · 固定修订"; color: S.ink; font.pixelSize: 15; font.weight: Font.DemiBold; Layout.preferredHeight: 20 * root.densityScale }
                Ink {
                    Layout.fillWidth: true
                    text: root.studio.projectName + "  ·  " + root.studio.branchName + " / " + root.studio.revisionId
                    color: S.sub
                    numeric: true
                    font.pixelSize: 11
                    elide: Text.ElideMiddle
                }
            }
            Pad {
                objectName: "delivery.cancel"
                label: "取消渲染"
                hint: "仅导出渲染可中断；Journal 打包/恢复无法中断"
                checked: root.delivery && root.delivery.busy && root.delivery.cancellable
                accent: S.red
                pixels: 12
                Layout.preferredHeight: 28 * root.densityScale
                enabled: root.delivery && root.delivery.busy && root.delivery.cancellable
                onClicked: root.delivery.cancel()
            }
        }

        ScrollView {
            id: scroll
            Layout.fillWidth: true
            Layout.fillHeight: true
            clip: true
            ScrollBar.vertical: ScrollBar {
                width: 9 * root.densityScale
                id: verticalScroll
                contentItem: Rectangle { radius: 4; color: verticalScroll.active ? S.dim : S.line }
            }
            ColumnLayout {
                width: scroll.availableWidth
                spacing: 8 * root.densityScale

                Rectangle {
                    Layout.fillWidth: true
                    implicitHeight: exportLayout.implicitHeight + 14 * root.densityScale
                    color: S.panel
                    radius: 6 * root.densityScale
                    border.color: S.line
                    ColumnLayout {
                        id: exportLayout
                        anchors.fill: parent
                        anchors.margins: 8 * root.densityScale
                        spacing: 6 * root.densityScale
                        RowLayout {
                            Layout.fillWidth: true
                            Ink { text: "音频 · 分轨 · MIDI"; color: S.ink; font.pixelSize: 14; font.weight: Font.DemiBold }
                            Item { Layout.fillWidth: true }
                            Ink { text: "输出采样率"; color: S.sub; font.pixelSize: 12 }
                            Entry {
                                objectName: "delivery.sampleRate"
                                Layout.preferredWidth: 112 * root.densityScale
                                Layout.preferredHeight: 27 * root.densityScale
                                value: String(root.sampleRate)
                                display: value + " Hz"
                                numeric: true
                                pixels: 12
                                base: S.recess
                                hint: "8000–384000 Hz；更改后会保留小节范围或精确帧设置"
                                onCommit: next => root.commitSampleRate(next)
                            }
                        }
                        Flow {
                            Layout.fillWidth: true
                            spacing: 5 * root.densityScale
                            Pad {
                                objectName: "delivery.range.project"
                                label: "全工程"
                                hint: "从工程第 0 帧导出至非参考轨道的结束位置"
                                checked: root.rangeMode === "project"
                                solid: checked
                                accent: S.amber
                                pixels: 12
                                implicitHeight: 27 * root.densityScale
                                onClicked: root.useProjectRange()
                            }
                            Pad {
                                objectName: "delivery.range.loop"
                                label: root.loopRangeLabel()
                                hint: "按传输栏当前循环区间选择半开帧范围"
                                checked: root.rangeMode === "loop"
                                solid: checked
                                accent: S.amber
                                pixels: 12
                                implicitHeight: 27 * root.densityScale
                                enabled: root.loopRangeAvailable
                                onClicked: root.useLoopRange()
                            }
                            Pad {
                                objectName: "delivery.range.frames"
                                label: "精确帧"
                                hint: "手动输入半开帧区间 [start,end)"
                                checked: root.rangeMode === "frames"
                                solid: checked
                                accent: S.amber
                                pixels: 12
                                implicitHeight: 27 * root.densityScale
                                onClicked: root.useExactFrames()
                            }
                            Ink {
                                Layout.fillWidth: true
                                text: root.rangeDescription()
                                color: root.validRange ? S.mint : S.red
                                numeric: true
                                font.pixelSize: 12
                                wrapMode: Text.Wrap
                            }
                        }
                        RowLayout {
                            visible: root.rangeMode === "frames"
                            Layout.fillWidth: true
                            spacing: 5 * root.densityScale
                            Ink { text: "起始帧"; color: S.sub; font.pixelSize: 12 }
                            Entry {
                                objectName: "delivery.startFrame"
                                Layout.preferredWidth: 154 * root.densityScale
                                Layout.preferredHeight: 26 * root.densityScale
                                value: root.startFrameText
                                numeric: true
                                pixels: 12
                                base: S.recess
                                hint: "包含此帧；非负整数"
                                onCommit: next => root.commitStartFrame(next)
                            }
                            Ink { text: "结束帧（不含）"; color: S.sub; font.pixelSize: 12 }
                            Entry {
                                objectName: "delivery.endFrame"
                                Layout.preferredWidth: 154 * root.densityScale
                                Layout.preferredHeight: 26 * root.densityScale
                                value: root.endFrameText
                                numeric: true
                                pixels: 12
                                base: S.recess
                                hint: "半开区间结束帧；必须大于起始帧"
                                onCommit: next => root.commitEndFrame(next)
                            }
                            Ink { text: root.rangeError; color: S.red; font.pixelSize: 12; Layout.fillWidth: true; wrapMode: Text.Wrap }
                        }
                        Flow {
                            Layout.fillWidth: true
                            spacing: 4 * root.densityScale
                            Repeater {
                                model: [
                                    { key: "exportMasterMix", label: "立体声母带" },
                                    { key: "exportMidi", label: "MIDI" },
                                    { key: "exportDryStems", label: "干声分轨" },
                                    { key: "exportWetStems", label: "湿声分轨" },
                                    { key: "exportBuses", label: "总线" },
                                    { key: "exportFxReturns", label: "效果返回" }
                                ]
                                delegate: DeliveryArtifactOption {
                                    required property var modelData
                                    studio: root.studio
                                    densityScale: root.densityScale
                                    objectName: "delivery.export." + modelData.key
                                    label: modelData.label
                                    hint: modelData.key === "exportMasterMix" ? "独立选择完整工程立体声母带" : "选择此类独立交付产物"
                                    optionEnabled: modelData.key === "exportMasterMix" ||
                                                   (root.availableTracks.length > 0 && (root.allTracksSelected || root.selectedTrackIds.length > 0))
                                    checked: root[modelData.key]
                                    onToggled: checked => root[modelData.key] = checked
                                }
                            }
                        }
                        Rectangle {
                            objectName: "delivery.externalRecovery"
                            visible: root.hasUnresolvedExternalDevices
                            Layout.fillWidth: true
                            implicitHeight: externalRecoveryLayout.implicitHeight + 12 * root.densityScale
                            radius: 5 * root.densityScale
                            color: S.recess
                            border.color: root.canUseFrozenExternalSources ? S.mint : S.line
                            ColumnLayout {
                                id: externalRecoveryLayout
                                anchors.fill: parent
                                anchors.margins: 6 * root.densityScale
                                spacing: 4 * root.densityScale
                                RowLayout {
                                    Layout.fillWidth: true
                                    Ink {
                                        text: "缺失插件 · 默认拒绝导出"
                                        color: S.red; font.pixelSize: 12; font.weight: Font.DemiBold
                                    }
                                    Item { Layout.fillWidth: true }
                                    Pad {
                                        objectName: "delivery.externalFrozenRefresh"
                                        label: "校验冻结音频"
                                        pixels: 11; Layout.preferredHeight: 25 * root.densityScale
                                        enabled: root.delivery && !root.delivery.busy && root.validRange
                                        hint: "只校验当前修订的冻结 PCM 与离线图，不加载插件、不授予导出同意"
                                        onClicked: root.refreshExternalReadiness(true)
                                    }
                                }
                                Ink {
                                    objectName: "delivery.externalDependencies"
                                    Layout.fillWidth: true
                                    text: root.externalDependencySummary()
                                    color: S.sub; font.pixelSize: 11; wrapMode: Text.Wrap
                                }
                                RowLayout {
                                    Layout.fillWidth: true
                                    Ink {
                                        objectName: "delivery.externalReadinessStatus"
                                        Layout.fillWidth: true
                                        text: root.externalReadinessMessage()
                                        color: root.canUseFrozenExternalSources ? S.mint : S.sub
                                        font.pixelSize: 11; wrapMode: Text.Wrap
                                    }
                                    Pad {
                                        objectName: "delivery.externalFrozenConsent"
                                        label: root.externalFrozenConsentCurrent ? "本次已同意" : "仅用已验证冻结轨"
                                        checked: root.externalFrozenConsentCurrent
                                        enabled: root.canUseFrozenExternalSources
                                        solid: checked; accent: S.amber; pixels: 11
                                        Layout.preferredHeight: 27 * root.densityScale
                                        hint: enabled ? "仅对此工程修订与当前导出范围生效；提交后立即重置" :
                                            "冻结源未通过完整 PCM/图验证，或所选选项需要原设备源"
                                        onClicked: {
                                            root.externalFrozenConsent = !root.externalFrozenConsentCurrent
                                            root.externalFrozenConsentContextKey =
                                                root.externalFrozenConsent ? root.externalConsentContextKey : ''
                                        }
                                    }
                                }
                            }
                        }
                        Ink {
                            Layout.fillWidth: true
                            text: root.allTracksSelected ? "分轨/MIDI：所有可导出轨道；母带始终是完整工程混音。参考轨不会导出。" :
                                  (root.selectedTrackIds.length === 0 ? "未选轨道：仅可导出母带。" :
                                   "分轨/MIDI 仅作用于所选轨道；参考轨不会导出。")
                            color: S.sub
                            font.pixelSize: 11
                            wrapMode: Text.Wrap
                        }
                        Flow {
                            Layout.fillWidth: true
                            spacing: 3 * root.densityScale
                            Repeater {
                                model: root.availableTracks
                                delegate: Pad {
                                    required property var modelData
                                    required property int index
                                    objectName: "delivery.track." + modelData.id
                                    label: (root.isTrackSelected(modelData.id) ? "✓ " : "") + modelData.name + " · " + (S.kinds[modelData.kind] || modelData.kind)
                                    hint: "切换此轨道的分轨/MIDI 包含状态；参考轨始终排除"
                                    checked: root.isTrackSelected(modelData.id)
                                    solid: checked
                                    accent: S.trackColor(modelData, index)
                                    pixels: 11
                                    implicitHeight: 26 * root.densityScale
                                    onClicked: root.toggleTrack(modelData.id, !checked)
                                }
                            }
                            Ink {
                                visible: root.availableTracks.length === 0
                                text: "此修订没有可导出的乐器、音频或总线轨道。"
                                color: S.dim
                                font.pixelSize: 12
                            }
                        }
                        Flow {
                            Layout.fillWidth: true
                            spacing: 5 * root.densityScale
                            Pad { objectName: "delivery.tail.none"; label: "不加尾音"; checked: root.tailMode === "none"; solid: checked; accent: S.lilac; pixels: 11; implicitHeight: 25 * root.densityScale; onClicked: root.tailMode = "none" }
                            Pad { objectName: "delivery.tail.fixed"; label: "固定尾音"; checked: root.tailMode === "fixed"; solid: checked; accent: S.lilac; pixels: 11; implicitHeight: 25 * root.densityScale; onClicked: root.tailMode = "fixed" }
                            Pad { objectName: "delivery.tail.threshold"; label: "阈值收尾"; checked: root.tailMode === "threshold"; solid: checked; accent: S.lilac; pixels: 11; implicitHeight: 25 * root.densityScale; onClicked: root.tailMode = "threshold" }
                            Entry {
                                visible: root.tailMode === "fixed"
                                objectName: "delivery.fixedTailFrames"
                                Layout.preferredWidth: 150 * root.densityScale
                                implicitHeight: 25 * root.densityScale
                                value: root.fixedTailText
                                display: "固定 " + value + " 帧"
                                numeric: true; pixels: 11; base: S.recess
                                hint: "固定尾音长度（帧）"
                                onCommit: next => root.fixedTailText = next
                            }
                            Entry {
                                visible: root.tailMode === "threshold"
                                objectName: "delivery.minimumTailFrames"
                                Layout.preferredWidth: 148 * root.densityScale
                                implicitHeight: 25 * root.densityScale
                                value: root.minimumTailText
                                display: "最短 " + value + " 帧"
                                numeric: true; pixels: 11; base: S.recess
                                onCommit: next => root.minimumTailText = next
                            }
                            Entry {
                                visible: root.tailMode === "threshold"
                                objectName: "delivery.thresholdDb"
                                Layout.preferredWidth: 110 * root.densityScale
                                implicitHeight: 25 * root.densityScale
                                value: root.thresholdDbText
                                display: "阈值 " + value + " dBFS"
                                numeric: true; pixels: 11; base: S.recess
                                onCommit: next => root.thresholdDbText = next
                            }
                            Entry {
                                visible: root.tailMode === "threshold"
                                objectName: "delivery.quietFrames"
                                Layout.preferredWidth: 130 * root.densityScale
                                implicitHeight: 25 * root.densityScale
                                value: root.quietFramesText
                                display: "静音 " + value + " 帧"
                                numeric: true; pixels: 11; base: S.recess
                                onCommit: next => { root.quietFramesText = next; root.quietFramesCustomized = true }
                            }
                            Entry {
                                visible: root.tailMode !== "none"
                                objectName: "delivery.maxTailFrames"
                                Layout.preferredWidth: 170 * root.densityScale
                                implicitHeight: 25 * root.densityScale
                                value: root.maxTailText
                                display: "最大 " + value + " 帧（0=安全上限）"
                                numeric: true; pixels: 11; base: S.recess
                                onCommit: next => root.maxTailText = next
                            }
                        }
                        RowLayout {
                            Layout.fillWidth: true
                            spacing: 5 * root.densityScale
                            Entry {
                                objectName: "delivery.outputName"
                                Layout.preferredWidth: 170 * root.densityScale
                                Layout.preferredHeight: 27 * root.densityScale
                                value: root.exportName
                                display: root.exportName || "输出目录名"
                                pixels: 12; base: S.recess
                                hint: "新建的交付子目录名称；不会覆盖已有文件"
                                onCommit: next => root.exportName = next
                            }
                            Entry {
                                objectName: "delivery.outputParent"
                                Layout.fillWidth: true
                                Layout.preferredHeight: 27 * root.densityScale
                                value: root.outputParent
                                display: root.outputParent || "选择现有输出父目录"
                                pixels: 11; base: S.recess
                                hint: "父目录；完整路径仅供本机 Studio 使用"
                                onCommit: next => root.outputParent = next
                            }
                            Pad {
                                objectName: "delivery.chooseOutputParent"
                                label: "选择目录…"
                                hint: "选择输出父目录；导出器只创建一个新子目录"
                                pixels: 12; Layout.preferredHeight: 27 * root.densityScale; accent: S.amber
                                onClicked: outputFolderDialog.open()
                            }
                            Pad {
                                objectName: "delivery.startExport"
                                label: "开始导出"
                                checked: true; solid: true; accent: S.amber
                                pixels: 12; Layout.preferredHeight: 29 * root.densityScale
                                enabled: root.delivery && !root.delivery.busy && root.destinationPath() !== "" &&
                                         root.validRange && (root.exportMasterMix || root.exportMidi || root.exportDryStems || root.exportWetStems || root.exportBuses || root.exportFxReturns)
                                hint: "以当前提交修订执行离线导出；目标已存在时拒绝覆盖"
                                onClicked: root.runExport()
                            }
                        }
                    }
                }

                GridLayout {
                    Layout.fillWidth: true
                    columns: width > 1180 ? 2 : 1
                    columnSpacing: 8 * root.densityScale
                    rowSpacing: 8 * root.densityScale

                    Rectangle {
                        Layout.fillWidth: true
                        color: S.panel
                        radius: 6 * root.densityScale
                        border.color: root.packMode === "distribution" ? S.lilac : S.line
                        implicitHeight: packLayout.implicitHeight + 14 * root.densityScale
                        ColumnLayout {
                            id: packLayout
                            anchors.fill: parent
                            anchors.margins: 8 * root.densityScale
                            spacing: 6 * root.densityScale
                            RowLayout {
                                Layout.fillWidth: true
                                Ink { text: "打包方式"; color: S.ink; font.pixelSize: 14; font.weight: Font.DemiBold }
                                Item { Layout.fillWidth: true }
                                Pad {
                                    objectName: "delivery.pack.mode.personal"
                                    label: "个人完整备份"
                                    checked: root.packMode === "personal"
                                    solid: checked; accent: S.mint; pixels: 12; Layout.preferredHeight: 27 * root.densityScale
                                    hint: "不排除任何素材；默认严格校验所有托管字节"
                                    onClicked: root.choosePackMode("personal")
                                }
                                Pad {
                                    objectName: "delivery.pack.mode.distribution"
                                    label: "分发包 · 逐项审阅"
                                    checked: root.packMode === "distribution"
                                    solid: checked; accent: S.lilac; pixels: 12; Layout.preferredHeight: 27 * root.densityScale
                                    hint: "每个有效 SHA-256 都必须明确选择纳入字节或仅引用排除"
                                    onClicked: root.choosePackMode("distribution")
                                }
                            }
                            Ink {
                                Layout.fillWidth: true
                                text: root.packMode === "personal"
                                      ? "个人备份会打入范围内的全部可验证素材；这不是分发许可判断。"
                                      : "分发包不自动勾选素材；逐哈希选择纳入字节或仅引用，外部路径绝不跟随。"
                                color: root.packMode === "distribution" ? S.amber : S.sub
                                font.pixelSize: 12
                                wrapMode: Text.Wrap
                            }
                            Ink {
                                Layout.fillWidth: true
                                text: "包会保留 notes/、scripts/、plugin-states/ 中可共享的普通文件；凭据/私密对话/插件二进制不分享，cache/ 与 exports/ 不入包。若有省略，须接受非便携；本地 Save As 不增加确认。"
                                color: S.sub
                                font.pixelSize: 11
                                wrapMode: Text.Wrap
                            }
                            Flow {
                                Layout.fillWidth: true
                                spacing: 4 * root.densityScale
                                Pad { objectName: "delivery.pack.scope.snapshot"; label: "当前修订"; checked: root.packScope === "snapshot"; solid: checked; accent: S.amber; pixels: 11; implicitHeight: 26 * root.densityScale; onClicked: root.choosePackScope("snapshot") }
                                Pad { objectName: "delivery.pack.scope.history"; label: "当前历史"; checked: root.packScope === "history"; solid: checked; accent: S.amber; pixels: 11; implicitHeight: 26 * root.densityScale; onClicked: root.choosePackScope("history") }
                                Pad { objectName: "delivery.pack.scope.all"; label: "全部分支历史"; checked: root.packScope === "all"; solid: checked; accent: S.amber; pixels: 11; implicitHeight: 26 * root.densityScale; onClicked: root.choosePackScope("all") }
                                Ink {
                                    Layout.fillWidth: true
                                    text: root.packScopeLabel(root.packScope)
                                    color: S.sub
                                    font.pixelSize: 11
                                    wrapMode: Text.Wrap
                                }
                            }
                            RowLayout {
                                Layout.fillWidth: true
                                Ink {
                                    Layout.fillWidth: true
                                    text: root.delivery && root.delivery.packAssetsBusy
                                          ? "正在只读扫描所选范围的素材…"
                                          : root.packInventoryReady
                                            ? "素材清单 · " + root.delivery.packAssets.length + " 个唯一引用 · " +
                                              (root.packScope === "all"
                                               ? root.delivery.packAssetsBranches.length + " 个冻结分支头"
                                               : "固定修订 " + String(root.delivery.packAssetsRevision).slice(0, 12))
                                            : "素材清单待扫描 · 当前修订 " +
                                              (root.studio.revisionId ? String(root.studio.revisionId).slice(0, 12) : "尚未就绪")
                                    font.pixelSize: 12
                                }
                                Pad {
                                    objectName: "delivery.pack.refreshAssets"
                                    label: "重新扫描"
                                    hint: "按选定范围重新枚举只读 Journal 快照"
                                    pixels: 11; Layout.preferredHeight: 25 * root.densityScale; accent: S.amber
                                    enabled: root.delivery && !root.delivery.busy
                                    onClicked: root.refreshPackAssets()
                                }
                            }
                            Ink {
                                visible: root.delivery && root.delivery.packAssetsError.length > 0
                                Layout.fillWidth: true
                                text: root.delivery ? root.delivery.packAssetsError : ""
                                color: S.red
                                font.pixelSize: 12
                                wrapMode: Text.Wrap
                            }
                            ListView {
                                id: assetList
                                Layout.fillWidth: true
                                Layout.preferredHeight: Math.min(Math.max(contentHeight, 42 * root.densityScale), 250 * root.densityScale)
                                clip: true
                                spacing: 4 * root.densityScale
                                model: root.packInventoryReady ? root.delivery.packAssets : []
                                delegate: DeliveryAssetChoice {
                                    width: assetList.width
                                    studio: root.studio
                                    densityScale: root.densityScale
                                    distribution: root.packMode === "distribution"
                                    scope: root.packScope
                                    decision: root.decisionFor(modelData.hash)
                                    onChoiceChanged: (hash, choice) => root.setAssetDecision(hash, choice)
                                }
                                ScrollBar.vertical: ScrollBar {
                                    width: 8 * root.densityScale
                                    id: assetVerticalScroll
                                    contentItem: Rectangle { radius: 4; color: assetVerticalScroll.active ? S.dim : S.line }
                                }
                            }
                            Ink {
                                visible: root.hasUnverifiedReferences() && !root.allowMissingAssets &&
                                         !(root.packMode === "distribution" && root.selectedHashes("exclude").length > 0)
                                Layout.fillWidth: true
                                text: "发现无有效 SHA-256 的外部/缺失引用；不会跟随外部路径。若要保留引用，须明确启用“允许缺失引用”，并在最终确认中接受非便携。"
                                color: S.amber
                                font.pixelSize: 11
                                wrapMode: Text.Wrap
                            }
                            Ink {
                                visible: root.packInventoryReady && root.delivery.packAssets.length === 0
                                Layout.fillWidth: true
                                text: "此范围没有素材引用；仍会记录范围与修订。"
                                color: S.dim
                                font.pixelSize: 12
                            }
                            RowLayout {
                                Layout.fillWidth: true
                                spacing: 6 * root.densityScale
                                Pad {
                                    objectName: "delivery.pack.allowMissing"
                                    label: root.allowMissingAssets ? "允许省略" : "严格校验"
                                    checked: root.allowMissingAssets
                                    solid: checked
                                    accent: root.allowMissingAssets ? S.red : S.mint
                                    pixels: 11; Layout.preferredHeight: 27 * root.densityScale
                                    hint: "明确允许缺失/损坏素材或非分享文件被省略；摘要仅列原因和数量，不含路径"
                                    onClicked: {
                                        root.allowMissingAssets = !root.allowMissingAssets
                                        root.confirmNonPortable = false
                                    }
                                }
                                Ink {
                                    Layout.fillWidth: true
                                    text: root.needsNonPortableConfirmation()
                                          ? "本包可能省略缺失素材、私密/凭据内容或插件二进制；最终确认后明确标记非便携。"
                                          : root.hasUnverifiedReferences()
                                            ? "外部/无哈希引用不会被跟随；须先明确接受非便携。"
                                            : "Journal 校验托管素材哈希；未推断分发许可。非分享附属文件默认不入包。"
                                    color: S.amber
                                    font.pixelSize: 11
                                    wrapMode: Text.Wrap
                                }
                            }
                            RowLayout {
                                Layout.fillWidth: true
                                Entry {
                                    objectName: "delivery.pack.destination"
                                    Layout.fillWidth: true
                                    Layout.preferredHeight: 27 * root.densityScale
                                    value: root.packPath
                                    display: root.packPath || "新建 .divisipack 路径"
                                    pixels: 11; base: S.recess
                                    hint: "目标文件必须不存在；Journal 不会覆盖已有包"
                                    onCommit: next => root.packPath = next
                                }
                                Pad {
                                    objectName: "delivery.pack.chooseDestination"
                                    label: "选择包路径…"
                                    pixels: 11; Layout.preferredHeight: 27 * root.densityScale; accent: S.amber
                                    onClicked: packSaveDialog.open()
                                }
                                Pad {
                                    objectName: "delivery.pack.create"
                                    label: "检查并继续…"
                                    checked: true; solid: true; accent: S.amber
                                    pixels: 12; Layout.preferredHeight: 29 * root.densityScale
                                    enabled: root.canCreatePack
                                    hint: "先查看将纳入/排除的素材和历史范围，再明确确认"
                                    onClicked: root.openPackReview()
                                }
                            }
                        }
                    }

                    Rectangle {
                        Layout.fillWidth: true
                        color: S.panel
                        radius: 6 * root.densityScale
                        border.color: S.line
                        implicitHeight: restoreLayout.implicitHeight + 14 * root.densityScale
                        ColumnLayout {
                            id: restoreLayout
                            anchors.fill: parent
                            anchors.margins: 8 * root.densityScale
                            spacing: 6 * root.densityScale
                            Ink { text: "校验并恢复到新位置"; color: S.ink; font.pixelSize: 14; font.weight: Font.DemiBold }
                            Ink {
                                Layout.fillWidth: true
                                text: "校验包成员与 SHA-256 后恢复；不会打开恢复工程或更改当前工程。"
                                color: S.sub; font.pixelSize: 12; wrapMode: Text.Wrap
                            }
                            RowLayout {
                                Layout.fillWidth: true
                                Entry {
                                    objectName: "delivery.restore.archive"
                                    Layout.fillWidth: true
                                    Layout.preferredHeight: 27 * root.densityScale
                                    value: root.restoreArchive
                                    display: root.restoreArchive || "选择待校验的 .divisipack"
                                    pixels: 11; base: S.recess
                                    onCommit: next => root.restoreArchive = next
                                }
                                Pad { objectName: "delivery.restore.chooseArchive"; label: "选择包…"; pixels: 11; Layout.preferredHeight: 27 * root.densityScale; onClicked: restoreOpenDialog.open() }
                            }
                            RowLayout {
                                Layout.fillWidth: true
                                Entry {
                                    objectName: "delivery.restore.name"
                                    Layout.preferredWidth: 190 * root.densityScale
                                    Layout.preferredHeight: 27 * root.densityScale
                                    value: root.restoreName
                                    display: root.restoreName || "新工程目录名"
                                    pixels: 11; base: S.recess
                                    onCommit: next => root.restoreName = next
                                }
                                Entry {
                                    objectName: "delivery.restore.parent"
                                    Layout.fillWidth: true
                                    Layout.preferredHeight: 27 * root.densityScale
                                    value: root.outputParent
                                    display: root.outputParent || "恢复父目录"
                                    pixels: 11; base: S.recess
                                    onCommit: next => root.outputParent = next
                                }
                                Pad { objectName: "delivery.restore.chooseParent"; label: "选择父目录…"; pixels: 11; Layout.preferredHeight: 27 * root.densityScale; onClicked: outputFolderDialog.open() }
                            }
                            Ink {
                                Layout.fillWidth: true
                                text: root.restorePath() || "目标目录必须是新位置；当前工程保持不变。"
                                color: S.dim; font.pixelSize: 11; elide: Text.ElideMiddle
                            }
                            Pad {
                                objectName: "delivery.restore.allowMissing"
                                label: root.restoreAllowMissingAssets ? "接受非便携" : "严格校验"
                                checked: root.restoreAllowMissingAssets
                                solid: checked
                                accent: checked ? S.red : S.mint
                                pixels: 11; Layout.preferredHeight: 27 * root.densityScale
                                hint: "非便携包中的素材或未分享文件保持缺失；摘要仅显示原因和数量"
                                onClicked: root.restoreAllowMissingAssets = !root.restoreAllowMissingAssets
                            }
                            Pad {
                                objectName: "delivery.restore.start"
                                label: "校验并恢复"
                                checked: true; solid: true; accent: S.amber
                                pixels: 12; Layout.preferredHeight: 29 * root.densityScale
                                enabled: root.delivery && !root.delivery.busy && root.restoreArchive.trim().length > 0 && root.restorePath().length > 0
                                onClicked: root.runRestore()
                            }
                        }
                    }
                }

                Rectangle {
                    Layout.fillWidth: true
                    color: S.panel
                    radius: 6 * root.densityScale
                    border.color: S.line
                    implicitHeight: resultLayout.implicitHeight + 14 * root.densityScale
                    ColumnLayout {
                        id: resultLayout
                        anchors.fill: parent
                        anchors.margins: 8 * root.densityScale
                        spacing: 5 * root.densityScale
                        RowLayout {
                            Layout.fillWidth: true
                            Ink { text: "任务与结果"; color: S.ink; font.pixelSize: 14; font.weight: Font.DemiBold }
                            Item { Layout.fillWidth: true }
                            Ink {
                                text: root.delivery && root.delivery.busy
                                    ? (root.operationContextCurrent ? "处理中 · 后台执行" : "另一工程任务仍在后台执行")
                                    : ""
                                color: S.amber; font.pixelSize: 11
                            }
                        }
                        Ink {
                            objectName: "delivery.status"
                            Layout.fillWidth: true
                            text: !root.delivery ? "交付控制器不可用。" : root.operationContextCurrent
                                  ? root.delivery.statusText : root.delivery.busy
                                  ? "另一工程的交付任务仍在后台执行；当前面板不显示其结果。"
                                  : "当前工程尚无交付任务。"
                            color: S.ink; font.pixelSize: 12; wrapMode: Text.Wrap
                        }
                        ProgressBar {
                            objectName: "delivery.progress"
                            Layout.fillWidth: true
                            visible: root.delivery && root.operationContextCurrent && root.delivery.busy
                            indeterminate: root.delivery && root.operationContextCurrent && root.delivery.busy && root.delivery.progress <= 0
                            value: root.delivery && root.operationContextCurrent ? root.delivery.progress : 0
                            background: Rectangle { color: S.recess; radius: 3 }
                            contentItem: Item {
                                Rectangle {
                                    width: parent.width * (root.delivery ? root.delivery.progress : 0)
                                    height: parent.height
                                    radius: 3
                                    color: S.mint
                                }
                            }
                        }
                        Ink {
                            objectName: "delivery.error"
                            Layout.fillWidth: true
                            visible: root.delivery && root.operationContextCurrent && root.delivery.errorText.length > 0
                            text: root.delivery && root.operationContextCurrent ? root.delivery.errorText : ""
                            color: S.red; font.pixelSize: 12; wrapMode: Text.Wrap
                        }
                        Ink {
                            visible: root.delivery && root.currentResult.type === "export"
                            Layout.fillWidth: true
                            text: root.delivery && root.currentResult.type === "export"
                                  ? "导出目录：" + root.currentResult.directory + "  ·  [" + root.currentResult.startFrame + ", " + root.currentResult.endFrame + ") = " + root.currentResult.frameCount + " 帧 @ " + root.currentResult.sampleRate + " Hz"
                                  : ""
                            color: S.mint; font.pixelSize: 12; wrapMode: Text.Wrap
                        }
                        Repeater {
                            model: root.delivery && root.currentResult.type === "export" ? root.currentResult.artifacts || [] : []
                            delegate: Ink {
                                required property var modelData
                                Layout.fillWidth: true
                                text: modelData.kindLabel + (modelData.trackName ? " · " + modelData.trackName : "") + " · " + modelData.fileName + " · " + modelData.frames + " 帧 · 峰值 " + Number(modelData.peak).toFixed(4)
                                color: S.ink; font.pixelSize: 11; elide: Text.ElideMiddle
                            }
                        }
                        Ink {
                            visible: root.delivery && root.currentResult.type === "export" && root.currentResult.nonAdditiveReasons && root.currentResult.nonAdditiveReasons.length > 0
                            Layout.fillWidth: true
                            text: root.delivery && root.currentResult.type === "export"
                                  ? "分轨不可加和，无法重建母带：" + root.currentResult.nonAdditiveReasons.join("、") : ""
                            color: S.amber; font.pixelSize: 12; wrapMode: Text.Wrap
                        }
                        Ink {
                            visible: root.delivery && root.currentResult.type === "pack"
                            Layout.fillWidth: true
                            text: root.delivery && root.currentResult.type === "pack"
                                  ? (root.currentResult.portable ? "可移植 · Journal 哈希校验通过" : "非便携 · 缺失素材或未分享文件见下方") + "  ·  " + root.packScopeLabel(root.currentResult.scope) + "  ·  " + (root.currentResult.artifact || "")
                                  : ""
                            color: root.delivery && root.currentResult.portable ? S.mint : S.amber
                            font.pixelSize: 12; wrapMode: Text.Wrap
                        }
                        Repeater {
                            model: root.delivery && root.currentResult.type === "pack" ? root.currentResult.pinnedBranches || [] : []
                            delegate: Ink {
                                required property var modelData
                                Layout.fillWidth: true
                                text: "固定分支 HEAD · " + modelData.name + " → " + modelData.headRevision
                                color: S.mint; numeric: true; font.pixelSize: 11; elide: Text.ElideMiddle
                            }
                        }
                        Repeater {
                            model: root.delivery && root.currentResult.type === "pack" ? root.currentResult.excludedAssetHashes || [] : []
                            delegate: Ink {
                                required property var modelData
                                Layout.fillWidth: true
                                text: "仅引用排除 SHA-256 · " + modelData
                                color: S.lilac; numeric: true; font.pixelSize: 11; elide: Text.ElideMiddle
                            }
                        }
                        Repeater {
                            model: root.delivery && root.currentResult.type === "pack" ? root.currentResult.includedAssets || [] : []
                            delegate: Ink {
                                required property var modelData
                                Layout.fillWidth: true
                                text: "已纳入字节 · " + modelData.name +
                                      " · 绑定 " + (modelData.bindings || []).join("；") +
                                      " · ID " + (modelData.assetIds || []).join("、") +
                                      " · SHA-256 " + modelData.contentHash
                                color: S.mint; font.pixelSize: 11; wrapMode: Text.Wrap; elide: Text.ElideNone
                            }
                        }
                        Repeater {
                            model: root.delivery && root.currentResult.type === "pack" ? root.currentResult.unbundledAssets || [] : []
                            delegate: Ink {
                                required property var modelData
                                Layout.fillWidth: true
                                text: root.reasonLabel(modelData.reason) + " · " + modelData.name +
                                      " · ID " + modelData.assetId + " · " + (modelData.contentHash || "无哈希")
                                color: modelData.reason === "excluded-reference-only" ? S.lilac : S.amber
                                font.pixelSize: 11; wrapMode: Text.Wrap
                            }
                        }
                        Repeater {
                            model: root.delivery && root.currentResult.type === "pack" ? root.currentResult.unbundledFiles || [] : []
                            delegate: Ink {
                                required property var modelData
                                Layout.fillWidth: true
                                text: root.projectFileOmissionLabel(modelData.reason) + " · " +
                                      modelData.count + " 个（名称不显示）"
                                color: S.amber
                                font.pixelSize: 11
                                wrapMode: Text.Wrap
                                elide: Text.ElideNone
                            }
                        }
                        Ink {
                            visible: root.delivery && root.currentResult.type === "restore"
                            Layout.fillWidth: true
                            text: root.delivery && root.currentResult.type === "restore"
                                  ? (root.currentResult.portable ? "恢复完成 · 哈希校验通过" : "恢复完成 · 非便携素材/文件需修复") + "  ·  " + root.currentResult.destination + "  ·  当前工程未改变"
                                  : ""
                            color: root.delivery && root.currentResult.portable ? S.mint : S.amber
                            font.pixelSize: 12; wrapMode: Text.Wrap
                        }
                        Repeater {
                            model: root.delivery && root.currentResult.type === "restore" ? root.currentResult.unbundledFiles || [] : []
                            delegate: Ink {
                                required property var modelData
                                Layout.fillWidth: true
                                text: root.projectFileOmissionLabel(modelData.reason) + " · " +
                                      modelData.count + " 个未恢复（名称不显示）"
                                color: S.amber
                                font.pixelSize: 11
                                wrapMode: Text.Wrap
                                elide: Text.ElideNone
                            }
                        }
                        Ink {
                            visible: root.delivery && root.currentResult.type === "export" && root.currentResult.referenceTracksIncluded
                            text: "安全检查告警：清单报告了参考轨数据。"
                            color: S.red; font.pixelSize: 12
                        }
                        Ink {
                            visible: root.delivery && root.currentResult.type === "export"
                            text: "清单 · 修订 " + (root.delivery ? root.currentResult.revisionId : "") + " · 种子 " + (root.delivery && root.currentResult.manifest ? root.currentResult.manifest.renderSeed : "")
                            color: S.sub; numeric: true; font.pixelSize: 11
                        }
                        Pad {
                            visible: root.delivery && root.currentResult.type === "export"
                            label: root.manifestExpanded ? "收起清单细节" : "查看完整 manifest.json"
                            checked: root.manifestExpanded; accent: S.amber; flat: true; pixels: 11
                            onClicked: root.manifestExpanded = !root.manifestExpanded
                        }
                        ScrollView {
                            visible: root.manifestExpanded && root.delivery && root.currentResult.type === "export"
                            Layout.fillWidth: true
                            Layout.preferredHeight: 150 * root.densityScale
                            clip: true
                            background: Rectangle { color: S.recess; radius: 4; border.color: S.line }
                            TextArea {
                                readOnly: true
                                wrapMode: TextEdit.NoWrap
                                selectByMouse: true
                                color: S.ink
                                selectedTextColor: S.edge
                                selectionColor: S.amber
                                font.family: S.mono
                                font.pixelSize: 11
                                background: Rectangle { color: "transparent" }
                                text: root.delivery && root.currentResult.manifest
                                      ? JSON.stringify(root.currentResult.manifest, null, 2) : ""
                            }
                        }
                    }
                }
            }
        }
    }


    DockPopup {
        id: packReview
        parent: Overlay.overlay
        anchors.centerIn: parent
        width: Math.max(480, Math.min(880, parent ? parent.width / Math.max(scale, 0.85) - 32 : 880))
        height: Math.max(360, Math.min(650, parent ? parent.height / Math.max(scale, 0.85) - 32 : 650))
        padding: 12
        modal: true
        focus: true
        closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside
        background: Rectangle { color: S.panel; radius: 7; border.color: S.line }
        ColumnLayout {
            anchors.fill: parent
            spacing: 7 * root.densityScale
            Ink { text: "确认创建打包"; color: S.ink; font.pixelSize: 16; font.weight: Font.DemiBold }
            Ink {
                Layout.fillWidth: true
                text: (root.packMode === "personal" ? "个人备份" : "分发包") +
                      " · " + root.packScopeLabel(root.packScope) +
                      " · 修订 " + String(root.studio.revisionId || "尚未就绪").slice(0, 12)
                color: S.sub; numeric: true; font.pixelSize: 12; wrapMode: Text.Wrap
            }
            Ink {
                Layout.fillWidth: true
                text: "目标文件 · " + root.destinationPackPath()
                color: S.ink; numeric: true; font.pixelSize: 11; elide: Text.ElideMiddle
            }
            Ink {
                Layout.fillWidth: true
                text: root.needsNonPortableConfirmation()
                      ? "已选仅引用/允许省略；确认后包将标记非便携。私密、凭据和插件二进制不会入包，路径不会写入清单。"
                      : "哈希逐项显示纳入/仅引用决定。若发现需省略的非分享附属文件，严格模式会拒绝打包；外部路径绝不跟随。"
                color: root.packMode === "distribution" ? S.amber : S.sub
                font.pixelSize: 12; wrapMode: Text.Wrap
            }
            ColumnLayout {
                visible: root.packScope === "all" && root.packInventoryReady
                Layout.fillWidth: true
                Layout.fillHeight: false
                Layout.minimumHeight: visible ? root.reviewBranchSectionUnits * root.densityScale : 0
                Layout.preferredHeight: visible ? root.reviewBranchSectionUnits * root.densityScale : 0
                Layout.maximumHeight: visible ? root.reviewBranchSectionUnits * root.densityScale : 0
                spacing: 3 * root.densityScale
                Ink {
                    Layout.fillWidth: true
                    text: "冻结分支 HEAD · 有变化时 Journal 会拒绝并要求重扫"
                    color: S.amber
                    font.pixelSize: 11
                }
                ListView {
                    id: branchReviewList
                    objectName: "delivery.pack.review.branches"
                    Layout.fillWidth: true
                    Layout.fillHeight: false
                    Layout.minimumHeight: root.reviewBranchListUnits * root.densityScale
                    Layout.preferredHeight: root.reviewBranchListUnits * root.densityScale
                    Layout.maximumHeight: root.reviewBranchListUnits * root.densityScale
                    clip: true
                    spacing: 1 * root.densityScale
                    model: root.packInventoryReady && root.delivery ? root.delivery.packAssetsBranches : []
                    delegate: Rectangle {
                        required property var modelData
                        id: branchReviewRow
                        objectName: "delivery.pack.review.branch." + modelData.name
                        width: Math.max(0, ListView.view.width - 14 * root.densityScale)
                        height: 21 * root.densityScale
                        color: S.light
                        radius: 3
                        RowLayout {
                            anchors.fill: parent
                            anchors.margins: 4 * root.densityScale
                            Ink {
                                Layout.preferredWidth: 190 * root.densityScale
                                text: branchReviewRow.modelData.name
                                color: S.ink
                                font.pixelSize: 11
                                elide: Text.ElideRight
                            }
                            Ink {
                                Layout.fillWidth: true
                                text: branchReviewRow.modelData.headRevision
                                color: S.mint
                                numeric: true
                                font.pixelSize: 11
                                elide: Text.ElideMiddle
                                ToolTip.text: branchReviewRow.modelData.headRevision
                                ToolTip.visible: branchHeadHover.hovered
                                ToolTip.delay: 500
                                HoverHandler { id: branchHeadHover }
                            }
                        }
                    }
                    ScrollBar.vertical: ScrollBar {
                        id: branchReviewScroll
                        width: 12 * root.densityScale
                        policy: ScrollBar.AsNeeded
                        visible: branchReviewList.contentHeight > branchReviewList.height + 1
                        background: Rectangle {
                            radius: 6 * root.densityScale
                            color: S.recess
                            border.color: S.line
                        }
                        contentItem: Rectangle {
                            implicitWidth: 8 * root.densityScale
                            radius: 4 * root.densityScale
                            color: S.amber
                        }
                    }
                }
            }
            Ink {
                visible: root.packInventoryReady && root.delivery.packAssets.length === 0
                Layout.fillWidth: true
                Layout.fillHeight: true
                Layout.minimumHeight: 130 * root.densityScale
                text: "此范围没有素材引用；仍会记录修订与分支头。"
                color: S.dim
                horizontalAlignment: Text.AlignHCenter
            }
            ListView {
                id: assetReviewList
                objectName: "delivery.pack.review.assets"
                visible: root.packInventoryReady && root.delivery.packAssets.length > 0
                Layout.fillWidth: true
                Layout.fillHeight: true
                Layout.minimumHeight: 80 * root.densityScale
                Layout.preferredHeight: 300 * root.densityScale
                clip: true
                spacing: 4 * root.densityScale
                model: root.packInventoryReady ? root.delivery.packAssets : []
                delegate: Rectangle {
                    required property var modelData
                    id: assetReviewRow
                    property string stableKey: modelData.validHash ? modelData.hash : (modelData.assetIds?.[0] || "unknown")
                    property string choice: modelData.validHash ? root.decisionFor(modelData.hash) : ""
                    objectName: "delivery.pack.review.asset." + stableKey
                    width: Math.max(0, ListView.view.width - 14 * root.densityScale)
                    height: 58 * root.densityScale
                    color: choice === "exclude" ? Qt.alpha(S.lilac, 0.16)
                         : choice === "include" ? Qt.alpha(S.mint, 0.10) : S.light
                    border.width: choice === "exclude" ? 2 * root.densityScale : choice === "include" ? root.densityScale : 0
                    border.color: choice === "exclude" ? S.lilac : S.mint
                    radius: 4
                    ColumnLayout {
                        anchors.fill: parent
                        anchors.margins: 6 * root.densityScale
                        spacing: 2 * root.densityScale
                        RowLayout {
                            Layout.fillWidth: true
                            Ink {
                                id: assetReviewName
                                Layout.fillWidth: true
                                text: root.reviewAssetName(assetReviewRow.modelData)
                                color: assetReviewRow.choice === "exclude" ? S.lilac
                                     : assetReviewRow.choice === "include" ? S.mint : S.ink
                                font.pixelSize: 12
                                font.weight: Font.DemiBold
                                elide: Text.ElideRight
                                ToolTip.text: (assetReviewRow.modelData.names || []).join("；")
                                ToolTip.visible: reviewNameHover.hovered
                                ToolTip.delay: 500
                                HoverHandler { id: reviewNameHover }
                            }
                            Ink {
                                Layout.preferredWidth: 178 * root.densityScale
                                text: root.packMode === "personal" ? "个人备份 · 纳入字节"
                                      : assetReviewRow.choice === "exclude" ? "仅引用排除"
                                      : assetReviewRow.choice === "include" ? "纳入字节"
                                      : "尚未决定"
                                color: assetReviewRow.choice === "exclude" ? S.lilac
                                     : assetReviewRow.choice === "include" || root.packMode === "personal" ? S.mint : S.red
                                font.pixelSize: 11
                                font.weight: assetReviewRow.choice === "exclude" ? Font.DemiBold : Font.Medium
                                horizontalAlignment: Text.AlignRight
                                elide: Text.ElideRight
                            }
                        }
                        Ink {
                            Layout.fillWidth: true
                            text: assetReviewRow.modelData.validHash ? assetReviewRow.modelData.hash
                                  : "无有效 SHA-256 · " + (assetReviewRow.modelData.assetIds || []).join("、")
                            color: assetReviewRow.modelData.validHash ? S.mint : S.amber
                            numeric: true
                            font.pixelSize: 11
                            wrapMode: Text.NoWrap
                            elide: assetReviewRow.modelData.validHash ? Text.ElideNone : Text.ElideMiddle
                        }
                    }
                }
                ScrollBar.vertical: ScrollBar {
                    id: assetReviewScroll
                    width: 12 * root.densityScale
                    policy: ScrollBar.AsNeeded
                    visible: assetReviewList.contentHeight > assetReviewList.height + 1
                    background: Rectangle {
                        radius: 6 * root.densityScale
                        color: S.recess
                        border.color: S.line
                    }
                    contentItem: Rectangle {
                        implicitWidth: 8 * root.densityScale
                        radius: 4 * root.densityScale
                        color: S.amber
                    }
                }
            }
            RowLayout {
                Layout.fillWidth: true
                Ink {
                    Layout.fillWidth: true
                    text: "将纳入 " + (root.packMode === "distribution" ? root.selectedHashes("include").length : (root.delivery ? root.delivery.packAssets.filter(a => a.validHash).length : 0)) +
                          " 个哈希 · 仅引用排除 " + (root.packMode === "distribution" ? root.selectedHashes("exclude").length : 0) +
                          " 个哈希 · 未验证引用 " + (root.delivery ? root.delivery.packAssets.filter(a => !a.validHash).length : 0)
                    color: S.amber; font.pixelSize: 12; wrapMode: Text.Wrap
                }
                Pad {
                    objectName: "delivery.pack.review.nonPortableConfirm"
                    visible: root.needsNonPortableConfirmation()
                    label: root.confirmNonPortable ? "已确认：包将标记为非便携" : "我确认允许缺失/仅引用会使包非便携"
                    checked: root.confirmNonPortable
                    solid: checked
                    accent: S.red
                    pixels: 11
                    Layout.preferredHeight: 28 * root.densityScale
                    hint: "仅在最终确认创建后，才提交 allowMissingAssets 与哈希排除策略"
                    onClicked: root.confirmNonPortable = !root.confirmNonPortable
                }
                Pad { objectName: "delivery.pack.review.cancel"; label: "返回审阅"; pixels: 12; Layout.preferredHeight: 30 * root.densityScale; onClicked: packReview.close() }
                Pad {
                    objectName: "delivery.pack.review.confirm"
                    label: "明确确认并创建"
                    checked: true; solid: true; accent: S.amber; pixels: 12; Layout.preferredHeight: 30 * root.densityScale
                    enabled: root.canCreatePack && (!root.needsNonPortableConfirmation() || root.confirmNonPortable)
                    hint: "只在此明确确认后，才向 Journal 提交范围与哈希排除策略"
                    onClicked: root.confirmPack()
                }
            }
        }
    }

    FolderDialog {
        id: outputFolderDialog
        title: "选择输出父目录"
        onAccepted: root.outputParent = root.localPath(selectedFolder)
    }
    FileDialog {
        id: packSaveDialog
        title: "选择新建打包文件"
        fileMode: FileDialog.SaveFile
        nameFilters: ["Divisi 打包 (*.divisipack)", "所有文件 (*)"]
        onAccepted: root.packPath = root.localPath(selectedFile)
    }
    FileDialog {
        id: restoreOpenDialog
        title: "选择待校验的 Divisi 打包"
        fileMode: FileDialog.OpenFile
        nameFilters: ["Divisi 打包 (*.divisipack)", "所有文件 (*)"]
        onAccepted: root.restoreArchive = root.localPath(selectedFile)
    }
}
