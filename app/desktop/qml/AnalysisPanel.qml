pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import "Style.js" as S

Rectangle {
    id: root
    objectName: "analysis.panel"
    required property var studio
    property real densityScale: 1
    property var track
    property var device
    property var selectedClip
    property color accent: S.amber
    property real timeOrigin: 0
    property real visibleStartQuarterNotes: 0
    property real pixelsPerQuarter: 1
    property real snapQuarterNotes: 0
    property var reviewRange: null
    signal rangeSelected(real startFrame, real endFrame)
    signal viewportRequested(real start, real scale)
    signal compareRequested()
    signal editReference(string clipId)
    color: S.panel
    clip: true

    readonly property var host: studio.review
    readonly property var result: !host?.blind && host?.analysis || ({})
    readonly property string jobId: result.jobId || ""
    readonly property bool complete: !!jobId && !!result.observation_id
    readonly property var capture: !host?.blind && host?.tap || ({})
    readonly property bool busy: live ? !!host?.tapBusy : !!host?.analysisBusy
    readonly property string problem: (live ? host?.tapError : host?.analysisError) || ""
    readonly property bool extraTap: sources.internalVoice || sources.scalar
    readonly property bool frozen: result.frame_count === 1 && result.taps?.length > 1
    readonly property string signalPoint: sources.scalar ? sources.device?.id || "" : sources.tap
    readonly property string signalKind: {
        if (sources.source === "master") return "master"
        if (sources.probeSignal) return "probe"
        if (sources.isDevice) return "device"
        return sources.track?.kind === "bus" ? "bus" : "track"
    }
    readonly property string context: sources.reference ? "reference" : sources.source === "master" || sources.probeSignal ? "mix" : sources.context
    readonly property var requestedSignal: host?.analysisProvenance?.requestedContext
    readonly property string requestedContext: requestedSignal?.context || ""
    readonly property bool stale: !!host?.analysisStale || (complete && (result.revision !== studio.revisionId || result.branch !== studio.branchName))
    readonly property bool changed: complete && (result.frame_start !== sources.effectiveStart || result.frame_end !== sources.effectiveEnd
        || (requestedSignal?.tap || result.signal_point) !== signalPoint || result.channel !== sources.channel || result.revision !== sources.revision
        || (!!requestedContext && requestedContext !== context)
        || (result.taps?.[0]?.probe_id || "") !== (extraTap ? sources.tap : "")
        || (!!stft && (stft.fft_size !== sources.fft || stft.hop_size !== sources.hop)))
    readonly property var stft: result.views?.find(a => a.view === "spectrum")?.coordinate_transform?.stft
    readonly property var views: [{value:"waveform",label:"波形"},{value:"spectrum",label:"时频谱"},{value:"phase",label:"相位"},
                                  {value:"piano_roll",label:"钢琴卷帘"},{value:"automation",label:"自动化"},
                                  {value:"device_chain",label:"设备链"},{value:"mixer",label:"混音台"}]
    readonly property var pages: (frozen ? [] : views).concat([{value:"routing", label:"路由"}])
        .concat(result.taps?.length ? [{value:"tap", label:"探针"}] : [])
    property string viewKey: "waveform"
    readonly property var artifact: result.views?.find(a => a.view === viewKey)
    readonly property url imageUri: complete && artifact?.artifact_id ? host.imageUri(jobId, artifact.artifact_id) : ""
    readonly property bool hasAudio: complete && !!result.artifacts?.some(a => a.mime_type === "audio/wav")
    property real marker: -1
    property bool live: false
    property bool showSource: true
    readonly property var monitorReference: {
        if (host?.blind || host?.monitorActive || host?.tapBusy || host?.analysisBusy
                || live || !sources.reference || !sources.current) return null
        const referenceTrack = sources.track
        if (!referenceTrack?.id || referenceTrack.kind !== "reference") return null
        const work = Number(sources.workBeat)
        const reference = Number(sources.refBeat)
        const offset = reference - work
        if (!Number.isSafeInteger(work) || work < 0 ||
                !Number.isSafeInteger(reference) || reference < 0 ||
                !Number.isSafeInteger(offset)) return null
        const context = { track_id: String(referenceTrack.id), work_frame: work,
                          reference_frame: reference, offset_frames: offset }
        if (selectedClip?.id && selectedClip.id === studio.selectedClipId &&
                selectedClip.track_id === referenceTrack.id &&
                studio.selectedTrackId === referenceTrack.id)
            context.clip_id = String(selectedClip.id)
        const requested = host?.analysisProvenance?.requestedContext
        const signal = result?.signal || ({})
        const start = Number(result?.frame_start)
        const end = Number(result?.frame_end)
        const rate = Number(result?.sample_rate)
        if (complete && !host?.analysisStale && Number.isSafeInteger(marker) && marker >= 0 &&
                Number.isSafeInteger(start) && Number.isSafeInteger(end) &&
                end > start && marker >= start && marker < end &&
                rate === sources.rate && result.projectEpoch === studio.projectEpoch &&
                result.project_id === studio.project?.id &&
                result.branch === studio.branchName && result.revision === studio.revisionId &&
                requested?.context === "reference" && signal.kind === "track" &&
                signal.track_id === referenceTrack.id)
            context.marker_frame = marker
        return context
    }
    property bool showReadouts: width >= 1120
    readonly property bool hasReadouts: !live && complete && showReadouts
    readonly property bool narrow: width < 1100
    readonly property int bar: Math.max(37, Math.round(40 * densityScale))
    readonly property int padding: Math.round(8 * densityScale)
    readonly property string caption: {
        if (sources.editing) return "按回车确认，Esc 放弃修改"
        if (problem) return "任务未完成 · " + problem
        if (busy) return live ? "正在捕获…" + (capture.tap_id ? "  ·  保留上次结果" : "")
            : "分析中  " + Math.round(100 * host.analysisProgress) + "%" + (complete ? "  ·  保留上次结果" : "")
        if (sources.issue) return sources.issue
        if (live && capture.tap_id) return "上次捕获  ·  " + capture.source_id + "  /  " + capture.revision
        if (live) return "实时 · 250 ms  /  " + sources.tap
        if (!complete) return "待分析  ·  " + sources.rangeText
        if (frozen) return (stale ? "历史快照  ·  " : "") + "声部冻结  ·  帧 " + result.frame_start
        return (stale ? "历史快照  ·  " : changed ? "设置已变 · 上次观测  ·  " : "已完成  ·  ") + result.signal_point + "  /  " + result.channel
    }
    function locate(start, end) {
        const first = sources.quarterNotesAtFrame(start)
        const last = sources.quarterNotesAtFrame(end)
        if (sources.clockAvailable && sources.current && last > first)
            viewportRequested(first, (width - timeOrigin) / (last - first))
    }
    function setLive(next) {
        if (live && !next && host.tapBusy) host.cancelTap()
        live = next
    }
    function freezeVoice() {
        if (!host || host.blind || live || busy || !sources.internalVoice || !sources.device) return
        const frame = sources.freezeFrame
        if (!Number.isSafeInteger(frame) || frame < 0) return
        // This one-frame job replaces, never supplements, a prior observation.
        // It does not change the review range, playback, or subscriber state.
        host.requestAnalysis({
            branch: studio.branchName, revision: sources.revision,
            window: {startFrame:frame, endFrame:frame + 1, sampleRate:sources.rate},
            signal: {kind:"device", tap:sources.device.id, channel:"stereo", context:"mix"},
            render: {mode:"offline"}, modalities: ["routing"], views: [],
            taps: sources.voiceReadings.map(field => sources.slotPrefix + sources.suffix(field[0])),
            tap_preview_points: 1
        })
    }
    function submit() {
        if (busy) {
            if (live) host.cancelTap()
            else host.cancelAnalysis()
            return
        }
        if (!host || host.blind || sources.issue) return
        if (live) {
            host.requestTap({nodeId:sources.tap, durationMs:250})
            return
        }
        const request = {
            branch: studio.branchName, revision: sources.revision,
            window: {startFrame:sources.effectiveStart, endFrame:sources.effectiveEnd, sampleRate:sources.rate},
            signal: {kind:signalKind, tap:signalPoint, channel:sources.channel, context:context},
            render: {mode:"offline"},
            modalities: sources.scalar
                ? ["audio", "metrics", "routing", "envelope"] : ["audio", "metrics", "routing"],
            views: views.map(item => item.value),
            taps: extraTap ? [sources.tap] : [],
            fftSize: sources.fft, hopSize: sources.hop
        }
        if (extraTap) request.tap_preview_points = 256
        rangeSelected(sources.start, sources.end)
        host.requestAnalysis(request)
    }
    onReviewRangeChanged: if (reviewRange && sources) sources.manualRange = null
    onJobIdChanged: {
        marker = result.frame_count === 1 && result.taps?.length > 1 ? result.frame_start : -1
        if (result.taps?.[0]?.kind === "scalar") viewKey = "tap"
        else if (viewKey === "tap" && !result.taps?.length) viewKey = "waveform"
    }
    onVisibleChanged: if (!visible && host?.tapBusy) host.cancelTap()
    Connections {
        target: root.host || null
        function onProjectEpochChanged() {
            root.live = false; root.viewKey = "waveform"; root.marker = -1; sources.reset()
        }
    }
    Rectangle {
        id: toolbar
        width: parent.width; height: root.bar
        color: S.recess
        Row {
            id: left
            x: root.padding; y: (parent.height - 28) / 2; spacing: 4
            Pad {
                objectName: "analysis.settings"; icon: "mix"; label: root.narrow ? "" : "设置"; hint: "显示信号和选区设置"
                checked: sources.visible; flat: true
                onClicked: { root.showSource = !sources.visible; if (root.showSource && root.narrow) root.showReadouts = false }
            }
            Pad { objectName: "analysis.offline"; label: "精确离线"; checked: !root.live; flat: true; onClicked: root.setLive(false) }
            Pad { objectName: "analysis.live"; label: "实时探针"; checked: root.live; flat: true; onClicked: root.setLive(true) }
            Pad {
                objectName: "analysis.run"
                label: root.busy ? "取消" : root.live ? "捕获" : "分析选区"
                icon: root.busy ? "stop" : "scope"; checked: true; solid: true
                enabled: !!root.host && !root.host.blind && (root.busy || (!sources.editing && !sources.issue))
                hint: root.busy ? "取消任务，保留上一份完整观测" : root.live ? "只捕获一次，不启动播放" : "从固定版本预滚，生成同一时间窗的全部视图"
                onClicked: root.submit()
            }
        }
        Ink {
            objectName: "analysis.status"
            x: left.x + left.width + 10; width: Math.max(0, right.x - x - 6); height: parent.height
            text: root.caption; font.pixelSize: 12
            color: root.problem || sources.issue ? S.red : root.busy || (!root.live && (root.stale || root.changed)) ? S.amber : S.sub
            ToolTip.text: text; ToolTip.visible: truncated && statusHover.hovered
            HoverHandler { id: statusHover }
        }
        Row {
            id: right
            anchors.right: parent.right; anchors.rightMargin: root.padding
            y: (parent.height - 28) / 2; spacing: 4
            Pad {
                objectName: "analysis.readouts"; icon: "grid"; label: root.narrow ? "" : "读数"; hint: "测量 / 观测记录"
                flat: true; checked: root.hasReadouts; visible: !root.live && root.complete
                onClicked: { root.showReadouts = !root.showReadouts; if (root.showReadouts && root.narrow) root.showSource = false }
            }
            Pad {
                objectName: "analysis.audition"
                visible: !root.live && root.hasAudio
                label: root.host?.monitorActive ? "退出试听" : "试听"
                hint: root.host?.monitorActive ? "停止独立试听，回到主监听" : "播放这份观测的音频，不改变主播放头"
                icon: root.host?.monitorActive ? "stop" : "play"
                checked: !!root.host?.monitorActive; accent: S.mint
                onClicked: root.host.monitorActive ? root.host.stopMonitor() : root.host.auditionAnalysis()
            }
            Pad {
                objectName: "analysis.compare"; label: "对比试听"; tint: S.lilac
                enabled: !sources.rangeIssue && !sources.editing; visible: !root.live
                hint: "带作品选区进入分支对比；不会自动播放"
                onClicked: { root.rangeSelected(sources.start, sources.end); root.compareRequested() }
            }
        }
        Rectangle {
            y: parent.height - 2; height: 2; color: S.amber
            visible: !root.live && root.busy
            width: parent.width * (root.host?.analysisProgress || 0)
        }
    }
    AnalysisSources {
        id: sources
        desk: root
        y: root.bar; height: parent.height - y
        width: Math.round(251 + (root.densityScale - 1) * 62)
        visible: root.showSource && !(root.hasReadouts && root.narrow)
    }
    Rectangle {
        id: stage
        x: sources.visible ? sources.width : 0
        y: root.bar; height: parent.height - y
        width: parent.width - x - (readouts.visible ? readouts.width : 0)
        color: S.recess; clip: true
        Column {
            id: empty
            visible: !root.live && !root.complete
            width: Math.max(200, Math.min(526, parent.width - 32))
            anchors.centerIn: parent; spacing: parent.height < 240 ? 4 : 11
            Ink {
                width: parent.width; color: root.problem || sources.issue ? S.red : S.ink
                font.pixelSize: 17; font.weight: Font.DemiBold
                text: root.busy ? "正在生成同步观测…" : root.problem ? "本次观测未完成" : sources.issue || "从同一段声音观察工程"
            }
            Ink {
                width: parent.width; wrapMode: Text.Wrap; maximumLineCount: parent.parent.height < 210 ? 2 : 5
                color: S.sub; text: root.problem || (root.busy ? "离线渲染不会移动主播放头。" : "选择信号和时间窗，再点「分析选区」。切换波形、频谱和音符时，帧标记会保留。")
            }
            Rectangle { width: parent.width; height: 1; color: S.line }
            Ink { width: parent.width; text: sources.tap + "   /   " + sources.channel + "     ·     " + sources.rangeText; color: S.mint; font.pixelSize: 12 }
        }
        Item {
            anchors.fill: parent
            visible: !root.live && root.complete
            Rectangle {
                id: tabbar
                height: 37; width: parent.width; color: S.panel
                Row {
                    id: tabs
                    x: 5; y: 4; spacing: 2
                    visible: width + 96 < parent.width
                    Repeater {
                        model: root.pages
                        Pad {
                            required property var modelData
                            objectName: "analysis.view." + modelData.value
                            label: modelData.label; checked: root.viewKey === modelData.value; flat: true
                            onClicked: root.viewKey = modelData.value
                        }
                    }
                }
                AnalysisPicker {
                    id: viewPicker
                    objectName: "analysis.viewPicker"; x: 6; y: 4; width: 125
                    visible: !tabs.visible; options: root.pages; value: root.viewKey
                    onChosen: next => root.viewKey = next
                }
                Ink {
                    x: (tabs.visible ? tabs.width : viewPicker.width) + 18
                    width: Math.max(0, parent.width - x - 8); height: parent.height
                    color: root.stale || root.changed ? S.amber : S.sub; font.pixelSize: 12
                    text: (root.stale ? "历史版本 · " : "") + (root.result.revision || "") + "   /   " + (root.result.observation_id || "")
                    elide: Text.ElideMiddle
                }
            }
            AnalysisViewer {
                id: viewer
                visible: root.viewKey !== "routing" && root.viewKey !== "tap"
                anchors.fill: parent; anchors.topMargin: tabbar.height
                imageInfo: root.artifact
                canMatch: !root.stale && sources.clockAvailable && sources.current
                          && root.timeOrigin > 0 && root.result.sample_rate === sources.rate
                arrangementOrigin: root.timeOrigin - stage.x
                arrangementStartX: arrangementOrigin +
                    (sources.quarterNotesAtFrame(root.result.frame_start) - root.visibleStartQuarterNotes) *
                    root.pixelsPerQuarter
                arrangementEndX: arrangementOrigin +
                    (sources.quarterNotesAtFrame(root.result.frame_end) - root.visibleStartQuarterNotes) *
                    root.pixelsPerQuarter
                onMatchRequested: {
                    if (arrangementOrigin < 48) root.showSource = false
                    if (arrangementOrigin > width - 250) root.showReadouts = false
                    alignRulers = true
                    zoomCenter(1)
                    const first = sources.quarterNotesAtFrame(root.result.frame_start)
                    const last = sources.quarterNotesAtFrame(root.result.frame_end)
                    if (last > first)
                        root.viewportRequested(first, rulerWidth / (last - first))
                }
                imageUrl: root.imageUri
                marker: root.marker
                onMarked: frame => root.marker = frame
                onSpanSelected: (first, last) => {
                    sources.useRange(first - sources.offset, last - sources.offset)
                    if (!sources.rangeIssue) root.rangeSelected(sources.start, sources.end)
                    root.showSource = true
                    if (root.narrow) root.showReadouts = false
                }
            }
            ListView {
                id: routes
                objectName: "analysis.routes"
                readonly property var graph: root.result.outputs?.routing
                anchors.fill: parent; anchors.topMargin: tabbar.height
                visible: root.viewKey === "routing"
                clip: true
                boundsBehavior: Flickable.StopAtBounds
                ScrollBar.vertical: ScrollBar { width: 7 }
                model: visible ? graph?.edges || [] : []
                header: Ink {
                    x: 12; width: routes.width - 24; height: 40
                    text: routes.graph ? "主总线  " + routes.graph.master_track_id + "    ·    "
                        + routes.graph.nodes.length + " 节点    /    " + routes.count + " 条连接"
                        + (routes.graph.truncated ? "   ·   路由仅部分列出" : "") : "本次未提供路由"
                    color: routes.graph?.truncated ? S.amber : S.sub
                }
                delegate: Rectangle {
                    id: edge
                    required property var modelData
                    required property int index
                    readonly property var node: S.byId(routes.graph.nodes, modelData.from_id)
                    readonly property bool sidechain: modelData.kind === "sidechain"
                    width: routes.width - 8; height: Math.max(56, names.implicitHeight + 12)
                    color: index % 2 ? S.recess : S.panel
                    Ink {
                        id: names
                        x: 12; y: 6; width: parent.width - 157; wrapMode: Text.WrapAnywhere; elide: Text.ElideNone
                        text: edge.modelData.from_id + (edge.node?.muted ? "  [静音]" : "") + (edge.node?.solo ? "  [独听]" : "")
                            + (edge.node?.enabled === false ? "  [停用]" : "") + "\n→   " + edge.modelData.to_id
                    }
                    Column {
                        anchors.right: parent.right; anchors.rightMargin: 12; anchors.verticalCenter: parent.verticalCenter
                        Ink {
                            text: (edge.sidechain ? "侧链" : "音频") + (edge.modelData.pre_fader ? "  ·  推子前" : "  ·  推子后")
                            color: edge.sidechain ? S.lilac : S.mint
                        }
                        Ink {
                            numeric: true; font.pixelSize: 12; color: S.sub
                            text: Number.isFinite(edge.modelData.gain) ? "× " + edge.modelData.gain.toFixed(4) : "—"
                        }
                    }
                }
            }
        }
        ListView {
            id: frozenVoice
            objectName: "analysis.frozenVoice"
            anchors.fill: parent; anchors.topMargin: 37
            visible: root.frozen && !root.live && root.viewKey === "tap"
            clip: true
            boundsBehavior: Flickable.StopAtBounds
            ScrollBar.vertical: ScrollBar { width: 7 }
            model: visible ? root.result.taps : []
            header: Ink {
                width: frozenVoice.width - 20; x: 10; height: 40
                color: S.amber
                text: "帧 " + root.result.frame_start + "    ·    " + (root.result.taps?.[0]?.probe_id || "").split("/midi-note")[0]
            }
            delegate: Rectangle {
                id: reading
                required property var modelData
                required property int index
                readonly property var sample: modelData.sample_preview?.[0]
                readonly property bool valid: sample?.timeline_frame === root.result.frame_start && Number.isFinite(sample?.value)
                width: frozenVoice.width - 10; height: 43
                color: index % 2 ? S.recess : S.panel
                Ink {
                    x: 12; y: 1; height: 21; width: parent.width - 145
                    text: sources.probeLabel(reading.modelData.probe_id)
                }
                Ink {
                    x: 12; y: 22; height: 18; width: parent.width - 145
                    text: reading.modelData.probe_id; font.pixelSize: 11; color: S.sub
                    elide: Text.ElideMiddle
                }
                Ink {
                    anchors.right: parent.right; anchors.rightMargin: 12; height: parent.height
                    numeric: true; color: reading.valid ? S.mint : S.amber
                    text: !reading.valid ? "无对应样本" : reading.sample.active === false ? "声部空闲"
                        : String(Number(reading.sample.value.toFixed(7)))
                }
            }
        }
        Ink {
            visible: root.live && !root.capture.tap_id
            width: parent.width - 40; anchors.centerIn: parent
            wrapMode: Text.Wrap; horizontalAlignment: Text.AlignHCenter
            color: root.problem ? S.red : S.sub
            text: root.problem || (root.busy ? "正在读取当前发声图…" : "选择内部信号，点击「捕获」。不会开始播放或跳转主播放头。")
        }
        // Live uses monotonic output time across loop wraps. Snapshot probes
        // share the transport frame scale but never share the live cursor.
        ListView {
            id: probe
            objectName: "analysis.samples"
            anchors.fill: parent; anchors.topMargin: root.live ? 0 : 37
            visible: root.live ? !!root.capture.tap_id : root.complete && root.viewKey === "tap" && !root.frozen
            clip: true
            boundsBehavior: Flickable.StopAtBounds
            ScrollBar.vertical: ScrollBar { width: 7 }
            readonly property var dataSet: root.live ? root.capture : root.result.taps?.[0] || ({})
            readonly property var envelope: root.live ? null
                : root.result.outputs?.envelope?.probes?.find(p => p.probe_id === dataSet.probe_id)
            readonly property string nodeId: (root.live ? dataSet.source_id : dataSet.probe_id) || ""
            readonly property bool stereo: dataSet.kind === "stereo"
            readonly property bool loss: dataSet.lost_frames > 0 || dataSet.dropped_frames > 0 || !!dataSet.truncated
            readonly property string unit: stereo ? "FS" : envelope?.unit || (nodeId.endsWith("/gain_reduction_db") ? "dB" : "")
            // A progress update can republish the same immutable result. Keep
            // the list model and the reader's scroll position in that case.
            readonly property string shownResult: !visible ? "" : root.live
                ? "live:" + root.capture.tap_id : "offline:" + root.jobId
            property var points: []
            onShownResultChanged: {
                points = []
                if (shownResult) Qt.callLater(showResult)
            }
            function showResult() {
                if (!shownResult) return
                points = envelope?.points || dataSet.sample_preview || []
                // The inline header grows when its plot becomes visible. Lay
                // it out before positioning, otherwise row 0 hides the plot.
                const header = headerItem as Column
                header?.forceLayout()
                forceLayout()
                positionViewAtBeginning()
            }
            readonly property real first: (root.live ? dataSet.first_monotonic_frame : dataSet.frame_start) ?? 0
            readonly property real limit: (root.live ? (dataSet.last_monotonic_frame ?? first) + 1 : dataSet.frame_end) ?? first
            readonly property real magnitude: {
                let maximum = 0
                for (const p of points) {
                    const a = valueOfPoint(p, 0), b = valueOfPoint(p, 1)
                    if (Number.isFinite(a)) maximum = Math.max(maximum, Math.abs(a))
                    if (Number.isFinite(b)) maximum = Math.max(maximum, Math.abs(b))
                }
                return Math.max(1, maximum)
            }
            function valueOfPoint(p, side) {
                if (!stereo) return side === 0 ? p.value : undefined
                if (!root.live) return p.value?.[side]
                return side === 0 ? p.stereo?.left : p.stereo?.right
            }
            function timeOf(p) { return root.live ? p.monotonic_frame : p.timeline_frame ?? p.frame }
            function label(n) { return Number.isFinite(n) ? n.toFixed(6) : "—" }
            function describe() {
                const d = dataSet
                const info = [(root.live ? "实际发声图" : "离线探针") + "  ·  " + nodeId + "  /  " + (stereo ? "立体声" : "标量")
                    + "  ·  " + (d.sample_rate ?? "—") + " Hz"]
                if (root.live) {
                    info.push((d.branch || "—") + "  /  " + (d.revision || "—") + "    ·    实时覆盖 "
                        + (d.active_overrides?.length ?? "未报告") + "    ·    " + d.tap_id)
                    info.push("工程帧  " + (d.first_timeline_frame ?? "—") + " → " + (d.last_timeline_frame ?? "—")
                        + "    /    循环 " + (d.loop_pass_start ?? "—") + " → " + (d.loop_pass_end ?? "—"))
                    info.push("捕获 " + (d.captured_frames ?? "—") + " / " + (d.requested_frames ?? "—")
                        + " 帧    ·    缺失 " + (d.lost_frames ?? "—") + "    ·    丢弃 " + (d.dropped_frames ?? "—")
                        + (d.truncated ? "    ·    已截断" : "") + (d.end_reason ? "    ·    " + d.end_reason : ""))
                } else {
                    info.push("[" + d.frame_start + ", " + d.frame_end + ")    ·    " + d.frame_count + " 帧    ·    丢弃 " + (d.dropped_frames ?? "—"))
                    if (stereo && d.summary) {
                        info.push("峰值 L / R    " + label(d.summary.left_peak) + "  /  " + label(d.summary.right_peak)
                            + "    ·    RMS    " + label(d.summary.left_rms) + "  /  " + label(d.summary.right_rms) + " FS")
                    }
                    if (Number.isFinite(d.summary?.min)) info.push("范围 " + label(d.summary.min) + " → " + label(d.summary.max)
                        + "    /    均值 " + label(d.summary.mean) + "    /    RMS " + label(d.summary.rms) + " " + unit)
                    if (envelope) info.push("包络  ·  算法 " + envelope.algorithm_version + "    ·    " + envelope.unit)
                    if (!stereo) info.push("此页为控制信号；音频、波形与读数取自设备输出 " + root.result.signal_point)
                }
                return info.join("\n")
            }
            model: points
            header: Column {
                id: probeHeader
                width: probe.width - 18; x: 9; spacing: 5
                topPadding: 8
                Ink {
                    objectName: "analysis.probeStatus"
                    width: parent.width; wrapMode: Text.Wrap; elide: Text.ElideNone
                    lineHeight: 1.2
                    color: probe.loss ? S.amber : S.ink
                    text: probe.visible ? probe.describe() : ""
                }
                Ink {
                    width: parent.width; color: S.sub; font.pixelSize: 12; wrapMode: Text.Wrap
                    text: probe.count ? (root.live ? "单调帧" : "工程帧") + "    ·    " + probe.count + " 个实测点    ·    "
                        + (probe.stereo ? "L / R  " : "") + "±" + Number(probe.magnitude.toFixed(4)) + " " + probe.unit
                        + (probe.envelope ? "" : "    ·    仅显示返回采样，不插值") : "未提供采样点"
                }
                Canvas {
                    id: dots
                    objectName: "analysis.probePlot"
                    visible: probe.count > 0
                    width: parent.width; height: S.clamp(probe.height * 0.32, 95, 240)
                    onVisibleChanged: if (visible) requestPaint()
                    Connections {
                        target: probe
                        function onPointsChanged() { dots.requestPaint() }
                    }
                    onPaint: {
                        const ctx = getContext("2d")
                        ctx.reset()
                        ctx.fillStyle = S.edge; ctx.fillRect(0, 0, width, height)
                        ctx.fillStyle = S.line; ctx.fillRect(0, Math.round(height / 2), width, 1)
                        if (probe.limit <= probe.first) return
                        const dx = width / (probe.limit - probe.first)
                        for (let side = 0; side < (probe.stereo ? 2 : 1); ++side) {
                            ctx.fillStyle = side ? S.lilac : S.mint
                            for (const point of probe.points) {
                                const x = (probe.timeOf(point) - probe.first) * dx
                                const v = probe.valueOfPoint(point, side)
                                if (Number.isFinite(v) && Number.isFinite(x))
                                    ctx.fillRect(x, (height - 3) * (1 - v / probe.magnitude) / 2, 2, 3)
                            }
                        }
                    }
                    Rectangle {
                        visible: !root.live && root.marker >= probe.first && root.marker < probe.limit
                        x: visible ? (root.marker - probe.first) * parent.width / (probe.limit - probe.first) : 0
                        width: 1; height: parent.height; color: S.amber
                    }
                }
                Item {
                    visible: probe.count > 0; width: parent.width; height: 20
                    Ink { text: String(probe.first); color: S.sub; numeric: true; font.pixelSize: 12 }
                    Ink { anchors.right: parent.right; text: String(probe.limit); color: S.sub; numeric: true; font.pixelSize: 12 }
                }
                Ink {
                    width: parent.width; color: S.sub; font.pixelSize: 12
                    visible: probe.count > 0
                    text: (probe.envelope ? "工程帧" : "工程帧  /  单调帧") + "                   " + (probe.stereo ? "左  /  右" : "读数")
                }
            }
            delegate: Rectangle {
                id: sample
                required property int index
                required property var modelData
                readonly property real frame: modelData.timeline_frame ?? modelData.frame
                readonly property bool selected: !root.live && frame === root.marker
                width: probe.width - 10; height: 30
                color: selected ? Qt.alpha(S.amber, 0.14) : index % 2 ? S.recess : S.panel
                Ink {
                    x: 9; width: parent.width - 18; height: parent.height
                    numeric: true; font.pixelSize: 12; color: sample.selected ? S.amber : S.ink
                    text: sample.frame + (probe.envelope ? "" : " / " + sample.modelData.monotonic_frame)
                        + "    " + probe.label(probe.valueOfPoint(sample.modelData, 0))
                        + (probe.stereo ? " / " + probe.label(probe.valueOfPoint(sample.modelData, 1)) : "")
                        + (probe.nodeId.includes("/voice/") && sample.modelData.pitch !== undefined
                           ? sample.modelData.active === false ? "  [声部空闲]" : "   MIDI " + sample.modelData.pitch : "")
                        + (Number.isFinite(sample.modelData.phase) ? "  相位 " + probe.label(sample.modelData.phase) : "")
                    ToolTip.visible: truncated && sampleHover.hovered
                    ToolTip.text: text
                    HoverHandler { id: sampleHover }
                }
                TapHandler { enabled: !root.live; onTapped: root.marker = sample.frame }
            }
        }
    }
    AnalysisReadouts {
        id: readouts
        visible: root.hasReadouts
        result: root.result; marker: root.marker
        requestedContext: root.requestedContext
        anchors.right: parent.right
        y: root.bar; height: parent.height - y
        width: Math.round(266 + (root.densityScale - 1) * 60)
        onMarked: frame => root.marker = frame
    }
}
