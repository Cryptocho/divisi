pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import QtCore as Core
import "Style.js" as S
import "../timeline" as Timeline

Window {
    id: win
    required property var studio
    readonly property bool blind: !!studio.review.blind
    readonly property bool monitoring: !!studio.review.monitorActive
    readonly property var audioRecordingState: studio?.audioRecording || ({})
    readonly property bool audioRecordingActive: !!audioRecordingState.active
    readonly property var pendingAudioTakes: Array.isArray(audioRecordingState.takes) ? audioRecordingState.takes : []
    readonly property bool audioRecordingAttention: audioRecordingActive || pendingAudioTakes.length > 0
    readonly property bool readOnlyRecovery: !!studio.readOnlyRecovery
    readonly property string recoveryMessage: {
        if (!readOnlyRecovery) return ''
        const devices = studio.externalRecoveryStatus?.devices || []
        const summary = devices.map(device => {
            const names = (device.track_ids || []).map(id =>
                S.byId(studio.project?.tracks || [], id)?.name || id)
            return (names.length ? names.join('、') : '未绑定轨道') + ' · ' +
                String(device.format || '插件').toUpperCase() + ' · ' +
                String(device.class_id || device.device_id || '未知插件') +
                ' v' + String(device.version || '未知')
        }).join('；')
        const graphError = String(studio.liveGraphStatus?.error || '')
        return '只读恢复：发现 ' + devices.length +
            ' 个缺失外部插件；不会加载或执行。可在设备链检查并另存为。' +
            (summary ? '  ' + summary : '') +
            (graphError ? '  实时图已隔离：' + graphError : '')
    }
    readonly property string algorithmProblem: {
        const raw = blind ? '' : studio.errorText || ''
        if (!raw.startsWith('unsupported_device_algorithm_version:')) return ''
        const match = /^unsupported_device_algorithm_version: device '([\s\S]*?)' \(kind '[^']*'\) requested=(\d+) supported=([\d]+(?: or \d+)?)/.exec(raw)
        const device = match
            ? match[1].replace(/\s+/g,' ') + ' 需要 v' + match[2] + '，当前支持 ' +
                match[3].split(' or ').map(version => 'v' + version).join(' / ')
            : '版本不兼容'
        return '缺少设备算法：' + device + '。请升级软件或替换设备。'
    }
    title: blind ? '盲听 — Divisi' : (studio.projectName || 'Divisi') + (studio.dirty ? ' *' : '') + ' — Divisi'
    // Use the current screen only; virtual desktop width can span several monitors.
    Component.onCompleted: {
        displayMenu.loadSettings()
        const qhd = Screen.width * Screen.devicePixelRatio >= 2450 && Screen.height * Screen.devicePixelRatio >= 1330
        width = Math.min(Screen.width, Screen.desktopAvailableWidth, qhd ? Screen.width : 1440)
        height = Math.min(Screen.height, Screen.desktopAvailableHeight, qhd ? Screen.height : 900)
        if (qhd) showMaximized()
    }
    minimumWidth: 1024; minimumHeight: 640
    visible: true; color: S.edge
    readonly property var tracks: (studio.project.tracks || []).slice().sort((a,b) => a.order - b.order)
    readonly property var colors: tracks.map((t,i) => S.trackColor(t,i))
    readonly property var track: S.byId(tracks,studio.selectedTrackId)
    readonly property color accent: colors[tracks.findIndex(t => t.id === studio.selectedTrackId)] || S.amber
    readonly property var clip: S.byId(studio.project.clips,studio.selectedClipId)
    readonly property var pattern: S.byId(studio.project.patterns,clip?.pattern_id)
    readonly property string patternId: clip?.pattern_id || ''
    onPatternIdChanged: independent = false
    readonly property bool typing: !!activeFocusItem && 'inputMethodComposing' in activeFocusItem
    readonly property bool shortcuts: !typing && !blind && !readOnlyRecovery && !keymap.blockShortcuts && !confirm.visible
        && !sources.modal && !displayMenu.visible && !production.keyboardActive
    readonly property bool reviewEditor: ['analysis','compare','access'].includes(editor)
    readonly property bool extendedDock: reviewEditor || ['audio','recording','routing','automation','performance','delivery'].includes(editor)
    ShortcutEditor {
        id: keymap
        actions: defaults
        densityScale: win.densityScale
    }
    function hint(label,id) {
        const keys = keymap.sequenceFor(id)
        return keys ? label + '    ' + keymap.formatSequence(keys) : label
    }
    property string followingId: ''
    property string followingName: ''
    property real followedSequence: -1
    property bool applyingFocus: false
    function stopFollowing() {
        if (!followingId) return
        followingId = ''; followingName = ''; followedSequence = -1
    }
    function updateFocus() {
        if (!followingId) return
        const p = studio.access.presenters.find(item => item.id === followingId)
        if (blind || !rail.eligible(p) || p.sequence < followedSequence) { stopFollowing(); return }
        if (p.sequence === followedSequence) return
        followingName = (p.label || '').replace(/\s+/g,' '); followedSequence = p.sequence
        applyingFocus = true
        try {
            arrange.visibleStartQuarterNotes = p.startQN
            arrange.pixelsPerQuarter = S.clamp(arrange.width / (p.endQN-p.startQN),4,1024)
        } finally { applyingFocus = false }
    }
    property var pendingHistoryComparison: null
    function compareHistory(branch, beforeRevision, afterRevision) {
        if (blind || !branch || !beforeRevision || !afterRevision || beforeRevision === afterRevision) return
        const request = {branch:branch, beforeRevision:beforeRevision, afterRevision:afterRevision,
                         epoch:Number(studio.projectEpoch)}
        pendingHistoryComparison = request
        showDock('compare')
        Qt.callLater(() => {
            if (pendingHistoryComparison !== request) return
            pendingHistoryComparison = null
            if (blind || Number(studio.projectEpoch) !== request.epoch) return
            reviewPane.compareHistory(request.branch,request.beforeRevision,request.afterRevision)
        })
    }
    function qnAtBar(bar) {
        if (!Number.isFinite(bar) || bar < 1 || !studio.musicTime) return NaN
        const qn = Number(studio.musicTime.quarterNotesAtBar(bar))
        return Number.isFinite(qn) && qn >= 0 ? qn : NaN
    }
    function barAtQn(qn) {
        if (!Number.isFinite(qn) || qn < 0 || !studio.musicTime) return NaN
        const position = studio.musicTime.positionAt(qn)
        const length = Number(position.barEnd) - Number(position.barStart)
        if (!position.valid || !(length > 0)) return NaN
        return Number(position.bar) + (qn - Number(position.barStart)) / length
    }
    function barText(qn) {
        const value = barAtQn(qn)
        return Number.isFinite(value) ? String(Number(value.toFixed(12))) : '—'
    }
    function clipRange(instance) {
        const range = instance && studio.musicTime ? studio.musicTime.clipRange(instance) : null
        return range && range.valid ? range : null
    }
    function clipStart(instance) {
        const range = clipRange(instance)
        return range ? Number(range.start) : S.time(instance?.start)
    }
    function clipEnd(instance) {
        const range = clipRange(instance)
        return range ? Number(range.end) : clipStart(instance) + S.time(instance?.length)
    }
    function setViewport(start,scale) {
        if (blind) return
        stopFollowing()
        if (Number.isFinite(scale) && scale > 0) arrange.pixelsPerQuarter = S.clamp(scale*textScale,4,1024)
        if (Number.isFinite(start)) arrange.visibleStartQuarterNotes = Math.max(0,start)
    }
    Connections {
        target: win.studio.access
        function onChanged() { win.updateFocus() }
    }
    Connections {
        target: win.studio.review
        function onMonitorChanged() {
            if (win.monitoring) win.stopAudioRecording()
        }
    }
    onBlindChanged: {
        if (!blind) return
        stopAudioRecording()
        pendingHistoryComparison = null
        stopFollowing()
        desk.ToolTip.toolTip.hide()
        keymap.close(); displayMenu.close(); confirm.close()
        reviewPane.forceActiveFocus()
    }
    property real productionRatio: 0.54
    property real instrumentRatio: 0.56
    Core.Settings {
        id: preferences
        category: 'Display'
    }
    readonly property real textScale: displayMenu.percent / 100
    readonly property real densityScale: [0.84, 1, 1.18][displayMenu.density]
    // Keep vector text, its editor and its hit target in the same type-relative units.
    // Both musical canvases cancel this transform and work in window pixels, not ems.
    Item {
        id: desk
        objectName: 'surface'
        readonly property real textScale: win.textScale
        readonly property real densityScale: win.densityScale
        scale: textScale; transformOrigin: Item.TopLeft
        width: win.width / scale; height: win.height / scale
        Binding {
            target: desk.ToolTip.toolTip
            property: 'font.pixelSize'
            value: Math.max(11,Math.round(13 * win.textScale))
        }
    }
    DisplayMenu {
        id: displayMenu
        settings: preferences
        x: win.width - width * scale - 12
        screen: win.screen
        y: (toolbar.y + toolbar.height + 3) * win.textScale
    }
    property bool browser: true
    property bool collaboration: false
    property int workspace: 0
    property string editor: 'rack'
    property bool collapsed: false
    property bool independent: false
    property string tool: 'select'
    property int grid: 16
    property bool magnet: true
    // Give reclaimed space to the rack/mixer instead of drawing a tall empty grid.
    // Dragging the divider deliberately overrides this automatic split.
    readonly property real baseDock: Math.min(308,body.height * 0.30)
    readonly property int fittedRow: rowFor(body.height - baseDock - 4)
    property real lowerRatio: S.clamp(1 - (fittedRow * tracks.length + headers.headerHeight + 4) / Math.max(1,body.height),
                                      baseDock / Math.max(1,body.height), 0.47)
    property real pianoRatio: 0.48
    readonly property real snap: magnet ? 4 / grid : 0
    readonly property bool compose: !collapsed && editor === 'piano'
    function rowFor(space) {
        const available = Math.floor((space - headers.headerHeight) / Math.max(1,tracks.length))
        return Math.max(44, Math.round(densityScale * S.clamp(available,50,86)))
    }
    readonly property int rowSize: workspace === 0 && !compose && !collapsed ? fittedRow : rowFor(upper.height)
    readonly property bool wide: desk.width >= 1320
    readonly property int top: desk.height < 760 ? 52 : Math.round(60 * densityScale)
    function setWorkspace(index) {
        if (blind) return
        workspace = index
        collapsed = false
        if (index === 1) {
            editor = 'piano'
            if (!pattern) {
                const candidate = (studio.project.clips || []).find(c => c.track_id === studio.selectedTrackId && c.pattern_id)
                               || (studio.project.clips || []).find(c => c.pattern_id)
                if (candidate) studio.selectClip(candidate.id)
            }
        } else if (index >= 4) {
            editor = index === 4 ? 'analysis' : 'compare'
            collaboration = index === 5 && !body.floatingRail
        } else editor = index === 3 ? 'mix' : 'rack'
    }
    function showDock(mode, trackId) {
        if (blind) return
        if (trackId && trackId !== studio.selectedTrackId) studio.selectTrack(trackId)
        collapsed = false
        workspace = mode === 'analysis' ? 4 : mode === 'access' || mode === 'compare' ? 5 : 0
        if (body.floatingRail && workspace >= 4) collaboration = false
        if (mode === 'piano') {
            if (!pattern) {
                const candidate = (studio.project.clips || []).find(c => c.track_id === studio.selectedTrackId && c.pattern_id)
                if (candidate) studio.selectClip(candidate.id)
            }
        } else if (mode === 'audio' && !clip?.asset_id) {
            const all = studio.project.clips || []
            const asset = all.find(c => c.track_id === studio.selectedTrackId && c.asset_id) || all.find(c => c.asset_id)
            if (asset) studio.selectClip(asset.id)
        }
        editor = mode
    }
    function openClip(id) {
        const instance = S.byId(studio.project.clips,id)
        if (!instance) return
        studio.selectClip(id)
        const start = clipStart(instance), end = clipEnd(instance), left = arrange.visibleStartQuarterNotes
        if (end <= left || start >= left + arrange.width / arrange.pixelsPerQuarter)
            arrange.visibleStartQuarterNotes = Math.max(0,start - 1)
        editor = instance.asset_id ? 'audio' : 'piano'; collapsed = false
        if (workspace > 1 || editor === 'audio') workspace = 0
        pianoTarget = editor === 'piano'
    }
    function chooseDevice(trackId,deviceId) {
        studio.selectTrack(trackId)
        editor = 'rack'; collapsed = false
        if (workspace !== 2) workspace = 0
        rack.choose(deviceId)
    }
    function scrollTo(value) { arrange.scrollY = S.clamp(Math.round(value),0,upper.maximum) * textScale }
    function stopAudioRecording() {
        if (!audioRecordingActive || typeof studio?.audioRecordingAction !== 'function') return
        studio.audioRecordingAction('stop', ({}))
    }
    function confirmRemoval(label,operation) {
        const branch = studio.branchName, head = studio.revisionId
        confirm.ask(label + '？', () => studio.dispatchBatch([operation],label,head,branch))
    }
    function trigger(action) {
        if (blind || (readOnlyRecovery && !['open','saveAs','delivery'].includes(action))) return
        if (action === 'shortcuts') { keymap.open(); return }
        if (action === 'save' && studio.projectPath) studio.saveProject()
        else if (action === 'new') confirm.ask('新建空白工程？', () => studio.newProject())
        else if (action === 'demo') confirm.ask('打开示例工程？', () => studio.loadDemo())
        else if (action === 'performance' || action === 'delivery') showDock(action)
        else if (action === 'kit') sources.installKit()
        else sources.present(action === 'save' ? 'saveAs' : action)
    }
    property bool pianoTarget: false
    readonly property bool notesTarget: compose && pianoTarget && !!pattern
    readonly property bool hasSelection: notesTarget ? piano.selectedIds.length > 0 : !!clip || arrange.selectedIds.length > 0
    function duplicate() {
        if (!hasSelection) return
        if (notesTarget) piano.duplicateSelection()
        else arrange.duplicateSelection()
    }
    function remove() {
        if (!hasSelection) return
        if (notesTarget) piano.deleteSelection()
        else arrange.deleteSelection()
    }
    function zoom(factor) { stopFollowing(); if (notesTarget) piano.zoom(factor); else arrange.zoom(factor) }
    function showBrowser(enabled) {
        if (enabled && upper.width < 830) collaboration = false
        browser = enabled
    }
    onComposeChanged: pianoTarget = compose
    SourceActions {
        id: sources
        parent: desk
        studio: win.studio; track: win.track; snap: win.snap
        onCreated: (trackId,deviceId,clipId,draw) => {
            if (trackId) win.studio.selectTrack(trackId)
            if (deviceId) win.chooseDevice(trackId,deviceId)
            if (clipId) {
                win.openClip(clipId)
                if (draw) win.tool = 'draw'
                const q = win.clipStart(win.clip), left = arrange.visibleStartQuarterNotes
                if (q < left || q >= left + arrange.width / arrange.pixelsPerQuarter)
                    arrange.visibleStartQuarterNotes = Math.max(0,q - 1)
            } else if (!deviceId) win.showDock(win.track?.kind === 'bus' ? 'routing' : 'rack')
            Qt.callLater(() => {
                const y = win.tracks.findIndex(t => t.id === trackId) * win.rowSize
                if (y < headers.scrollY) win.scrollTo(y)
                else if (y + win.rowSize > headers.scrollY + upper.height - headers.headerHeight)
                    win.scrollTo(y + win.rowSize - upper.height + headers.headerHeight)
            })
        }
    }
    Connections {
        target: win.studio
        function onRevisionChanged() { win.stopFollowing() }
        function onProjectAboutToBeReplaced() { win.stopAudioRecording(); win.stopFollowing(); win.pendingHistoryComparison = null }
        function onProjectEpochChanged() { win.stopFollowing(); win.pendingHistoryComparison = null }
        function onSelectionChanged() {
            if (win.compose && !win.pattern && win.track) { win.editor = 'rack'; win.workspace = 0 }
        }
    }
    Transport {
        parent: desk
        id: transport
        visible: !win.blind; shortcutsModel: keymap; monitoring: win.monitoring
        unsupportedAlgorithm: !!win.algorithmProblem
        readOnlyRecovery: win.readOnlyRecovery
        studio: win.studio; width: parent.width; height: win.top
        onFileAction: action => win.trigger(action)
    }
    Rectangle {
        id: toolbar
        visible: !win.blind
        parent: desk
        y: transport.height + 1; width: parent.width; height: Math.round(40 * win.densityScale); color: '#1e2228'
        Row {
            id: views
            x: 8; anchors.verticalCenter: parent.verticalCenter; spacing: desk.width < 840 ? 1 : 3
            Pad {
                icon: 'browser'; checked: library.visible; flat: true; hint: win.hint('素材浏览器',objectName)
                objectName: 'sidebar.browser'
                onClicked: win.showBrowser(!library.visible)
            }
            Separator {}
            Repeater {
                model: [['arrange','编曲'],['piano','作曲'],['rack','音色'],['mix','混音'],['analyze','分析'],['studio','协作室']]
                delegate: Pad {
                    required property int index
                    required property var modelData
                    icon: modelData[0]; label: desk.width < 1150 ? '' : modelData[1]; checked: win.workspace === index; flat: true
                    accent: index === 5 ? S.lilac : S.amber
                    objectName: 'workspace.' + icon
                    hint: win.hint(modelData[1] + '工作区',objectName)
                    onClicked: win.setWorkspace(index)
                }
            }
            Separator {}
            Pad { icon: 'pointer'; hint: win.hint('选择','tool.select'); checked: win.tool === 'select'; flat: true; onClicked: win.tool = 'select' }
            Pad { icon: 'pen'; hint: win.hint('绘制','tool.draw'); checked: win.tool === 'draw'; flat: true; enabled: !win.readOnlyRecovery; onClicked: win.tool = 'draw' }
            Pad { icon: 'snap'; hint: win.hint('吸附网格','tool.snap'); checked: win.magnet; flat: true; enabled: !win.readOnlyRecovery; onClicked: win.magnet = !win.magnet }
            Pad {
                label: '1/' + win.grid; width: 54; hint: '切换网格精度'; pixels: 12
                enabled: !win.readOnlyRecovery
                onClicked: { win.grid = win.grid === 64 ? 1 : win.grid * 2; win.magnet = true }
            }
            Separator { visible: desk.width >= 875 }
            Pad { icon: 'copy'; visible: desk.width >= 875; flat: true; enabled: win.hasSelection && !win.readOnlyRecovery; hint: win.hint('复制所选','edit.duplicate'); onClicked: win.duplicate() }
            Pad { icon: 'delete'; visible: desk.width >= 875; flat: true; enabled: win.hasSelection && !win.readOnlyRecovery; hint: win.hint('删除所选','edit.delete'); onClicked: win.remove() }
            Separator {}
            Pad { icon: 'minus'; flat: true; hint: '缩小时间线'; onClicked: win.zoom(0.8) }
            Pad { icon: 'plus'; flat: true; hint: '放大时间线'; onClicked: win.zoom(1.25) }
        }
        Item {
            id: stagedMergePreviewLabel
            readonly property var preview: {
                const value = win.studio ? win.studio.stagedMergePreview : null
                if (!value || !value.valid || win.blind ||
                        value.branch !== win.studio.branchName ||
                        value.base_revision !== win.studio.revisionId)
                    return ({})
                return value
            }
            readonly property string fullText: {
                const sources = preview.sources || []
                if (!sources.length) return ""
                return "待合并 · " + sources.map(source =>
                    "来源分支 " + String(source.source_branch || "未知") +
                    " / 操作者 " + String(source.operator || "未知操作者")).join("；")
            }
            readonly property string compactText: {
                const sources = preview.sources || []
                if (!sources.length) return ""
                if (width < 120) return "待合并"
                if (width < 250) {
                    const first = sources[0]
                    return "待合并 · " + String(first.source_branch || "来源") +
                        (sources.length > 1 ? " +" + (sources.length - 1) : "")
                }
                return fullText
            }
            x: views.x + views.width + 8
            width: Math.max(0, rightTools.x - x - 8)
            height: parent.height
            anchors.verticalCenter: parent.verticalCenter
            visible: !!preview.valid && width >= 68
            clip: true
            Text {
                anchors.fill: parent
                text: stagedMergePreviewLabel.compactText
                color: "#d7c3f2"
                font.pixelSize: Math.max(9, 10 * win.textScale)
                font.weight: Font.DemiBold
                verticalAlignment: Text.AlignVCenter
                elide: Text.ElideMiddle
            }
            ToolTip.visible: stagedPreviewHover.hovered && visible
            ToolTip.text: stagedMergePreviewLabel.fullText
            ToolTip.delay: 450
            HoverHandler { id: stagedPreviewHover }
        }
        Row {
            id: rightTools
            anchors.right: parent.right; anchors.rightMargin: 9; anchors.verticalCenter: parent.verticalCenter
            spacing: desk.width < 990 ? 3 : 6
            Row {
                id: loopRange
                enabled: !win.monitoring
                readonly property bool narrow: desk.width < 990
                spacing: narrow ? 1 : 4
                // Combine rapid edits against the last requested pair even if
                // Studio has not echoed the first endpoint yet.
                property var pendingRange: null
                function frameAt(qn) {
                    if (!win.studio.musicTime || !Number.isFinite(qn)) return NaN
                    const text = String(win.studio.musicTime.frameAtQuarterNotes(qn,0))
                    if (!/^\d+$/.test(text)) return NaN
                    const frame = Number(text)
                    return Number.isSafeInteger(frame) ? frame : NaN
                }
                function setBar(text, first) {
                    if (!enabled || win.blind) return
                    const bar = Number(text)
                    if (!/^\+?\d+(?:\.\d*)?$/.test(text) || !Number.isFinite(bar) || bar < 1) {
                        rangeTip.show('请输入不小于 1 的小节位置，可用小数。',3200)
                        return
                    }
                    const requested = win.qnAtBar(bar)
                    if (!Number.isFinite(requested) || (!first && requested <= 0)) {
                        rangeTip.show('该小节位置无效；循环终点必须晚于第 1 小节。',3200)
                        return
                    }
                    let start = pendingRange?.start ?? win.studio.loopStartQuarterNotes
                    let end = pendingRange?.end ?? win.studio.loopEndQuarterNotes
                    const firstBarLength = win.qnAtBar(2) - win.qnAtBar(1)
                    const length = end > start ? end - start : firstBarLength
                    if (first) {
                        start = requested
                        if (start >= end) end = start + length
                    } else {
                        end = requested
                        if (end <= start) start = Math.max(0,end - length)
                    }
                    const a = frameAt(start), b = frameAt(end)
                    if (!Number.isSafeInteger(a) || !Number.isSafeInteger(b) || start < 0 || end <= start || b <= a) {
                        rangeTip.show('循环超出有效范围，起止点需至少相隔一帧。',3200)
                        return
                    }
                    rangeTip.close()
                    pendingRange = (a === frameAt(win.studio.loopStartQuarterNotes) && b === frameAt(win.studio.loopEndQuarterNotes))
                        ? null : {start:start,end:end,startFrame:a,endFrame:b}
                    win.studio.setLoop(true,start,end)
                }
                Connections {
                    target: win.studio
                    function onLoopChanged() {
                        const p = loopRange.pendingRange
                        // Live reports frame-rounded positions, including under tempo changes.
                        if (p && p.startFrame === loopRange.frameAt(win.studio.loopStartQuarterNotes)
                                && p.endFrame === loopRange.frameAt(win.studio.loopEndQuarterNotes))
                            loopRange.pendingRange = null
                    }
                    function onOperationFinished(ok,error) { if (!ok) loopRange.pendingRange = null }
                    function onProjectAboutToBeReplaced() { loopRange.pendingRange = null }
                }
                ToolTip { id: rangeTip }
                onVisibleChanged: if (!visible) rangeTip.close()
                Glyph { visible: !loopRange.narrow; icon: 'loop'; width: 15; anchors.verticalCenter: parent.verticalCenter; tint: win.studio.loopEnabled ? S.amber : S.dim }
                Entry {
                    objectName: 'loop.startBar'
                    height: 28; width: loopRange.narrow ? 32 : 53; alignment: Text.AlignHCenter; pixels: 12; base: S.recess; tint: S.sub
                    value: win.barText(win.studio.loopStartQuarterNotes)
                    hint: '双击设置起始小节，回车确认。达到或超过原终点时，保持时长向后平移。'
                    onCommit: next => loopRange.setBar(next,true)
                }
                Glyph { icon: 'go'; width: 13; anchors.verticalCenter: parent.verticalCenter; tint: S.dim }
                Entry {
                    objectName: 'loop.endBar'
                    height: 28; width: loopRange.narrow ? 32 : 53; alignment: Text.AlignHCenter; pixels: 12; base: S.recess; tint: S.sub
                    value: win.barText(win.studio.loopEndQuarterNotes)
                    hint: '双击设置结束小节（不含），回车确认。移到起点前会一并前移起点，最早至第 1 小节。'
                    onCommit: next => loopRange.setBar(next,false)
                }
                Separator {}
            }
            Pad {
                objectName: 'display.settings'
                icon: 'grid'; flat: true; checked: displayMenu.visible
                label: win.wide ? '显示  ' + displayMenu.percent + '%' : '显示'
                hint: '显示设置 · 信息密度与文字大小'
                onClicked: displayMenu.open()
            }
            Pad {
                icon: 'branch'; label: '协作'; accent: S.lilac; checked: win.collaboration; hint: win.hint('协作与版本',objectName)
                objectName: 'sidebar.collaboration'
                onClicked: win.collaboration = !win.collaboration
            }
        }
    }
    Item {
        id: body
        parent: desk
        readonly property bool floatingRail: width < 1010
        y: toolbar.y + toolbar.height + 1; width: parent.width; height: parent.height - y - footer.height - 1
        Item {
            id: upper
            visible: !win.blind
            width: body.width - (rail.visible && !body.floatingRail ? rail.width + 1 : 0)
            height: body.height - lower.height - 4
            readonly property int maximum: Math.max(0, win.tracks.length * win.rowSize - height + headers.headerHeight)
            onMaximumChanged: if (arrange.scrollY > maximum * win.textScale) win.scrollTo(maximum)
            LibraryPane {
                id: library
                width: visible ? S.clamp(Math.round(desk.width * 0.14), 180, 310) : 0
                height: parent.height; visible: win.browser
                enabled: !win.readOnlyRecovery
                studio: win.studio; tracks: win.tracks; trackColors: win.colors; track: win.track
                actions: sources
                shortcutsModel: keymap
                rowHeight: Math.round((desk.width >= 2000 ? 36 : 31) * win.densityScale)
                onOpenClip: id => win.openClip(id)
                onSelectDevice: id => win.chooseDevice(win.studio.selectedTrackId,id)
            }
            TrackHeaders {
                id: headers
                x: library.width + (library.visible ? 2 : 0)
                width: S.clamp(Math.round(desk.width * 0.155), 205, 278); height: parent.height
                studio: win.studio; tracks: win.tracks; trackColors: win.colors
                readOnlyRecovery: win.readOnlyRecovery
                scrollY: arrange.scrollY / win.textScale
                rowHeight: win.rowSize; headerHeight: Math.round(34 * win.densityScale)
                onScroll: value => win.scrollTo(value)
                onAddTrack: kind => sources.newTrack(kind)
                onRoute: id => win.showDock('routing',id)
                onNewPhrase: id => sources.newPhrase(id)
                onRemoveTrack: id => win.confirmRemoval('移除轨道与所属片段',{op:'track.remove',track_id:id})
            }
            Rectangle {
                id: timeline
                x: headers.x + headers.width + 1; width: parent.width - x - (vertical.visible ? 9 : 0)
                height: parent.height; clip: true; color: S.recess
                Timeline.Arrangement {
                    id: arrange
                    objectName: 'timeline.arrange'
                    transformOrigin: Item.TopLeft; scale: 1 / win.textScale
                    width: parent.width * win.textScale; height: parent.height * win.textScale
                    studio: win.studio; textScale: win.textScale; densityScale: win.densityScale
                    enabled: !win.readOnlyRecovery
                    rowHeight: win.rowSize * win.textScale
                    headerHeight: headers.headerHeight * win.textScale
                    trackColors: win.colors
                    toolMode: win.tool; snapQuarterNotes: win.snap; independentCopy: win.independent
                    onEditClip: (clipId, scope) => win.openClip(clipId)
                    onVisibleStartQuarterNotesChanged: {
                        if (!win.applyingFocus) win.stopFollowing()
                        if (piano && piano.visible) piano.visibleStartQuarterNotes = visibleStartQuarterNotes
                    }
                    onPixelsPerQuarterChanged: {
                        if (!win.applyingFocus) win.stopFollowing()
                        if (piano && piano.visible) piano.pixelsPerQuarter = pixelsPerQuarter
                    }
                }
                TapHandler { onPressedChanged: if (pressed) win.pianoTarget = false }
                Column {
                    visible: !win.tracks.some(t => t.kind !== 'master') && !win.studio.loading
                    anchors.centerIn: parent; spacing: 9
                    Row {
                        anchors.horizontalCenter: parent.horizontalCenter; spacing: 8
                        Pad { objectName: 'home.instrument'; label: '新建合成器乐句'; icon: 'keys'; checked: true; onClicked: sources.newTrack('synth') }
                        Pad { objectName: 'home.import'; label: '导入音频'; icon: 'wave'; onClicked: win.trigger('audio') }
                    }
                    Row {
                        anchors.horizontalCenter: parent.horizontalCenter; spacing: 8
                        Pad { objectName: 'home.kit'; flat: true; label: '安装鼓组'; icon: 'grid'; onClicked: win.trigger('kit') }
                        Pad { objectName: 'home.reference'; flat: true; label: '导入参考曲'; icon: 'scope'; onClicked: win.trigger('reference') }
                    }
                }
            }
            ScrollBar {
                id: vertical
                anchors.right: parent.right; y: headers.headerHeight
                width: 9; height: parent.height - y; visible: upper.maximum > 0
                orientation: Qt.Vertical; active: true
                size: height / (height + upper.maximum)
                position: headers.scrollY / (height + upper.maximum)
                onPositionChanged: if (pressed) win.scrollTo(position * (height + upper.maximum))
            }
        }
        MouseArea {
            y: upper.height; width: upper.width; height: 4
            visible: !win.blind
            enabled: !win.collapsed; cursorShape: Qt.SplitVCursor
            hoverEnabled: true; preventStealing: true
            onPositionChanged: event => {
                if (!pressed) return
                const ratio = 1 - mapToItem(body,0,event.y).y / body.height
                win.workspace = 0
                if (win.compose) win.pianoRatio = S.clamp(ratio,0.18,0.78)
                else if (win.extendedDock) win.productionRatio = S.clamp(ratio,0.18,0.78)
                else if (win.editor === 'rack' && rack.dedicated) win.instrumentRatio = S.clamp(ratio,0.18,0.78)
                else win.lowerRatio = S.clamp(ratio,0.18,0.78)
            }
            Rectangle { anchors.fill: parent; color: parent.containsMouse ? S.amber : S.edge }
        }
        Item {
            visible: !win.blind
            id: lower
            anchors.bottom: parent.bottom; width: upper.width
            readonly property real ratio: win.workspace >= 4 ? 0.69 : win.workspace !== 0 ? 0.6 : win.compose ? win.pianoRatio
                : win.extendedDock ? win.productionRatio : win.editor === 'rack' && rack.dedicated ? win.instrumentRatio : win.lowerRatio
            readonly property bool paired: width >= 2020 && win.tracks.length > 0 && ['rack','mix'].includes(win.editor)
            readonly property int rackWidth: paired ? Math.round(width * (win.editor === 'rack' ? 0.69 : 0.41)) : width
            height: win.collapsed ? tabs.height : S.clamp(Math.round(body.height * ratio), win.compose ? 285 : win.extendedDock || rack.dedicated ? 226 : 184, body.height - 135)
            Rectangle {
                id: tabs
                width: parent.width; height: Math.round(38 * win.densityScale); color: '#292e35'
                Row {
                    id: editors
                    x: 8; anchors.verticalCenter: parent.verticalCenter; spacing: 4
                    Repeater {
                        model: [['rack','设备链'],['piano','钢琴卷帘'],['audio','音频','wave'],['recording','录音','record'],['mix','混音台'],
                                ['routing','路由','route'],['automation','自动化','scope'],['performance','演奏','keys'],
                                ['delivery','交付','export'],['analysis','分析','analyze'],['compare','对比','compare'],['access','授权','access']]
                        delegate: Pad {
                            required property var modelData
                            objectName: 'dock.' + modelData[0]
                            icon: modelData[2] || modelData[0]; checked: win.editor === modelData[0] && !win.collapsed; flat: true
                            accent: ['access','compare'].includes(modelData[0]) ? S.lilac : S.amber
                            label: (lower.paired ? lower.rackWidth : lower.width - dockTools.width) >= 935 || checked ? modelData[1] : ''
                            hint: win.hint(modelData[1],objectName)
                            onClicked: win.showDock(modelData[0])
                        }
                    }
                    Separator {}
                    Rectangle { width: 4; height: 16; color: win.accent; radius: 1; anchors.verticalCenter: parent.verticalCenter }
                    Ink {
                        height: 28; width: Math.max(0, (lower.paired ? lower.rackWidth : tabs.width - dockTools.width) - editors.x - x - 16)
                        text: S.title(win.track?.name) + (win.compose && win.pattern ? '    /    ' + win.pattern.name : '')
                        color: win.accent; font.pixelSize: 13
                    }
                }
                Row {
                    visible: lower.paired && !win.collapsed
                    x: lower.rackWidth + 10; anchors.verticalCenter: parent.verticalCenter; spacing: 7
                    Glyph { icon: 'mix'; width: 16; anchors.verticalCenter: parent.verticalCenter }
                    Ink { text: '混音台'; font.pixelSize: 12; color: S.sub }
                }
                Row {
                    id: dockTools
                    anchors.right: parent.right; anchors.rightMargin: 8; anchors.verticalCenter: parent.verticalCenter; spacing: 6
                    Pad {
                        visible: win.track?.kind === 'instrument' && !win.collapsed && !win.extendedDock
                        icon: 'plus'; label: '新乐句'; hint: '在播放头处新建四小节 MIDI 乐句'
                        objectName: 'pattern.new'
                        enabled: !win.readOnlyRecovery
                        onClicked: sources.newPhrase(win.track.id)
                    }
                    Pad {
                        visible: win.compose; checked: win.independent; icon: win.independent ? 'copy' : 'link'
                        label: win.independent ? '仅改此处' : '共享乐句'
                        objectName: 'pattern.scope'
                        enabled: !!win.pattern && !win.readOnlyRecovery
                        hint: '切换音符编辑范围'
                        onClicked: {
                            win.independent = !win.independent
                            win.studio.editClip(win.studio.selectedClipId, win.independent ? 'this_copy' : 'shared')
                        }
                    }
                    Pad { icon: win.collapsed ? 'up' : 'down'; hint: '折叠 / 展开编辑器'; flat: true; onClicked: win.collapsed = !win.collapsed }
                }
            }
            Rectangle {
                y: tabs.height + 1; height: parent.height - y; width: parent.width
                visible: !win.collapsed; color: S.recess; clip: true
                DeviceRack {
                    id: rack
                    width: lower.rackWidth; height: parent.height
                    visible: win.editor === 'rack' || lower.paired
                    enabled: visible && !win.collapsed && !win.blind
                    densityScale: win.densityScale
                    studio: win.studio; track: win.track; trackColor: win.accent
                    onNavigate: (trackId,deviceId) => win.chooseDevice(trackId,deviceId)
                    onAddKind: kind => sources.addDevice(kind)
                    onRequestRemoval: (id,kind) => win.confirmRemoval('移除' + S.deviceName(kind) + '及其调制与自动化',
                        {op:'device.remove',device_id:id})
                    onOpenEditor: mode => win.showDock(mode)
                }
                ProductionDock {
                    id: production
                    visible: win.extendedDock && !win.reviewEditor
                    enabled: visible && !win.collapsed && !win.blind &&
                        (!win.readOnlyRecovery || win.editor === 'delivery')
                    anchors.fill: parent
                    studio: win.studio; track: win.track; device: rack.device; instance: win.clip
                    accent: win.accent; densityScale: win.densityScale; editor: win.editor; parameterKey: rack.spec?.key || ''
                    timeOrigin: timeline.x; startQN: arrange.visibleStartQuarterNotes
                    pxPerQN: arrange.pixelsPerQuarter / win.textScale; snap: win.snap
                    onNavigate: (trackId,deviceId) => win.chooseDevice(trackId,deviceId)
                    onViewportRequested: (start,scale) => win.setViewport(start,scale)
                    onImportRequested: kind => win.trigger(kind)
                }
                PhraseInspector {
                    id: phraseInspector
                    visible: piano.visible
                    width: piano.x - 1; height: parent.height
                    studio: win.studio; instance: win.clip; pattern: win.pattern; accent: win.accent
                    selectedIds: piano.selectedIds; independent: win.independent; densityScale: win.densityScale
                    enabled: !win.readOnlyRecovery
                    onChooseNote: (id, at) => {
                        win.pianoTarget = true
                        piano.setSelection([id])
                        const q = win.clipStart(win.clip) - S.time(win.clip.source_offset) + at
                        const start = arrange.visibleStartQuarterNotes
                        if (q < start || q >= start + arrange.width / arrange.pixelsPerQuarter)
                            arrange.visibleStartQuarterNotes = Math.max(0,q - 1)
                    }
                    onLocate: (id, start) => {
                        win.openClip(id)
                        arrange.visibleStartQuarterNotes = Math.max(0, start - 1)
                    }
                }
                Timeline.PianoRoll {
                    id: piano
                    objectName: 'timeline.piano'
                    // The piano and arrangement share a physical time origin at every UI scale.
                    transformOrigin: Item.TopLeft; scale: 1 / win.textScale
                    keyboardWidth: Math.round(68 * win.textScale)
                    ghostTrackId: phraseInspector.ghostTrackId; rootPitchClass: phraseInspector.rootPitchClass
                    textScale: win.textScale; densityScale: win.densityScale
                    x: timeline.x - keyboardWidth / win.textScale
                    width: arrange.width + keyboardWidth; height: parent.height * win.textScale
                    visible: win.editor === 'piano' && !!win.pattern
                    enabled: !win.readOnlyRecovery
                    onVisibleChanged: if (visible && arrange) {
                        visibleStartQuarterNotes = arrange.visibleStartQuarterNotes
                        pixelsPerQuarter = arrange.pixelsPerQuarter
                    }
                    onVisibleStartQuarterNotesChanged: if (visible && arrange) arrange.visibleStartQuarterNotes = visibleStartQuarterNotes
                    onPixelsPerQuarterChanged: if (visible && arrange) arrange.pixelsPerQuarter = pixelsPerQuarter
                    studio: win.studio; toolMode: win.tool; snapQuarterNotes: win.snap; independentCopy: win.independent
                    TapHandler { onPressedChanged: if (pressed) win.pianoTarget = true }
                }
                Pad {
                    anchors.centerIn: parent; visible: win.compose && !win.pattern
                    icon: 'plus'; label: win.track?.kind === 'instrument' ? '在播放位置新建乐句' : '新建合成器乐句'
                    enabled: !win.readOnlyRecovery
                    onClicked: sources.newPhrase(win.track?.id || '')
                }
                Mixer {
                    x: lower.paired ? lower.rackWidth + 2 : 0
                    width: parent.width - x; height: parent.height; visible: win.editor === 'mix' || lower.paired
                    enabled: visible && !win.readOnlyRecovery
                    densityScale: win.densityScale
                    studio: win.studio; tracks: win.tracks; trackColors: win.colors
                    onRoute: id => win.showDock('routing',id)
                }
            }
        }
        ReviewDock {
            id: reviewPane
            visible: win.blind || (win.reviewEditor && !win.collapsed)
            y: win.blind ? -body.y : lower.y + tabs.height + 1
            width: win.blind ? desk.width : lower.width
            height: win.blind ? desk.height - footer.height : Math.max(0,lower.height - tabs.height - 1)
            studio: win.studio; editor: win.editor; densityScale: win.densityScale
            track: win.track; device: rack.device; instance: win.clip; accent: win.accent
            staged: rail.preview
            timeOrigin: timeline.x; startQN: arrange.visibleStartQuarterNotes
            pxPerQN: arrange.pixelsPerQuarter / win.textScale; snap: win.snap
            onViewportRequested: (start,scale) => win.setViewport(start,scale)
            onCompareRequested: win.showDock('compare')
            onEditReference: clipId => win.openClip(clipId)
            onImportRequested: kind => win.trigger(kind)
            onInspectBranch: (name,revision) => {
                if (win.blind) return
                win.collaboration = true
                rail.compare({name:name,head_revision:revision})
            }
        }
        Rectangle {
            anchors.fill: parent; color: '#6b08090b'
            visible: body.floatingRail && rail.visible
            MouseArea { anchors.fill: parent; onClicked: win.collaboration = false }
        }
        Collaboration {
            id: rail
            anchors.right: parent.right; width: S.clamp(Math.round(desk.width * 0.23),300,430)
            height: parent.height; visible: win.collaboration && !win.blind; studio: win.studio
            followingId: win.followingId
            onFollowRequested: presenter => {
                if (!eligible(presenter) || win.blind) return
                win.stopFollowing(); win.followingId = presenter.id; win.updateFocus()
            }
            onCompareHistoryRequested: (branch,beforeRevision,afterRevision) =>
                win.compareHistory(branch,beforeRevision,afterRevision)
            onOpenAccess: win.showDock('access')
            onShowProposal: win.showDock('compare')
            onDismiss: win.collaboration = false
        }
    }
    Rectangle {
        id: footer
        parent: desk
        height: win.monitoring ? 34 : 25
        width: parent.width; anchors.bottom: parent.bottom; color: win.monitoring ? '#31291f' : '#1a1d22'
        Ink {
            objectName: 'status.message'
            x: 12; width: parent.width - details.width - 42; height: parent.height
            text: win.blind ? '盲听  ·  仅揭晓后显示版本信息' :
                win.readOnlyRecovery ? win.recoveryMessage :
                win.algorithmProblem || win.studio.errorText || win.studio.statusText
            color: !win.blind && (win.readOnlyRecovery || win.studio.errorText) ? S.red : S.sub; font.pixelSize: 11
            HoverHandler { id: statusHover }
            ToolTip.visible: !win.blind && !win.algorithmProblem && statusHover.hovered && truncated
            ToolTip.text: text
            ToolTip {
                id: algorithmDetail
                visible: statusHover.hovered && !!win.algorithmProblem
                text: win.algorithmProblem ? win.studio.errorText : ''
                width: Math.min(win.width - 48,800 * win.textScale)
                x: 0; y: -height - 5
                contentItem: Text {
                    text: algorithmDetail.text; textFormat: Text.PlainText
                    wrapMode: Text.Wrap; color: algorithmDetail.palette.toolTipText
                    font.family: S.face; font.pixelSize: Math.round(13 * win.textScale)
                }
            }
        }
        Row {
            id: details
            anchors.right: parent.right; anchors.rightMargin: 10; height: parent.height; spacing: 12
            Pad {
                objectName: 'follow.stop'; visible: !!win.followingId && !win.blind
                height: 23; pixels: 12
                anchors.verticalCenter: parent.verticalCenter; checked: true; accent: S.lilac
                label: '停止跟随 · ' + win.followingName.slice(0,16)
                onClicked: win.stopFollowing()
            }
            Row {
                visible: !win.blind && win.audioRecordingAttention
                anchors.verticalCenter: parent.verticalCenter
                spacing: 4
                Pad {
                    objectName: 'audioRecord.status.badge'
                    height: 23; pixels: 10; glyphSize: 14
                    icon: 'record'; tint: win.audioRecordingActive ? S.red : S.amber
                    accent: win.audioRecordingActive ? S.red : S.amber
                    label: win.audioRecordingActive ? '录音中'
                        : '恢复 ' + (win.pendingAudioTakes.length > 99 ? '99+' : win.pendingAudioTakes.length)
                    checked: true
                    hint: win.audioRecordingActive ? '正在录音 · 点击打开录音面板；停止按钮始终在此可用'
                        : '有 ' + win.pendingAudioTakes.length + ' 段录音待检查/恢复 · 点击打开录音面板'
                    onClicked: win.showDock('recording')
                }
                Pad {
                    objectName: 'audioRecord.status.stop'
                    visible: win.audioRecordingActive
                    height: 23; pixels: 10; glyphSize: 13
                    icon: 'stop'; label: '停止'; tint: S.red; accent: S.red; solid: true
                    hint: '立即停止并保留可恢复录音，无论当前打开哪个编辑器'
                    enabled: typeof win.studio.audioRecordingAction === 'function'
                    onClicked: win.stopAudioRecording()
                }
            }
            Ink {
                visible: !win.blind && desk.width >= 1180 && !win.monitoring
                text: win.tracks.length + ' 轨道    ' + (win.studio.project.clips?.length || 0) + ' 片段'
                height: parent.height; color: S.dim; font.pixelSize: 11
            }
            Ink {
                objectName: 'monitor.status'
                readonly property var review: win.studio.review
                readonly property string revision: win.blind ? '' : review.audibleRevisionId || ''
                readonly property string member: revision ? (review.audibleBranchName || '') + '  ' + revision.slice(0,10) : ''
                width: Math.min(implicitWidth,desk.width * 0.32); height: parent.height
                text: win.monitoring ? review.monitorPaused ? '试听已暂停' : win.blind ? '盲听监听'
                    : '试听   ' + (member || '等待输出') + (review.requestedSlot !== review.audibleSlot ? '   ·   切换中' : '')
                    : win.blind ? '盲听 · 未在试听' : revision ? '主输出   ' + member
                    : win.algorithmProblem ? '当前版本不能播放'
                    : win.studio.capabilities?.audio === true && win.studio.playing === false ? '主输出就绪' : '暂无音频输出'
                color: win.monitoring ? S.amber : revision ? S.mint : S.dim; font.pixelSize: 12
            }
            Pad {
                objectName: 'monitor.exit'; visible: win.monitoring; label: '退出试听'; icon: 'stop'
                anchors.verticalCenter: parent.verticalCenter; checked: true
                onClicked: win.studio.review.stopMonitor()
            }
            Ink { visible: !win.blind && desk.width >= 900; text: win.studio.project.sample_rate ? (win.studio.project.sample_rate / 1000) + ' kHz' : ''; height: parent.height; color: S.sub; numeric: true; font.pixelSize: 11 }
        }
    }
    DockPopup {
        id: confirm
        objectName: 'project.confirm'
        property var callback
        function ask(question, next) { prompt.text = question; callback = next; open() }
        anchors.centerIn: parent; width: 364; height: 145; padding: 16; modal: true; focus: true
        background: Rectangle { color: S.panel; radius: 6; border.color: S.line }
        Ink { id: prompt; width: parent.width; height: 60; font.pixelSize: 15; wrapMode: Text.Wrap }
        Row {
            anchors.right: parent.right; anchors.bottom: parent.bottom; spacing: 8
            Pad { objectName: 'confirm.cancel'; label: '取消'; onClicked: confirm.close() }
            Pad { objectName: 'confirm.continue'; label: '继续'; checked: true; solid: true; onClicked: { confirm.close(); confirm.callback() } }
        }
    }
    component Separator: Rectangle {
        width: 1; height: 17; color: S.line; anchors.verticalCenter: parent.verticalCenter
    }
    component KeyBinding: Shortcut {
        required property string action
        property bool permitted: true
        sequence: keymap.sequenceFor(action)
        enabled: win.shortcuts && permitted && !!keymap.sequenceFor(action)
    }
    Shortcut { sequence: 'Escape'; enabled: displayMenu.visible; onActivated: displayMenu.close() }
    KeyBinding { action: 'transport.play'; permitted: transport.canTogglePlay; onActivated: transport.togglePlay() }
    KeyBinding { action: 'transport.stop'; permitted: !win.monitoring; onActivated: win.studio.stop() }
    KeyBinding { action: 'transport.loop'; permitted: !win.monitoring; onActivated: transport.loop() }
    KeyBinding { action: 'sidebar.browser'; onActivated: win.showBrowser(!library.visible) }
    KeyBinding { action: 'tool.snap'; onActivated: win.magnet = !win.magnet }
    KeyBinding { action: 'tool.select'; onActivated: win.tool = 'select' }
    KeyBinding { action: 'tool.draw'; onActivated: win.tool = 'draw' }
    KeyBinding { action: 'edit.undo'; onActivated: if (win.studio.canUndo) win.studio.undo() }
    KeyBinding { action: 'edit.redo'; onActivated: if (win.studio.canRedo) win.studio.redo() }
    KeyBinding { action: 'edit.duplicate'; permitted: !win.extendedDock; onActivated: win.duplicate() }
    KeyBinding { action: 'edit.delete'; permitted: !win.extendedDock; onActivated: win.remove() }
    KeyBinding { action: 'project.new'; onActivated: win.trigger('new') }
    KeyBinding { action: 'project.open'; onActivated: win.trigger('open') }
    KeyBinding { action: 'project.save'; onActivated: win.trigger('save') }
    KeyBinding { action: 'project.saveAs'; onActivated: win.trigger('saveAs') }
    KeyBinding { action: 'project.audio'; onActivated: win.trigger('audio') }
    KeyBinding { action: 'transport.record'; permitted: !win.monitoring || transport.recording; onActivated: transport.record() }
    KeyBinding { action: 'source.search'; onActivated: { win.showBrowser(true); library.focusSearch() } }
    KeyBinding { action: 'workspace.arrange'; onActivated: win.setWorkspace(0) }
    KeyBinding { action: 'workspace.piano'; onActivated: win.setWorkspace(1) }
    KeyBinding { action: 'workspace.rack'; onActivated: win.setWorkspace(2) }
    KeyBinding { action: 'workspace.mix'; onActivated: win.setWorkspace(3) }
    KeyBinding { action: 'workspace.analyze'; onActivated: win.setWorkspace(4) }
    KeyBinding { action: 'workspace.studio'; onActivated: win.setWorkspace(5) }
    KeyBinding { action: 'sidebar.collaboration'; onActivated: win.collaboration = !win.collaboration }
    KeyBinding { action: 'dock.audio'; onActivated: win.showDock('audio') }
    KeyBinding { action: 'dock.recording'; onActivated: win.showDock('recording') }
    KeyBinding { action: 'dock.routing'; onActivated: win.showDock('routing') }
    KeyBinding { action: 'dock.automation'; onActivated: win.showDock('automation') }
    KeyBinding { action: 'dock.performance'; onActivated: win.showDock('performance') }
    KeyBinding { action: 'dock.delivery'; onActivated: win.showDock('delivery') }
}
