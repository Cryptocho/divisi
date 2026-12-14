pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import "Style.js" as S

Rectangle {
    id: root
    objectName: 'compare.panel'
    required property var studio
    property real densityScale: 1
    property var selectedClip
    property var reviewRange: null
    property var mergePreview: null
    signal rangeSelected(real startFrame, real endFrame)
    signal inspectBranch(string branchName, string revisionId)

    color: S.panel
    clip: true
    readonly property var review: studio.review
    readonly property var group: review?.comparison || ({})
    readonly property var slots: group.slots || []
    readonly property bool ready: slots.length >= 2
    readonly property bool blind: !!review?.blind
    readonly property bool busy: !!review?.compareBusy
    readonly property bool active: !!review?.monitorActive
    readonly property bool outputReady: !!studio.capabilities?.audio
    readonly property var report: review?.monitorMeasurement || ({})
    readonly property bool analysisPlaying: active && report.kind === 'analysis'
    readonly property bool paused: active && !analysisPlaying && !!review.monitorPaused
    readonly property int sounding: active && !analysisPlaying ? review.audibleSlot : -1
    readonly property int requested: ready && !analysisPlaying ? review.requestedSlot : -1
    readonly property bool starting: requested >= 0 && !active
    readonly property int selected: requested >= 0 ? requested : Math.min(armed, slots.length - 1)
    readonly property bool canMatch: ready && !!group.matchingAvailable
    readonly property bool matching: canMatch && !!review?.matchingEnabled
    readonly property var peakCeiling: blind ? null : group.match?.true_peak_ceiling_dbtp
    readonly property string monitorNotice: {
        if (!ready || busy || analysisPlaying) return ''
        const message = review?.monitorStatus
        if (!message || ['试听已停止', '试听中', '试听已暂停'].includes(message)) return ''
        if (!blind) return message
        // Never forward arbitrary worker diagnostics, even to a tooltip.
        return ['试听不可用', 'Studio 试听服务不可用', 'Studio 监听控制不可用'].includes(message)
            ? '试听不可用，请检查音频输出或揭晓后重新准备。' : ''
    }
    readonly property var pinned: group.window || ({})
    readonly property real frames: pinned.endFrame - pinned.startFrame
    readonly property string groupId: blind ? '' : group.groupId || ''
    readonly property int rate: Number(studio.project?.sample_rate || 0)
    readonly property var musicTime: studio.musicTime || null
    readonly property string clockCompatibility: {
        if (!ready || blind) return ''
        const keys = slots.map(slot => clockKeyForSlot(slot))
        if (keys.some(key => !key))
            return '历史版本时间图未完整提供；本次按相同工程帧比较，不推断小节对应。'
        return new Set(keys).size === 1
            ? '版本速度图与拍号图一致。'
            : '版本时钟不兼容；仍按固定帧区间试听，不代表相同小节位置。'
    }
    readonly property var epoch: review?.projectEpoch
    readonly property int gap: Math.round(10 * densityScale)
    readonly property bool wide: !blind && width >= 1060
    readonly property bool tight: height < 445
    readonly property bool stageFirst: ready || busy || !!review?.compareError
    property int armed: 0
    property string revealedGroup: ''
    property var chosen: []
    property int countOverride: 0
    property var manualRange: null
    property var historyPair: null
    readonly property bool historyPinned: !blind && !!historyPair
    readonly property string historyBeforeRevision: !blind ? historyPair?.members?.[0]?.ref?.revision || '' : ''
    readonly property string historyAfterRevision: !blind ? historyPair?.members?.[1]?.ref?.revision || '' : ''
    readonly property var historyResult: !blind ? group.historyPair || null : null
    readonly property string historyResultBeforeRevision: historyResult?.beforeRevision || ''
    readonly property string historyResultAfterRevision: historyResult?.afterRevision || ''
    readonly property bool historyComparisonStale: !!historyResult && !!review?.compareStale
    readonly property var options: blind ? [] : versionOptions()
    // Ordinary comparisons use the active head.
    // Historical pairs retain their exact committed revisions.
    readonly property var original: options.find(o => o.ref.branch === studio.branchName
                                                  && o.ref.revision === studio.revisionId) || null
    readonly property var mergePair: {
        if (!original || !mergePreview?.transaction_id || mergePreview.branch !== original.ref.branch
                || mergePreview.base_revision !== original.ref.revision) return []
        const proposal = options.find(o => o.key === keyFor(mergePreview))
        return proposal ? [original, proposal] : []
    }
    readonly property int memberCount: historyPair ? 2 : countOverride || (options.length >= 3 ? 3 : 2)
    readonly property var members: {
        if (blind) return []
        if (historyPair) return historyPair.members
        return Array.from({length: memberCount},
            (_, i) => i === 0 ? original : chosen[i - 1] || options[i] || null)
    }
    readonly property var loopWindow: musicTime
        ? musicalWindow(studio.loopStartQuarterNotes, studio.loopEndQuarterNotes) : null
    readonly property var clipWindow: {
        const clip = selectedClip
        if (!clip || !musicTime) return null
        if (clip.timebase === 'absolute') {
            const anchor = Number(clip.absolute_frame_anchor)
            let duration = Number(clip.absolute_duration_frames || 0)
            if (!Number.isSafeInteger(anchor) || anchor < 0 || rate <= 0) return null
            if (!duration) {
                const asset = S.byId(studio.project?.assets, clip.asset_id)
                const sourceStart = Number(clip.source_start_frame)
                const sourceEnd = Number(clip.source_end_frame || asset?.frames)
                if (!(asset?.sample_rate > 0) || !Number.isSafeInteger(sourceStart) ||
                        !Number.isSafeInteger(sourceEnd) || sourceEnd <= sourceStart) return null
                const first = Math.round(sourceStart * rate / asset.sample_rate)
                const last = Math.round(sourceEnd * rate / asset.sample_rate)
                duration = last - first
            }
            if (!Number.isSafeInteger(duration) || duration <= 0 ||
                    !Number.isSafeInteger(anchor + duration)) return null
            return {startFrame:anchor, endFrame:anchor + duration, sampleRate:rate}
        }
        const clipTime = musicTime.clipRange(clip)
        if (!clipTime?.valid) return null
        return musicalWindow(clipTime.start, clipTime.end)
    }
    readonly property var range: manualRange || reviewRange || (studio.loopEnabled ? loopWindow : null)
                                 || clipWindow
                                 || musicalWindow(0, musicTime ? musicTime.quarterNotesAtBar(5) : -1)
                                 || ({startFrame: 0, endFrame: 0, sampleRate:rate})
    readonly property string problem: {
        if (blind) return ''
        if (rangeProblem) return rangeProblem
        if (historyPair && (historyPair.epoch !== epoch || historyPair.branch !== studio.branchName
                || historyPair.projectPath !== studio.projectPath)) return '工程或分支已切换，请从历史记录重新选择版本。'
        if (!historyPair && !original) return '当前分支尚无可用版本。'
        if (members.length < 2 || members.some(m => !m)) return '至少需要两个不同版本。可从协作栏创建候选分支。'
        if (!historyPair && members.some(m => !options.some(o => o.key === m.key)))
            return '分支或暂存已更新，请重新选择版本。'
        if (new Set(members.map(m => m.key)).size !== memberCount) return '所选版本重复，请更换其中一个。'
        return ''
    }
    readonly property string rangeProblem: {
        if (range.sampleRate && range.sampleRate !== rate) return '工程采样率已变，请重新选择时间窗。'
        if (!rate || !Number.isSafeInteger(range.startFrame) || !Number.isSafeInteger(range.endFrame)
                || range.startFrame < 0 || range.endFrame <= range.startFrame) return '请输入有效的起止帧，结束帧须大于起始帧。'
        if (range.endFrame - range.startFrame > rate * 30) return '时间窗超过 30 秒，请缩短选区。'
        return ''
    }
    readonly property bool staleOriginal: ready && !blind && !historyPair && !historyResult && slots.some(s =>
        s.memberIndex === 0 && (s.branch !== studio.branchName || s.revision !== studio.revisionId))
    readonly property bool changed: ready && !blind && (pinned.startFrame !== range.startFrame
        || pinned.endFrame !== range.endFrame || slots.length !== memberCount
        || slots.some(s => members[s.memberIndex]?.key !== keyFor(s)))
    onReviewRangeChanged: manualRange = null
    onEpochChanged: {
        chosen = []; countOverride = 0; manualRange = null; armed = 0; revealedGroup = ''; historyPair = null
    }
    onBlindChanged: {
        if (blind) { armed = 0; revealedGroup = ''; historyPair = null }
        scroll.contentY = 0
    }
    onReadyChanged: scroll.contentY = 0

    function keyFor(ref) {
        return JSON.stringify([ref.branch, ref.revision || ref.base_revision, ref.transaction_id || ''])
    }
    function versionOptions() {
        const rows = []
        const seen = new Set()
        function add(branch, revision, kind, detail, transactionId) {
            if (!branch || !revision) return
            const ref = transactionId ? {branch, base_revision: revision, transaction_id: transactionId} : {branch, revision}
            const key = root.keyFor(ref)
            if (seen.has(key)) return
            seen.add(key)
            rows.push({key, ref, name: kind + '   ' + branch,
                       detail: (transactionId ? '基线 ' : '') + revision.slice(0, 12) + (detail ? '   ·   ' + detail : '')})
        }
        add(studio.branchName, studio.revisionId, '当前', '')
        for (const b of studio.branches || []) add(b.name, b.head_revision, '分支', b.author)
        for (const p of review?.previews || []) {
            if (!p.transaction_id) continue
            add(p.branch, p.base_revision, '合并基线', '')
            add(p.branch, p.base_revision, '暂存 / 未提交', p.label || '合并提案', p.transaction_id)
        }
        for (const h of studio.history || []) add(studio.branchName, h.revision, '历史', h.label)
        return rows
    }
    function compareHistory(branch, beforeRevision, afterRevision) {
        if (blind || !branch || !beforeRevision || !afterRevision || beforeRevision === afterRevision) return false
        const member = (revision, label) => {
            const ref = {branch, revision}
            return {key:keyFor(ref), ref, name:label + '   ' + branch,
                    detail:'固定版本  ' + revision.slice(0,12)}
        }
        historyPair = {
            branch, epoch, projectPath:studio.projectPath,
            members:[member(beforeRevision,'修改前'),member(afterRevision,'修改后')]
        }
        chosen = []
        countOverride = 2
        armed = 0
        revealedGroup = ''
        scroll.contentY = 0
        return true
    }
    function clearHistoryPair() {
        historyPair = null
        chosen = []
        countOverride = 0
        armed = 0
    }
    function frameAt(qn) {
        if (!musicTime || !Number.isFinite(Number(qn)) || Number(qn) < 0) return -1
        const text = String(musicTime.frameAtQuarterNotes(Number(qn), 0))
        if (!/^[0-9]+$/.test(text)) return -1
        const frame = Number(text)
        return Number.isSafeInteger(frame) && frame >= 0 ? frame : -1
    }
    function musicalWindow(start, end) {
        const firstQn = Number(start), lastQn = Number(end)
        if (!rate || !musicTime || !Number.isFinite(firstQn) ||
                !Number.isFinite(lastQn) || firstQn < 0 || lastQn <= firstQn) return null
        const startFrame = frameAt(firstQn), endFrame = frameAt(lastQn)
        return startFrame >= 0 && endFrame > startFrame
            ? {startFrame:startFrame, endFrame:endFrame, sampleRate:rate} : null
    }
    function clockKeyForSlot(slot) {
        const clock = slot.clock || slot.clock_snapshot || slot
        const current = slot.revision === studio.revisionId
        const tempo = clock.tempo_map || clock.tempoMap ||
            (current ? studio.project?.tempo_map : null)
        const meters = clock.time_signature_map || clock.meter_map || clock.meterMap ||
            (current ? studio.project?.time_signature_map : null)
        const sampleRate = Number(clock.sample_rate || slot.sample_rate || (current ? rate : 0))
        if (!Array.isArray(tempo) || !Array.isArray(meters) || !sampleRate) return ''
        return JSON.stringify([sampleRate, tempo, meters])
    }
    function chooseRange(next) {
        if (!next || blind) return
        manualRange = {startFrame:next.startFrame, endFrame:next.endFrame, sampleRate:rate}
        rangeSelected(next.startFrame, next.endFrame)
    }
    function prepare(anonymous, merge = false) {
        if (blind || busy || active || starting || !review || (merge ? rangeProblem : problem)
                || (merge && historyPair) || (anonymous && historyPair)) return
        const selection = merge ? mergePair : members
        if (selection.length < 2 || selection.some(m => !m)
                || (!historyPair && selection[0].key !== original?.key)) return
        const request = {members: selection.map(m => m.ref), startFrame: range.startFrame,
                         endFrame: range.endFrame, sampleRate: rate,
                         signal: {tap: 'master', channel: 'stereo', context: 'mix'}}
        // Ordinary comparisons use the current head; historical pairs use the trusted path below.
        chosen = selection.slice(1)
        countOverride = request.members.length
        armed = 0
        rangeSelected(request.startFrame, request.endFrame)
        if (anonymous) {
            review.setBlind(true)
            if (!review.blind) return
        }
        scroll.contentY = 0
        if (historyPair) {
            const historyOptions = Object.assign({}, request)
            delete historyOptions.members
            review.requestHistoricalComparison(historyOptions, historyPair.branch,
                historyPair.members[0].ref.revision, historyPair.members[1].ref.revision,
                historyPair.projectPath, historyPair.epoch)
        } else review.requestComparison(request)
    }
    function select(index) {
        if (!slots[index]?.available) return
        armed = index
        if (active && !analysisPlaying) review.auditionSlot(index)
    }
    function describe(s) {
        if (!s || blind) return null
        const head = studio.branches?.find(b => b.name === s.branch)?.head_revision
        const current = s.branch === studio.branchName
        const metrics = s.metrics || {}
        const gain = matching ? metrics.gainDb : 0
        const peak = metrics.truePeakDbtp
        return {
            branch: s.branch, preview: !!s.preview,
            revisionText: (s.preview ? '暂存 · 基线 ' : '固定版本  ') + (s.revision || s.base_revision || '').slice(0, 12),
            description: [s.branch, s.revision || s.base_revision, s.transaction_id, s.observation_id || s.observationId].filter(Boolean).join('\n'),
            lufs: metrics.lufs, truePeak: peak, gain,
            headroom: matching ? metrics.remainingHeadroomDb
                      : Number.isFinite(peak) && Number.isFinite(peakCeiling) ? peakCeiling - peak : null,
            confidence: metrics.confidence, latency: metrics.latencyFrames,
            status: root.historyResult
                    ? (s.memberIndex === 0
                        ? '修改前 · 固定历史版本 ' + root.historyResultBeforeRevision.slice(0,12)
                        : '修改后 · 固定历史版本 ' + root.historyResultAfterRevision.slice(0,12))
                    : s.preview ? '暂存未提交' : !s.revision ? '缺少版本信息'
                    : s.memberIndex === 0 && staleOriginal ? '上次固定的原版'
                    : current ? (s.revision === studio.revisionId ? '当前版本' : '当前分支的历史版本')
                    : !head || head !== s.revision ? '非分支最新版本' : ''
        }
    }
    function title(index) {
        const neutral = ['A', 'B', 'C'][index]
        if (blind) return neutral
        const s = slots[index]
        if (historyResult && s)
            return s.memberIndex === 0 ? '修改前' : '修改后'
        const name = ['原版', 'A', 'B'][s?.memberIndex]
        if (!name) return neutral
        return revealedGroup && revealedGroup === groupId ? neutral + ' → ' + name : name
    }
    function seconds(value, sampleRate) {
        return Number.isFinite(value) && sampleRate > 0 ? (value / sampleRate).toFixed(3) + ' s' : '—'
    }
    function db(linear) {
        return Number.isFinite(linear) && linear > 0 ? (20 * Math.log10(linear)).toFixed(2) + ' dB' : '—'
    }
    function matchReason() {
        const reason = group.match?.disable_reason || group.matchingReason
        switch (reason) {
        case 'too_short': return '时间窗太短，请扩大选区'
        case 'disabled_by_request': return '准备时未启用匹配'
        case 'silence_or_below_gate': return '选区静音或低于响度门限'
        case 'invalid_loudness': return '没有可靠的综合响度'
        case 'invalid_input': return '输入信号无效'
        default: return group.matchingReason || '测量不可靠'
        }
    }
    Connections {
        target: root.studio
        function onBranchNameChanged() { if (root.historyPair) root.clearHistoryPair() }
        function onProjectPathChanged() { if (root.historyPair) root.clearHistoryPair() }
    }
    Connections {
        target: root.review
        enabled: root.visible && !root.blind
        function onInspectBranch(branchName, revisionId) {
            root.inspectBranch(branchName, revisionId)
        }
    }
    Connections {
        target: root.Window.window
        enabled: root.visible
        function onActiveFocusItemChanged() {
            const control = root.Window.window?.activeFocusItem
            let p = control
            while (p && p !== scroll.contentItem) p = p.parent
            if (!p || !control.visible) return
            const top = control.mapToItem(scroll.contentItem, 0, 0).y
            const bottom = top + control.height
            if (top < scroll.contentY) scroll.contentY = Math.max(0, top - root.gap)
            else if (bottom > scroll.contentY + scroll.height)
                scroll.contentY = Math.min(scroll.contentHeight - scroll.height, bottom - scroll.height + root.gap)
        }
    }

    Flickable {
        id: scroll
        anchors.fill: parent; clip: true
        contentWidth: width
        contentHeight: Math.max(height, setup.visible ? setup.y + setup.height + root.gap : 0,
                                stage.y + stage.height + root.gap)
        boundsBehavior: Flickable.StopAtBounds
        ScrollBar.vertical: ScrollBar { width: 8 }

        Column {
            id: setup
            visible: !root.blind
            x: root.gap * 2
            y: !root.wide && root.stageFirst ? stage.y + stage.height + root.gap * 3 : root.gap * 1.5
            width: root.wide ? S.clamp(scroll.width * 0.29, 342, 488) : scroll.width - 4 * root.gap
            spacing: root.gap
            Row {
                spacing: 5
                Glyph { icon: 'branch'; tint: S.lilac; anchors.verticalCenter: parent.verticalCenter }
                Ink {
                    width: setup.width - mode.width - 30; height: 30
                    text: root.historyPair ? '历史操作前后对比' : '对比版本'
                    font.pixelSize: 16; font.weight: Font.DemiBold
                }
                Pad {
                    id: mode
                    objectName: root.historyPair ? 'compare.historyExit' : 'compare.toggleThird'
                    icon: root.historyPair ? 'close' : root.memberCount === 3 ? 'minus' : 'plus'
                    label: root.historyPair ? '退出' : root.memberCount === 3 ? '移除 B' : '加入 B'
                    enabled: !root.busy
                    onClicked: if (root.historyPair) root.clearHistoryPair()
                               else root.countOverride = root.memberCount === 3 ? 2 : 3
                }
            }
            Repeater {
                model: root.blind || root.historyPair ? 0 : root.memberCount
                delegate: Row {
                    id: source
                    required property int index
                    spacing: 8
                    Ink {
                        width: 37; height: picker.height; color: S.lilac
                        text: ['原版', 'A', 'B'][source.index]
                        horizontalAlignment: Text.AlignHCenter; font.pixelSize: 15; font.weight: Font.DemiBold
                    }
                    ComparePicker {
                        id: picker
                        objectName: 'compare.source.' + source.index
                        width: setup.width - 45
                        roleName: ['原版', 'A', 'B'][source.index]
                        options: source.index === 0 ? (root.original ? [root.original] : []) : root.options
                        choice: root.members[source.index]
                        onPicked: option => {
                            if (source.index === 0) return
                            const next = root.members.slice(1)
                            next[source.index - 1] = option
                            root.chosen = next
                            root.countOverride = next.length + 1
                        }
                    }
                }
            }
            Ink {
                visible: !!root.historyPair; width: setup.width; height: 38
                wrapMode: Text.Wrap; color: S.lilac; font.pixelSize: 12
                text: root.historyPair
                    ? '固定比较  修改前 ' + root.historyPair.members[0].ref.revision.slice(0,12)
                        + '  →  修改后 ' + root.historyPair.members[1].ref.revision.slice(0,12)
                    : ''
            }
            Pad {
                objectName: 'compare.mergePreview'
                visible: !root.blind && !root.historyPair && root.mergePair.length === 2
                enabled: visible && !root.rangeProblem && !root.busy && !root.active && !root.starting
                width: setup.width; height: 34; tint: S.lilac
                label: '对比合并提案   ·   暂存 / 未提交'
                onClicked: root.prepare(false, true)
            }
            Rectangle { width: setup.width; height: 1; color: S.line }
            Row {
                spacing: 6
                Ink {
                    width: setup.width - windows.width - 8; height: 30
                    text: '共同时间窗'; font.weight: Font.DemiBold
                }
                Row {
                    id: windows; spacing: 6
                    Pad {
                        objectName: 'compare.range.loop'; icon: 'loop'; label: '编曲循环'
                        enabled: !!root.loopWindow; onClicked: root.chooseRange(root.loopWindow)
                    }
                    Pad {
                        objectName: 'compare.range.clip'; label: '所选片段'
                        enabled: !!root.clipWindow; onClicked: root.chooseRange(root.clipWindow)
                    }
                }
            }
            Row {
                spacing: 12
                FrameInput { field: 'startFrame'; caption: '起始帧' }
                FrameInput { field: 'endFrame'; caption: '结束帧（不含）' }
            }
            Ink {
                width: setup.width; wrapMode: Text.Wrap; font.pixelSize: 12
                color: root.problem ? S.amber : S.sub
                text: root.problem || (root.seconds(root.range.endFrame - root.range.startFrame, root.rate)
                      + '   ·   ' + root.rate + ' Hz   ·   主混音 / 立体声')
            }
            Ink {
                objectName: 'compare.clockCompatibility'
                visible: !root.blind && root.ready && !!root.clockCompatibility
                width: setup.width; wrapMode: Text.Wrap; font.pixelSize: 12
                color: root.clockCompatibility.includes('不兼容') ? S.amber : S.sub
                text: root.clockCompatibility
            }
            Row {
                spacing: 8
                Pad {
                    objectName: root.busy ? 'compare.cancel' : 'compare.prepare'
                    width: root.busy ? setup.width : (setup.width - 8) / 2; height: 36
                    label: root.busy ? '取消准备' : root.historyPair
                        ? (root.ready ? '重新准备历史对比' : '准备历史对比')
                        : root.ready ? '重新准备对比' : '准备对比'
                    checked: true; solid: !root.busy; accent: S.lilac
                    enabled: root.busy || (!!root.review && !root.problem && !root.active && !root.starting)
                    onClicked: if (root.busy) root.review.cancelComparison(); else root.prepare(false)
                }
                Pad {
                    objectName: 'compare.prepareBlind'
                    width: (setup.width - 8) / 2; height: 36
                    visible: !root.busy && !root.historyPair; label: '准备盲听'; tint: S.lilac
                    enabled: !!root.review && !root.problem && !root.historyPair && !root.active && !root.starting
                    onClicked: root.prepare(true)
                }
            }
            Ink {
                width: setup.width; font.pixelSize: 12; wrapMode: Text.Wrap; color: S.sub
                text: root.active ? '退出试听后可重新准备。'
                    : root.historyPair ? '固定的历史前后版本；准备与试听均需你明确启动，不会更改主线或播放头。'
                    : '离线准备，不启动播放，也不切换工程分支。'
            }
        }
        Rectangle {
            visible: root.wide; color: S.line
            x: setup.x + setup.width + root.gap * 2; y: root.gap
            width: 1; height: scroll.contentHeight - 2 * root.gap
        }
        Column {
            id: stage
            readonly property real leftEdge: root.wide ? setup.x + setup.width + root.gap * 4 : root.gap * 2
            width: Math.min(scroll.width - leftEdge - root.gap * 2, root.blind ? 1340 : 1750)
            x: leftEdge + (scroll.width - leftEdge - root.gap * 2 - width) / 2
            y: root.blind ? Math.max(root.gap, (scroll.height - height) / 2)
               : !root.wide && !root.stageFirst
                 ? setup.y + setup.height + root.gap * 2 : root.gap * 1.5
            spacing: root.tight ? 6 : root.gap
            Row {
                spacing: 18
                Ink {
                    id: heading
                    font.weight: Font.DemiBold; font.pixelSize: root.blind ? 19 : 16
                    text: root.blind ? '盲听' : root.ready ? '固定窗口试听' : '对比试听'
                }
                Ink {
                    objectName: 'compare.monitorStatus'
                    width: stage.width - heading.width - 18; visible: !!text
                    height: Math.max(heading.height, implicitHeight); wrapMode: Text.Wrap
                    color: S.amber; font.weight: Font.DemiBold; font.pixelSize: 14
                    text: root.monitorNotice
                }
            }
            Ink {
                objectName: 'compare.job'
                width: stage.width; visible: !!text; wrapMode: Text.Wrap
                color: root.busy ? S.lilac : S.red
                text: root.busy ? '正在准备共同时间窗' + (!root.blind && Number.isFinite(root.review.compareProgress)
                      ? '   ' + Math.round(root.review.compareProgress * 100) + '%' : '…')
                      + (root.ready ? '   ·   下方保留上次结果' : '')
                      : root.review?.compareError ? root.blind ? '准备或试听失败，请揭晓后查看详情。' : root.review.compareError : ''
            }
            Rectangle {
                id: span
                visible: root.wide && !root.ready && !root.rangeProblem &&
                         startQn >= 0 && endQn > startQn
                width: stage.width; height: 106; radius: 4; color: S.recess
                readonly property real startQn: root.musicTime
                    ? Number(root.musicTime.quarterNotesAtFrame(String(root.range.startFrame), 0)) : -1
                readonly property real endQn: root.musicTime
                    ? Number(root.musicTime.quarterNotesAtFrame(String(root.range.endFrame), 0)) : -1
                readonly property var barTicks: {
                    if (!root.musicTime || endQn <= startQn) return []
                    const first = root.musicTime.positionAt(startQn)
                    const last = root.musicTime.positionAt(endQn)
                    if (!first?.valid || !last?.valid) return []
                    const marks = []
                    for (let bar = Number(first.bar) + 1;
                         bar <= Number(last.bar) && marks.length < 100; ++bar) {
                        const at = Number(root.musicTime.quarterNotesAtBar(bar))
                        if (at > startQn && at < endQn) marks.push((at - startQn) / (endQn - startQn))
                    }
                    return marks
                }
                function position(qn) { return S.bars(qn, root.musicTime) }
                Row {
                    x: 16; y: 9; spacing: 14
                    Ink { height: 30; text: '起点'; color: S.sub }
                    Ink { height: 30; text: span.position(span.startQn); numeric: true; font.pixelSize: 16 }
                }
                Row {
                    anchors.right: parent.right; anchors.rightMargin: 16; y: 9; spacing: 14
                    Ink { height: 30; text: '终点（不含）'; color: S.sub }
                    Ink { height: 30; text: span.position(span.endQn); numeric: true; font.pixelSize: 16 }
                }
                Rectangle {
                    x: 16; y: 45; width: span.width - 32; height: 18
                    color: Qt.alpha(S.amber, 0.12)
                    border.color: Qt.alpha(S.amber, 0.65)
                    Repeater {
                        model: span.visible ? span.barTicks : []
                        delegate: Rectangle {
                            required property real modelData
                            x: modelData * (span.width - 32)
                            width: 1; height: 18; color: Qt.alpha(S.amber, 0.5)
                        }
                    }
                }
                Ink {
                    x: 16; y: 68; height: 30; width: span.width - 32; color: S.sub
                    text: '待准备   ·   ' + (root.range.endFrame - root.range.startFrame) + ' 帧   ·   '
                        + root.seconds(root.range.endFrame - root.range.startFrame, root.rate)
                        + '     小节标注按当前工程时间图；比较固定按帧。'
                }
            }
            Ink {
                visible: !root.ready && !root.busy && !root.blind; width: stage.width
                wrapMode: Text.Wrap; color: S.sub
                text: '选择原版和一至两个候选，准备后可在同一播放位置切换。也可盲听，揭晓后逐项查看差异。'
            }
            Ink {
                objectName: 'compare.stale'; width: stage.width; wrapMode: Text.Wrap
                visible: !root.blind && root.ready && (root.review.compareStale || root.staleOriginal || root.changed)
                color: S.amber
                text: root.historyComparisonStale
                    ? '历史比较所属的工程或分支已变化；下方仍是固定的旧结果，已不可试听。'
                    : root.staleOriginal ? '当前分支或版本已变。下方仍是固定的旧结果，重新准备将使用当前版本作为原版。'
                    : (root.review?.compareStale ? '版本已更新' : '选择已改变') + '，当前仍为上次固定的结果。'
            }
            Row {
                visible: root.ready || root.blind; spacing: 7
                Pad {
                    objectName: root.paused ? 'compare.resume' : root.active ? 'compare.pause' : 'compare.play'
                    icon: root.active && !root.paused ? 'pause' : 'play'
                    label: root.paused ? '继续' : root.active ? '暂停' : '试听'
                    checked: true; solid: true; height: 34
                    enabled: root.outputReady && !root.historyComparisonStale
                             && !root.analysisPlaying && !root.starting && !root.busy
                             && (root.active || !!root.slots[root.selected]?.available)
                    onClicked: if (root.active) root.review.pauseMonitor(!root.paused)
                               else root.review.auditionSlot(root.selected)
                }
                Pad {
                    objectName: 'compare.stop'; icon: 'stop'; label: '退出试听'; height: 34
                    enabled: root.active || root.starting; onClicked: root.review.stopMonitor()
                }
                Pad {
                    objectName: 'compare.repeat'; icon: 'loop'; label: '循环'; height: 34
                    enabled: root.ready && !root.analysisPlaying; checked: !!root.review?.repeatEnabled
                    onClicked: root.review.setRepeating(!checked)
                }
                Pad {
                    objectName: 'compare.match'; label: '响度匹配'; height: 34
                    checked: root.matching; enabled: root.canMatch && !root.analysisPlaying; accent: S.mint
                    onClicked: root.review.setMatching(!checked)
                }
                Pad {
                    objectName: 'compare.blind'
                    height: 34; label: '盲听'; visible: !root.blind
                    enabled: root.ready && !root.busy && !root.active && !root.starting
                    tint: S.lilac; accent: S.lilac
                    onClicked: root.review.setBlind(true)
                }
                Pad {
                    objectName: 'compare.reveal'
                    height: 34; label: '揭晓版本'; visible: root.blind
                    checked: true; accent: S.lilac
                    onClicked: {
                        root.review.reveal()
                        if (!root.review.blind) root.revealedGroup = root.groupId
                    }
                }
                Pad {
                    objectName: 'compare.blindCancel'
                    height: 34; label: '取消准备'; visible: root.blind && root.busy
                    onClicked: root.review.cancelComparison()
                }
            }
            Item {
                visible: root.ready; width: stage.width; height: 33
                Ink {
                    objectName: 'compare.monitor'
                    width: parent.width - clock.width - 10; height: 23
                    color: root.active || !root.outputReady ? S.amber : S.sub
                    text: !root.outputReady ? '音频输出未连接，暂不能试听'
                          : root.analysisPlaying ? '正在试听分析结果，请先退出试听'
                          : root.sounding >= 0 ? '正在监听   ' + root.title(root.sounding)
                            + (root.blind ? '' : '     实际增益   ' + root.db(root.report.appliedGain)
                              + '     采样峰值余量   ' + (Number.isFinite(root.report.remainingHeadroomDb)
                                ? root.report.remainingHeadroomDb.toFixed(2) + ' dB' : '—'))
                          : root.paused ? '试听已暂停   ·   保留播放位置'
                          : root.active || root.starting ? '等待监听输出'
                          : !root.slots[root.selected]?.available ? '当前选择的试听音频不可用'
                          : '未在试听   ·   选择版本后按「试听」'
                }
                Ink {
                    id: clock
                    anchors.right: parent.right; height: 23; numeric: true
                    text: (root.active && !root.analysisPlaying ? root.seconds(root.report.cursor, root.pinned.sampleRate) : '—')
                          + '  /  ' + root.seconds(root.frames, root.pinned.sampleRate)
                }
                Rectangle {
                    width: parent.width; height: 4; y: 28; radius: 2; color: S.hover
                    Rectangle {
                        height: parent.height; color: S.amber; radius: 2
                        width: root.active && !root.analysisPlaying && root.frames > 0 && Number.isFinite(root.report.cursor)
                            ? parent.width * S.clamp(root.report.cursor / root.frames, 0, 1) : 0
                    }
                }
            }
            Row {
                visible: root.ready; spacing: root.gap
                Repeater {
                    model: root.slots
                    delegate: CompareMember {
                        id: member
                        required property var modelData
                        width: (stage.width + root.gap) / Math.max(1, root.slots.length) - root.gap
                        gap: root.tight ? 6 : root.gap
                        buttonHeight: root.blind ? S.clamp(scroll.height * 0.23, 82, 245)
                                      : S.clamp(scroll.height * 0.12, 49, 105)
                        title: root.title(index); blind: root.blind
                        selected: index === root.selected; audible: index === root.sounding
                        switching: (root.active || root.starting) && !root.paused && root.requested !== root.sounding
                        selectable: !!modelData.available && !root.busy && !root.analysisPlaying && !root.starting
                        matching: root.matching
                        identity: root.blind ? null : root.describe(modelData)
                        inspectable: !!identity && !identity.status && !root.blind
                        onSelect: root.select(index)
                        onInspect: if (inspectable && !root.blind) root.review.inspectRevealedBranch(index)
                    }
                }
            }
            Ink {
                visible: root.ready; width: stage.width; wrapMode: Text.Wrap
                color: !root.canMatch ? S.amber : S.sub
                text: (!root.canMatch ? '响度匹配不可用' + (root.blind ? '' : '   ·   ' + root.matchReason())
                      : !root.matching ? '匹配已关闭，按原始响度试听。'
                      : '已开启响度匹配，仅用于监听，不影响工程和导出。'
                        + (!root.blind && Number.isFinite(root.group.match?.target_lufs)
                            ? '    目标   ' + root.group.match.target_lufs.toFixed(2) + ' LUFS' : ''))
                      + (Number.isFinite(root.peakCeiling)
                          ? '    真峰值余量相对   ' + root.peakCeiling.toFixed(2) + ' dBTP' : '')
            }
            Ink {
                visible: root.ready; width: stage.width; color: S.sub; wrapMode: Text.Wrap
                text: root.blind ? '版本顺序已打乱。切换不改变进度，退出试听不会揭晓。'
                      : '固定帧区间   [' + (root.pinned.startFrame ?? '—') + ', ' + (root.pinned.endFrame ?? '—') + ')'
                        + '   ·   ' + (root.pinned.sampleRate ?? '—') + ' Hz   ·   主混音 / 立体声'
            }
            Ink {
                visible: !root.blind && root.ready; width: stage.width; color: S.sub; wrapMode: Text.Wrap
                text: root.blind ? '' : '切换共用播放位置。延迟补偿按工程帧显示，不代表设备端到端延迟。'
            }
        }
    }
    component FrameInput: Column {
        id: input
        required property string caption
        required property string field
        width: (setup.width - 12) / 2
        spacing: 4
        Ink { text: input.caption; color: S.sub; font.pixelSize: 12 }
        TextField {
            id: framesInput
            objectName: 'compare.' + input.field
            width: input.width; height: 32
            leftPadding: 10; rightPadding: 10
            color: S.ink; font.family: S.mono; font.pixelSize: 13
            selectByMouse: true; selectedTextColor: S.edge; selectionColor: S.amber
            background: Rectangle { color: S.recess; radius: 3; border.color: framesInput.activeFocus ? S.amber : S.line }
            validator: RegularExpressionValidator { regularExpression: /[0-9]{0,15}/ }
            text: Number.isFinite(root.range[input.field]) ? String(root.range[input.field]) : ''
            onTextEdited: {
                const next = {startFrame: root.range.startFrame, endFrame: root.range.endFrame, sampleRate:root.rate}
                next[input.field] = text ? Number(text) : NaN
                root.manualRange = next
            }
            onAccepted: if (root.range.startFrame >= 0 && root.range.endFrame > root.range.startFrame) root.chooseRange(root.range)
        }
    }
}
