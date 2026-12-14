pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import "Style.js" as S

Item {
    id: root
    objectName: 'audioRecordPanel'
    required property var studio
    required property real densityScale
    required property color accent
    property bool panelSelected: true

    property string selectedSourceSerial: ''
    property int selectedSourceChannels: 0
    property string selectedSourceSignature: ''
    property var routesByTrack: ({})
    property string mode: 'record'
    property string startInput: '0'
    property string endInput: '4'
    property string notice: ''
    property bool armed: false
    property var armSnapshot: null
    property var pendingPunch: null
    property var pendingAccept: null
    property var pendingDiscard: null
    property bool punchAcknowledged: false
    property bool recoveryAcknowledged: false
    property string pendingTrackId: ''
    property string observedProjectId: ''
    readonly property var recordingState: studio?.audioRecording || ({})
    readonly property bool serviceReady: typeof studio?.audioRecordingAction === 'function'
    readonly property bool active: !!recordingState.active
    readonly property string phase: String(recordingState.phase || 'idle')
    readonly property var sources: Array.isArray(recordingState.sources) ? recordingState.sources : []
    readonly property string sourceListSignature: sourceSignature(selectedSource)
    readonly property var audioTracks: {
        const all = studio?.project?.tracks || []
        return all.filter(track => track.kind === 'audio').slice().sort((a,b) => a.order - b.order)
    }
    readonly property var takes: Array.isArray(recordingState.takes) ? recordingState.takes : []
    readonly property string projectId: String(studio?.project?.id || '')
    readonly property var selectedSource: sources.find(source => String(source.serial || '') === selectedSourceSerial) || null
    readonly property var channelChoices: {
        const count = Math.max(0, Math.min(128, Math.floor(Number(selectedSource?.channels || 0))))
        const rows = []
        for (let channel = 0; channel < count; ++channel)
            rows.push({index:channel, label:'输入 ' + (channel + 1) + ' · 硬件索引 ' + channel})
        return rows
    }
    readonly property var range: rangeFor(startInput, endInput)
    readonly property var configuredRoutes: buildRoutes()
    readonly property bool rangeReady: !!range.valid
    readonly property bool sourceReady: !!selectedSource && Number(selectedSource.channels) > 0
    readonly property bool outputReady: !studio?.review?.blind && !studio?.review?.monitorActive
        && !!studio?.capabilities?.audio && !String(studio?.audioOutputError || '')
    readonly property bool armReady: serviceReady && !active && sourceReady && outputReady && rangeReady
        && configuredRoutes.valid && configuredRoutes.routes.length >= 2
    readonly property string phaseLabel: {
        if (phase === 'preparing') return '正在准备输入'
        if (phase === 'priming') return '正在对齐录音起点'
        if (phase === 'recording') return '录音中'
        if (phase === 'stopping') return '正在停止并保存'
        if (phase === 'review') return '待检查'
        if (phase === 'error') return '录音异常 · 数据保留待检查'
        return '未录音'
    }
    readonly property string statusLine: {
        if (active) {
            const captured = decimalText(recordingState.captured_frames)
            const dropped = decimalText(recordingState.dropped_frames)
            return phaseLabel + (captured ? '　已捕获 ' + captured + ' 帧' : '')
                + (dropped && dropped !== '0' ? '　掉帧 ' + dropped : '')
        }
        if (armed) return '已布防 · 尚未打开输入；正式录制前可取消'
        if (takes.length) return '有 ' + takes.length + ' 段录音待检查或恢复'
        if (recordingState.error) return String(recordingState.error)
        if (recordingState.message) return String(recordingState.message)
        return serviceReady ? '未布防 · 录音输入默认关闭' : '录音服务尚未就绪'
    }

    function decimalText(value) {
        const text = String(value ?? '')
        return /^\d+$/.test(text) ? text : ''
    }
    function sourceSignature(source) {
        return JSON.stringify([sources.length, String(source?.serial || ''), String(source?.name || ''),
                               Number(source?.channels || 0)])
    }
    function frameAt(qnText) {
        const qn = Number(qnText)
        const rate = Number(studio?.project?.sample_rate || 0)
        if (!studio?.musicTime || !Number.isFinite(qn) || qn < 0 || !(rate > 0)) return ''
        const raw = String(studio.musicTime.frameAtQuarterNotes(qn, rate))
        if (!/^\d+$/.test(raw)) return ''
        const frame = Number(raw)
        return Number.isSafeInteger(frame) && frame >= 0 ? raw : ''
    }
    function rangeFor(startText, endText) {
        const startQn = Number(startText), endQn = Number(endText)
        if (!Number.isFinite(startQn) || !Number.isFinite(endQn) || startQn < 0 || endQn <= startQn)
            return {valid:false, error:'结束小节位置必须晚于起始位置。'}
        const startFrame = frameAt(startText), endFrame = frameAt(endText)
        if (!startFrame || !endFrame) return {valid:false, error:'无法映射到安全的工程帧范围；请缩短录音区间。'}
        const length = Number(endFrame) - Number(startFrame)
        if (!Number.isSafeInteger(length) || length <= 0)
            return {valid:false, error:'区间必须至少包含一帧，且不超过安全帧范围。'}
        return {valid:true, startQn:startQn, endQn:endQn,
                startFrame:startFrame, endFrame:endFrame, length:length}
    }
    function positionText(qn) {
        const position = studio?.musicTime?.positionAt(Number(qn))
        if (!position?.valid) return '小节/拍不可用'
        return String(position.bar) + ' 小节 · ' + String(position.beat) + ' 拍'
    }
    function routeFor(trackId) {
        const route = routesByTrack[String(trackId)]
        if (!route) return {include:false, mode:'mono', left:-1, right:-1}
        return route
    }
    function setRoute(trackId, field, value) {
        if (active || armed) return
        const id = String(trackId)
        const routes = Object.assign({}, routesByTrack)
        const updated = Object.assign({}, routeFor(id))
        updated[field] = value
        routes[id] = updated
        routesByTrack = routes
        notice = ''
    }
    function buildRoutes() {
        const selected = []
        for (const track of audioTracks) {
            const config = routeFor(track.id)
            if (!config.include) continue
            const left = Number(config.left)
            if (!Number.isInteger(left) || left < 0 || left >= Number(selectedSource?.channels || 0))
                return {valid:false, error:(track.name || track.id) + ' 尚未选择有效的硬件输入。', routes:[]}
            const route = {track_id:String(track.id), left:left}
            if (config.mode === 'stereo') {
                const right = Number(config.right)
                if (!Number.isInteger(right) || right < 0 || right >= Number(selectedSource?.channels || 0))
                    return {valid:false, error:(track.name || track.id) + ' 尚未选择立体声右声道。', routes:[]}
                if (right === left)
                    return {valid:false, error:(track.name || track.id) + ' 的左右声道不能使用同一个硬件输入。', routes:[]}
                route.right = right
            }
            selected.push(route)
        }
        return {valid:selected.length >= 2, error:selected.length < 2 ? '请将一个音频输入明确路由到至少两条音频轨道。' : '', routes:selected}
    }
    function snapshot() {
        if (!armReady) return null
        return {
            project_id:projectId,
            branch:String(studio.branchName || ''),
            expected_head:String(studio.revisionId || ''),
            project_epoch:String(studio.projectEpoch || '0'),
            source_serial:selectedSourceSerial,
            mode:mode,
            start_frame:range.startFrame,
            end_frame:range.endFrame,
            routes:configuredRoutes.routes.map(route => Object.assign({}, route))
        }
    }
    function snapshotStillCurrent(saved) {
        if (!saved || saved.project_id !== projectId || saved.branch !== String(studio.branchName || '')
            || saved.expected_head !== String(studio.revisionId || '')
            || saved.project_epoch !== String(studio.projectEpoch || '0')
            || saved.source_serial !== selectedSourceSerial || saved.mode !== mode
            || saved.start_frame !== range.startFrame || saved.end_frame !== range.endFrame
            || !configuredRoutes.valid || !outputReady) return false
        return JSON.stringify(saved.routes) === JSON.stringify(configuredRoutes.routes)
    }
    function disarm(message) {
        armed = false
        armSnapshot = null
        if (pendingPunch) punchDialog.close()
        pendingPunch = null
        punchAcknowledged = false
        if (message) notice = message
    }
    function clearSourceAndRoutes(message) {
        disarm(message || '输入设备已失效；请刷新设备列表并重新选择，不会自动重连。')
        selectedSourceSerial = ''
        selectedSourceChannels = 0
        selectedSourceSignature = ''
        routesByTrack = ({})
    }
    function selectSource(serial) {
        const next = String(serial || '')
        if (next === selectedSourceSerial) return
        const source = sources.find(item => String(item.serial || '') === next) || null
        clearSourceAndRoutes(next ? '输入设备已更改；请为每条轨道重新选择硬件声道。' : '尚未选择音频输入设备。')
        selectedSourceSerial = next
        selectedSourceChannels = Number(source?.channels || 0)
        selectedSourceSignature = sourceSignature(source)
    }
    function refreshSources() {
        if (!serviceReady || active) return
        clearSourceAndRoutes('已清除旧设备与声道路由；刷新后请手动重新选择。')
        studio.audioRecordingAction('refreshSources', ({}))
    }
    function refreshTakes() {
        if (!serviceReady) return
        studio.audioRecordingAction('refreshTakes', ({}))
    }
    function projectEpochChanged() {
        if (active) stopCapture()
        disarm('工程已切换；请重新刷新并选择输入、路由和区间。')
        selectedSourceSerial = ''
        selectedSourceChannels = 0
        selectedSourceSignature = ''
        routesByTrack = ({})
        startInput = '0'
        endInput = '4'
        pendingAccept = null
        pendingDiscard = null
        punchDialog.close(); recoveryDialog.close(); discardDialog.close()
    }
    function handleSnapshotChanged() {
        if (selectedSourceSerial) {
            const source = sources.find(item => String(item.serial || '') === selectedSourceSerial)
            if (!source || Number(source.channels || 0) !== selectedSourceChannels
                || selectedSourceSignature !== sourceListSignature) {
                const wasActive = active
                clearSourceAndRoutes('输入枚举或声道布局已变化；旧路由已释放，请手动刷新并重新选择设备。')
                if (wasActive) stopCapture()
            }
        }
        if (armed && !snapshotStillCurrent(armSnapshot)) disarm('录音配置或目标发生变化；旧布防已取消。')
        if (pendingPunch && !snapshotStillCurrent(pendingPunch)) {
            pendingPunch = null; punchDialog.close()
            notice = '录音目标变化；补录确认已取消。'
        }
    }
    onPanelSelectedChanged: {
        if (!panelSelected) {
            disarm('已离开录音面板；布防状态已清除，输入不会因此打开。')
            pendingAccept = null; pendingDiscard = null
            punchDialog.close(); recoveryDialog.close(); discardDialog.close()
        }
    }
    Component.onCompleted: observedProjectId = projectId

    Connections {
        target: root.studio
        function onAudioRecordingChanged() { root.handleSnapshotChanged() }
        function onProjectChanged() {
            root.observePendingTrack()
            const nextProjectId = String(root.studio.project?.id || '')
            if (root.observedProjectId && nextProjectId !== root.observedProjectId) root.projectEpochChanged()
            root.observedProjectId = nextProjectId
        }
        function onProjectEpochChanged() { root.projectEpochChanged() }
        function onBranchNameChanged() { root.targetChanged() }
        function onRevisionChanged() { root.targetChanged() }
        function onOperationFinished(ok, error) {
            if (!root.pendingTrackId || ok) return
            root.pendingTrackId = ''
            root.notice = '音频轨道未创建：' + String(error || '工程已变化或 Session 拒绝操作。')
        }
    }
    Connections {
        target: root.studio.review
        function onMonitorChanged() {
            if (root.studio.review.monitorActive && root.armed)
                root.disarm('试听进行中；录音布防已取消。退出试听后请重新设置并布防。')
        }
        function onBlindChanged() {
            if (root.studio.review.blind && root.armed)
                root.disarm('盲听状态不可录音；布防已取消。')
        }
    }
    function arm() {
        const target = snapshot()
        if (!target) {
            notice = configuredRoutes.error || (!sourceReady ? '请先刷新并选择一个明确的音频输入。'
                : !outputReady ? '需要先连接正常的音频输出图，再布防录音。'
                : !rangeReady ? range.error : '录音配置尚未完成。')
            return
        }
        armSnapshot = target
        armed = true
        notice = '已布防至 ' + positionText(startInput) + ' · [' + range.startFrame + ', ' + range.endFrame
            + ')；尚未打开输入或写入音频。'
    }
    function actionOptions(target) {
        return {
            source_serial:target.source_serial,
            mode:target.mode,
            start_frame:String(target.start_frame),
            end_frame:String(target.end_frame),
            placement_delay_frames:'0',
            punch_confirmed:target.mode === 'punch',
            routes:target.routes,
            branch:target.branch,
            expected_head:target.expected_head,
            project_epoch:String(target.project_epoch)
        }
    }
    function startCapture(target) {
        if (!snapshotStillCurrent(target)) {
            disarm('录制目标或工程版本已变化；未开始录音，请重新检查并布防。')
            return
        }
        if (!serviceReady || active) return
        notice = target.mode === 'punch' ? '已请求补录；仅有效捕获片段会替换原内容，缺口不会变成静音。'
                                         : '已请求录音；等待宿主确认输入与工程时钟。'
        armed = false
        armSnapshot = null
        studio.audioRecordingAction('start', actionOptions(target))
    }
    function requestStart() {
        if (!armed || !snapshotStillCurrent(armSnapshot)) {
            disarm('布防已失效；请检查工程、输入、声道与区间后重新布防。')
            return
        }
        const target = armSnapshot
        if (target.mode === 'punch') {
            pendingPunch = target
            punchAcknowledged = false
            punchDialog.open()
        } else startCapture(target)
    }
    function stopCapture() {
        if (!serviceReady || !active) return
        studio.audioRecordingAction('stop', ({}))
    }
    function addAudioTrack() {
        if (active || armed || typeof studio?.dispatchBatch !== 'function'
            || typeof studio?.newEntityId !== 'function' || !projectId) return
        const tracks = studio.project?.tracks || []
        const order = tracks.reduce((next, track) => Math.max(next, Number(track.order || 0) + 1), 0)
        const name = '音频 ' + (tracks.filter(track => track.kind === 'audio').length + 1)
        const trackId = String(studio.newEntityId('track'))
        pendingTrackId = trackId
        studio.dispatchBatch([{op:'track.create', track:{id:trackId, kind:'audio', order:order, name:name}}],
                             '新建音频轨道', studio.revisionId, studio.branchName)
        notice = '已请求新建空白音频轨道；请手动勾选路由并指定输入声道。'
    }
    function trackName(trackId) {
        const track = audioTracks.find(item => String(item.id) === String(trackId))
        return track ? (track.name || track.id) : '轨道已不存在 · ' + String(trackId || '未知 ID')
    }
    function sequenceLength(values) {
        if (!values) return 0
        const rawLength = Number(values.length)
        if (Number.isSafeInteger(rawLength) && rawLength >= 0) return rawLength
        const rawSize = typeof values.size === 'function' ? values.size() : values.size
        const size = Number(rawSize)
        return Number.isSafeInteger(size) && size >= 0 ? size : 0
    }
    function sequenceValues(values) {
        const result = []
        const length = sequenceLength(values)
        for (let index = 0; index < length; ++index) {
            let value = values[index]
            if (value === undefined && typeof values.at === 'function') value = values.at(index)
            result.push(value)
        }
        return result
    }
    function takeTrackIds(take) {
        const values = sequenceValues(take?.tracks)
        if (!values.length) return []
        const ids = []
        for (const value of values) {
            if (value === null || value === undefined || typeof value === 'number' || typeof value === 'boolean')
                return []
            const id = String(value)
            if (!id.trim() || id === '[object Object]') return []
            ids.push(id)
        }
        return ids
    }
    function takeGaps(take) {
        return sequenceValues(take?.gaps)
    }
    function validTakeBytes(take) {
        const captured = decimalText(take?.captured_frames)
        const trackIds = takeTrackIds(take)
        if (!captured || /^0+$/.test(captured) || !trackIds.length) return false
        return trackIds.every(trackId => audioTracks.some(track =>
            String(track.id) === trackId && track.kind === 'audio'))
    }
    function takeNeedsConfirmation(take) {
        return !!take?.partial || !!take?.recovered || !!take?.unknown_residual || takeGaps(take).length > 0
    }
    function takeTargetCurrent(take) {
        return String(take?.project_id || '') === projectId
            && String(take?.branch || '') === String(studio.branchName || '')
            && String(take?.expected_head || '') === String(studio.revisionId || '')
    }
    function acceptTake(take) {
        if (!validTakeBytes(take) || !takeTargetCurrent(take) || active || !serviceReady) return
        if (takeNeedsConfirmation(take)) {
            pendingAccept = take
            recoveryAcknowledged = false
            recoveryDialog.open()
        } else submitAccept(take, false)
    }
    function submitAccept(take, confirmed) {
        if (!take || !takeTargetCurrent(take) || !validTakeBytes(take) || active) {
            pendingAccept = null
            notice = '工程分支、版本或录音内容已变化；为保护原内容，本次恢复未提交。'
            return
        }
        studio.audioRecordingAction('accept', {
            take_id:String(take.id),
            accept_partial:confirmed && (!!take.partial || !!take.unknown_residual || takeGaps(take).length > 0),
            accept_recovered:confirmed && !!take.recovered,
            branch:String(studio.branchName || ''),
            expected_head:String(studio.revisionId || ''),
            project_epoch:String(studio.projectEpoch || '0')
        })
        pendingAccept = null
        notice = '已请求显式接收；等待 Session 确认。'
    }
    function discardTake(take) {
        if (!take || active || !serviceReady) return
        pendingDiscard = take
        discardDialog.open()
    }
    function submitDiscard() {
        const take = pendingDiscard
        if (!take || active) return
        studio.audioRecordingAction('discard', {
            take_id:String(take.id), confirmed:true,
            branch:String(studio.branchName || ''),
            expected_head:String(studio.revisionId || ''),
            project_epoch:String(studio.projectEpoch || '0')
        })
        pendingDiscard = null
        notice = '已请求删除这段待恢复录音；等待宿主确认。'
    }
    function gapDescription(gap) {
        if (!gap) return ''
        const start = decimalText(gap.start_frame), end = decimalText(gap.end_frame)
        const bounds = start && end ? (gap.exact === false ? '约 ' : '') + '[' + start + ', ' + end + ') 帧'
                                     : '帧范围未知'
        const names = sequenceValues(gap.tracks).map(id => trackName(id)).join('、') || '轨道未记录'
        const why = String(gap.reason || '原因未说明')
        return bounds + ' · ' + names + ' · ' + why
    }
    function targetChanged() {
        if (armed) disarm('工程版本/分支已变；旧布防目标已取消。')
        if (active) stopCapture()
        if (pendingPunch) {
            pendingPunch = null
            punchDialog.close()
            notice = '工程目标变化；补录确认已取消。'
        }
        if (pendingAccept) {
            pendingAccept = null
            recoveryDialog.close()
            notice = '工程目标变化；恢复确认已取消。'
        }
    }
    function observePendingTrack() {
        if (!pendingTrackId) return
        const created = audioTracks.find(track => String(track.id) === pendingTrackId)
        if (!created) return
        pendingTrackId = ''
        notice = '空白音频轨道“' + (created.name || created.id) + '”已创建；它尚未接入录音，请手动配置路由。'
    }
    function frameLabel(value) {
        const text = decimalText(value)
        return text ? text + ' 帧' : '—'
    }
    function takeLabel(take) {
        const modeLabel = take?.mode === 'punch' ? '补录' : '录音'
        const tags = []
        if (take?.partial) tags.push('部分录音')
        if (take?.recovered) tags.push('崩溃后恢复')
        if (take?.unknown_residual) tags.push('尾部范围不确定')
        if (!take?.partial && !take?.recovered && !take?.unknown_residual) tags.push('待确认')
        return modeLabel + ' · ' + tags.join(' · ')
    }
    function currentPunchTargets(take) {
        return (take?.routes || []).map(route => trackName(route.track_id)).join('、')
            || (take?.routes === undefined ? (take?.tracks || []).map(id => trackName(id)).join('、') : '无有效轨道路由')
    }


    Column {
        anchors.fill: parent
        spacing: Math.round(6 * root.densityScale)
        Rectangle {
            id: statusHeader
            width: parent.width
            height: Math.round(42 * root.densityScale)
            radius: 5
            color: S.panel
            border.width: 1; border.color: S.line
            Row {
                anchors.fill: parent; anchors.leftMargin: 10; anchors.rightMargin: 8; spacing: 8
                Glyph {
                    icon: 'record'; width: 15; height: 15
                    anchors.verticalCenter: parent.verticalCenter
                    tint: root.active ? S.red : root.armed ? S.amber : root.accent
                }
                Column {
                    width: Math.max(0, parent.width - stopButton.width - 36)
                    anchors.verticalCenter: parent.verticalCenter
                    spacing: 1
                    Ink {
                        text: root.active ? root.phaseLabel : root.armed ? '已布防 · 待录制' : '音频录音'
                        color: root.active ? S.red : root.armed ? S.amber : S.ink
                        font.pixelSize: 12; font.weight: Font.DemiBold
                    }
                    Ink {
                        objectName: 'audioRecord.status'
                        width: parent.width; text: root.statusLine; color: S.sub
                        font.pixelSize: 10; elide: Text.ElideRight
                    }
                }
                Pad {
                    id: stopButton
                    objectName: 'audioRecord.action.stop'
                    anchors.verticalCenter: parent.verticalCenter
                    visible: root.active
                    enabled: root.active && root.serviceReady
                    icon: 'stop'; label: root.phase === 'stopping' ? '仍在停止' : '停止录音'
                    tint: S.red; accent: S.red; solid: true
                    hint: '立即请求停止并保留可恢复录音；停止期间仍可再次操作'
                    onClicked: root.stopCapture()
                }
            }
        }
        Row {
            id: actionRow
            width: parent.width; spacing: 6
            Pad {
                objectName: 'audioRecord.action.arm'
                visible: !root.active && !root.armed
                enabled: root.armReady
                width: visible ? implicitWidth : 0
                icon: 'record'; label: '布防'; accent: root.accent; tint: root.accent
                hint: '只锁定当前目标；不会打开输入或开始录音'
                onClicked: root.arm()
            }
            Pad {
                objectName: 'audioRecord.action.start'
                visible: !root.active && root.armed
                enabled: root.armed && root.snapshotStillCurrent(root.armSnapshot)
                width: visible ? implicitWidth : 0
                icon: 'record'; label: root.mode === 'punch' ? '确认补录' : '开始录制'
                accent: S.red; tint: S.red; solid: true
                hint: '仅此明确操作会请求打开所选输入并录制有限的 [起始帧, 结束帧)'
                onClicked: root.requestStart()
            }
            Pad {
                objectName: 'audioRecord.action.disarm'
                visible: root.armed && !root.active
                width: visible ? implicitWidth : 0
                icon: 'close'; label: '取消布防'; tint: S.sub
                onClicked: root.disarm('布防已取消；输入仍保持关闭。')
            }
            Ink {
                width: Math.max(0, parent.width - implicitWidth - 10)
                height: Math.round(28 * root.densityScale)
                visible: !root.active && !root.armed
                verticalAlignment: Text.AlignVCenter
                text: root.armReady ? '配置完成后先布防，再明确开始录制。'
                    : root.active ? '' : root.configuredRoutes.error || (!root.sourceReady
                        ? '先刷新并选择一个明确的 PipeWire 输入源。'
                        : !root.outputReady ? '音频输出图未就绪；录音不可布防。'
                        : !root.rangeReady ? root.range.error
                        : '勾选至少两条音频轨道，并手动指定每个输入声道。')
                color: root.armReady ? S.sub : S.amber; font.pixelSize: 10; elide: Text.ElideRight
            }
        }
        ScrollView {
            id: scroll
            width: parent.width
            height: Math.max(0, parent.height - parent.spacing * 2 - statusHeader.height - actionRow.height)
            clip: true
            contentWidth: availableWidth
            ScrollBar.vertical.policy: ScrollBar.AsNeeded
            Column {
                width: scroll.availableWidth
                spacing: Math.round(9 * root.densityScale)

                Rectangle {
                    width: parent.width; height: sourceColumn.implicitHeight + 16
                    radius: 5; color: S.panel; border.width: 1; border.color: S.line
                    Column {
                        id: sourceColumn
                        anchors.fill: parent; anchors.margins: 8; spacing: 6
                        Row {
                            width: parent.width; spacing: 6
                            Ink { text: '输入设备'; color: S.ink; font.pixelSize: 12; font.weight: Font.DemiBold; anchors.verticalCenter: parent.verticalCenter }
                            Ink {
                                width: Math.max(0, parent.width - refreshSourcesButton.width - 84)
                                text: root.selectedSource ? (root.selectedSource.name || '已选音频源') + ' · ' + root.selectedSource.channels + ' 声道'
                                    : root.sources.length ? '未选择 · 不会自动连接' : '未枚举 · 设备保持关闭'
                                color: root.selectedSource ? S.mint : S.dim; font.pixelSize: 10
                                elide: Text.ElideRight; anchors.verticalCenter: parent.verticalCenter
                            }
                            Pad {
                                id: refreshSourcesButton
                                objectName: 'audioRecord.sourceRefresh'
                                label: '刷新设备'; pixels: 10; tint: S.sub
                                enabled: root.serviceReady && !root.active
                                hint: '显式重新枚举输入设备；刷新会清除旧选择与声道映射，不会自动重连'
                                onClicked: root.refreshSources()
                            }
                        }
                        Row {
                            width: parent.width; spacing: 6
                            ComboBox {
                                id: sourceSelector
                                objectName: 'audioRecord.sourceSelector'
                                width: parent.width; height: Math.round(30 * root.densityScale)
                                leftPadding: 8; rightPadding: 24
                                model: [{serial:'',label:'请选择音频输入源（不含系统回环监听）'}]
                                    .concat(root.sources.map(source => ({serial:String(source.serial || ''),
                                        label:String(source.name || '音频输入源') + ' · ' + String(source.channels || 0) + ' 声道'})))
                                textRole: 'label'
                                currentIndex: root.selectedSourceSerial
                                    ? Math.max(1, root.sources.findIndex(source => String(source.serial || '') === root.selectedSourceSerial) + 1) : 0
                                enabled: !root.active && !root.armed
                                onActivated: index => root.selectSource(index > 0 ? model[index].serial : '')
                                contentItem: Ink {
                                    text: sourceSelector.displayText; color: sourceSelector.enabled ? S.ink : S.dim
                                    font.pixelSize: 11; verticalAlignment: Text.AlignVCenter; elide: Text.ElideRight
                                }
                                indicator: Glyph {
                                    icon: 'down'; width: 12; height: 12
                                    x: sourceSelector.width - width - 7; anchors.verticalCenter: parent.verticalCenter; tint: S.sub
                                }
                                background: Rectangle {
                                    color: S.recess; radius: 4
                                    border.width: sourceSelector.activeFocus ? 1 : 0; border.color: root.accent
                                }
                                delegate: ItemDelegate {
                                    id: sourceChoice
                                    required property var modelData
                                    required property int index
                                    width: sourceSelector.width; height: 30
                                    text: sourceChoice.modelData.label
                                    highlighted: sourceSelector.highlightedIndex === index
                                    contentItem: Ink { text: sourceChoice.modelData.label; color: S.ink; font.pixelSize: 11; verticalAlignment: Text.AlignVCenter }
                                    background: Rectangle { color: sourceSelector.highlightedIndex === sourceChoice.index ? S.hover : S.panel }
                                }
                            }
                        }
                        Ink {
                            width: parent.width; text: root.selectedSource
                                ? '输入通道按真实硬件零基索引标记；每条轨道单独路由。重新连接后请刷新并重新选择。'
                                : '选择设备只保存本地选择，不打开输入。系统回环/监听源不会作为录音输入。'
                            color: S.dim; font.pixelSize: 10; wrapMode: Text.WordWrap
                        }
                    }
                }

                Rectangle {
                    width: parent.width; height: trackColumn.implicitHeight + 16
                    radius: 5; color: S.panel; border.width: 1; border.color: S.line
                    Column {
                        id: trackColumn
                        anchors.fill: parent; anchors.margins: 8; spacing: 7
                        Row {
                            width: parent.width; spacing: 6
                            Ink { text: '轨道路由'; color: S.ink; font.pixelSize: 12; font.weight: Font.DemiBold; anchors.verticalCenter: parent.verticalCenter }
                            Ink { text: root.audioTracks.length ? '逐轨选择硬件声道' : '尚无音频轨道'; color: S.dim; font.pixelSize: 10; anchors.verticalCenter: parent.verticalCenter }
                            Item { width: Math.max(0, parent.width - addTrackButton.width - 120); height: 1 }
                            Pad {
                                id: addTrackButton
                                objectName: 'audioRecord.track.add'
                                icon: 'plus'; label: '新建空白轨'; pixels: 10
                                enabled: !root.active && !root.armed && !!root.projectId
                                hint: '只创建一条空白音频轨道；不会创建片段、选路或开始录音'
                                onClicked: root.addAudioTrack()
                            }
                        }
                        Ink {
                            visible: root.audioTracks.length === 0
                            width: parent.width; text: '空工程也可在此创建空白音频轨。创建后仍须手动勾选参与轨道、选择输入声道并布防。'
                            color: S.sub; font.pixelSize: 11; wrapMode: Text.WordWrap
                        }
                        Repeater {
                            model: root.audioTracks
                            delegate: Rectangle {
                                id: routeCard
                                required property var modelData
                                required property int index
                                readonly property string routeTrackId: String(modelData.id || '')
                                readonly property var config: root.routeFor(routeTrackId)
                                readonly property string cardName: String(modelData.name || routeTrackId)
                                objectName: 'audioRecord.route.' + routeTrackId
                                width: trackColumn.width; height: routeContent.implicitHeight + 14
                                radius: 4; color: S.recess; border.width: 1
                                border.color: config.include ? Qt.alpha(root.accent, 0.6) : S.line
                                Column {
                                    id: routeContent
                                    anchors.fill: parent; anchors.margins: 7; spacing: 5
                                    Row {
                                        width: parent.width; spacing: 7
                                        CheckBox {
                                            id: includeCheck
                                            objectName: 'audioRecord.route.' + routeCard.routeTrackId + '.include'
                                            width: Math.round(54 * root.densityScale)
                                            checked: routeCard.config.include
                                            enabled: !root.active && !root.armed && root.sourceReady
                                            text: '录入'
                                            onToggled: root.setRoute(routeCard.routeTrackId, 'include', checked)
                                            contentItem: Ink {
                                                text: includeCheck.text; color: includeCheck.checked ? root.accent : S.ink
                                                font.pixelSize: 11; verticalAlignment: Text.AlignVCenter
                                                leftPadding: 3
                                            }
                                            indicator: Rectangle {
                                                implicitWidth: 16; implicitHeight: 16; x: 0; y: (parent.height - height) / 2
                                                radius: 3; color: includeCheck.checked ? root.accent : S.edge
                                                border.width: 1; border.color: includeCheck.checked ? root.accent : S.dim
                                                Glyph { anchors.centerIn: parent; width: 11; height: 11; icon: 'check'; tint: S.edge; visible: includeCheck.checked }
                                            }
                                        }
                                        Column {
                                            width: Math.max(0, parent.width - includeCheck.width - 8); spacing: 1
                                            Ink { width: parent.width; text: routeCard.cardName; color: S.ink; font.pixelSize: 11; elide: Text.ElideRight }
                                            Ink { width: parent.width; text: '轨道 ID · ' + routeCard.routeTrackId; color: S.dim; font.family: S.mono; font.pixelSize: 9; elide: Text.ElideRight }
                                        }
                                    }
                                    Flow {
                                        width: parent.width; spacing: 5
                                        ComboBox {
                                            id: routeModeCombo
                                            objectName: 'audioRecord.route.' + routeCard.routeTrackId + '.mode'
                                            width: Math.min(112, parent.width); height: Math.round(28 * root.densityScale)
                                            model: [{value:'mono',label:'单声道'}, {value:'stereo',label:'立体声'}]
                                            textRole: 'label'
                                            currentIndex: routeCard.config.mode === 'stereo' ? 1 : 0
                                            enabled: !root.active && !root.armed && routeCard.config.include
                                            onActivated: index => root.setRoute(routeCard.routeTrackId, 'mode', model[index].value)
                                            contentItem: Ink { text: routeModeCombo.displayText; color: routeModeCombo.enabled ? S.ink : S.dim; font.pixelSize: 10; verticalAlignment: Text.AlignVCenter }
                                            indicator: Glyph { icon: 'down'; width: 11; height: 11; x: parent.width - 16; anchors.verticalCenter: parent.verticalCenter; tint: S.sub }
                                            background: Rectangle { color: S.edge; radius: 3; border.width: parent.activeFocus ? 1 : 0; border.color: root.accent }
                                            delegate: ItemDelegate {
                                                id: routeModeChoice
                                                required property var modelData; required property int index
                                                width: routeModeCombo.width; height: 28; text: modelData.label
                                                contentItem: Ink { text: routeModeChoice.modelData.label; color: S.ink; font.pixelSize: 10; verticalAlignment: Text.AlignVCenter }
                                                background: Rectangle { color: routeModeChoice.highlighted ? S.hover : S.panel }
                                            }
                                        }
                                        ComboBox {
                                            id: routeLeftCombo
                                            objectName: 'audioRecord.route.' + routeCard.routeTrackId + '.left'
                                            width: Math.min(210, Math.max(128, parent.width)); height: Math.round(28 * root.densityScale)
                                            model: root.channelChoices; textRole: 'label'
                                            currentIndex: Number(routeCard.config.left) >= 0 ? Number(routeCard.config.left) : -1
                                            enabled: !root.active && !root.armed && routeCard.config.include && root.sourceReady
                                            onActivated: index => root.setRoute(routeCard.routeTrackId, 'left', model[index].index)
                                            contentItem: Ink { text: routeLeftCombo.currentIndex < 0 ? '选择' + (routeCard.config.mode === 'stereo' ? '左' : '单声道') + '输入' : routeLeftCombo.displayText; color: routeLeftCombo.enabled ? S.ink : S.dim; font.pixelSize: 10; verticalAlignment: Text.AlignVCenter; elide: Text.ElideRight }
                                            indicator: Glyph { icon: 'down'; width: 11; height: 11; x: parent.width - 16; anchors.verticalCenter: parent.verticalCenter; tint: S.sub }
                                            background: Rectangle { color: S.edge; radius: 3; border.width: parent.activeFocus ? 1 : 0; border.color: root.accent }
                                            delegate: ItemDelegate {
                                                id: routeLeftChoice
                                                required property var modelData; required property int index
                                                width: routeLeftCombo.width; height: 28; text: modelData.label
                                                contentItem: Ink { text: routeLeftChoice.modelData.label; color: S.ink; font.pixelSize: 10; verticalAlignment: Text.AlignVCenter }
                                                background: Rectangle { color: routeLeftChoice.highlighted ? S.hover : S.panel }
                                            }
                                        }
                                        ComboBox {
                                            id: routeRightCombo
                                            objectName: 'audioRecord.route.' + routeCard.routeTrackId + '.right'
                                            visible: routeCard.config.mode === 'stereo'
                                            width: Math.min(210, Math.max(128, parent.width)); height: Math.round(28 * root.densityScale)
                                            model: root.channelChoices; textRole: 'label'
                                            currentIndex: Number(routeCard.config.right) >= 0 ? Number(routeCard.config.right) : -1
                                            enabled: visible && !root.active && !root.armed && routeCard.config.include && root.sourceReady
                                            onActivated: index => root.setRoute(routeCard.routeTrackId, 'right', model[index].index)
                                            contentItem: Ink { text: routeRightCombo.currentIndex < 0 ? '选择右声道输入' : routeRightCombo.displayText; color: routeRightCombo.enabled ? S.ink : S.dim; font.pixelSize: 10; verticalAlignment: Text.AlignVCenter; elide: Text.ElideRight }
                                            indicator: Glyph { icon: 'down'; width: 11; height: 11; x: parent.width - 16; anchors.verticalCenter: parent.verticalCenter; tint: S.sub }
                                            background: Rectangle { color: S.edge; radius: 3; border.width: parent.activeFocus ? 1 : 0; border.color: root.accent }
                                            delegate: ItemDelegate {
                                                id: routeRightChoice
                                                required property var modelData; required property int index
                                                width: routeRightCombo.width; height: 28; text: modelData.label
                                                contentItem: Ink { text: routeRightChoice.modelData.label; color: S.ink; font.pixelSize: 10; verticalAlignment: Text.AlignVCenter }
                                                background: Rectangle { color: routeRightChoice.highlighted ? S.hover : S.panel }
                                            }
                                        }
                                    }
                                }
                            }
                        }
                        Ink {
                            visible: root.audioTracks.length > 0
                            width: parent.width; text: root.configuredRoutes.error || '每条参与轨道各自保存单声道或左右声道硬件索引；声道须互不含糊。'
                            color: root.configuredRoutes.valid ? S.dim : S.amber; font.pixelSize: 10; wrapMode: Text.WordWrap
                        }
                    }
                }

                Rectangle {
                    width: parent.width; height: rangeColumn.implicitHeight + 16
                    radius: 5; color: S.panel; border.width: 1; border.color: S.line
                    Column {
                        id: rangeColumn
                        anchors.fill: parent; anchors.margins: 8; spacing: 6
                        Ink { text: '有限录音区间'; color: S.ink; font.pixelSize: 12; font.weight: Font.DemiBold }
                        Row {
                            width: parent.width; spacing: 8
                            Column {
                                width: (parent.width - parent.spacing) / 2; spacing: 3
                                Ink { text: '起始 QN · 含'; color: S.sub; font.pixelSize: 10 }
                                Entry {
                                    objectName: 'audioRecord.range.start'
                                    width: parent.width; value: root.startInput; display: root.startInput
                                    numeric: true; tint: S.ink; base: S.recess; pixels: 11
                                    enabled: !root.active && !root.armed
                                    hint: '编辑起始四分音符位置；回车提交后会重新显示精确工程帧'
                                    onCommit: value => { root.disarm('区间已编辑；请重新布防。'); root.startInput = value }
                                }
                            }
                            Column {
                                width: (parent.width - parent.spacing) / 2; spacing: 3
                                Ink { text: '结束 QN · 不含'; color: S.sub; font.pixelSize: 10 }
                                Entry {
                                    objectName: 'audioRecord.range.end'
                                    width: parent.width; value: root.endInput; display: root.endInput
                                    numeric: true; tint: S.ink; base: S.recess; pixels: 11
                                    enabled: !root.active && !root.armed
                                    hint: '录音使用 [起始帧, 结束帧)，结束帧不录入'
                                    onCommit: value => { root.disarm('区间已编辑；请重新布防。'); root.endInput = value }
                                }
                            }
                        }
                        Ink {
                            objectName: 'audioRecord.range.frames'
                            width: parent.width
                            text: root.range.valid
                                ? root.positionText(root.startInput) + ' · 第 ' + root.range.startFrame + ' 帧  →  '
                                    + root.positionText(root.endInput) + ' · 第 ' + root.range.endFrame + ' 帧\n'
                                    + '精确半开区间 [' + root.range.startFrame + ', ' + root.range.endFrame + ') · '
                                    + root.range.length + ' 帧 · ' + Number(root.studio.project.sample_rate).toLocaleString(Qt.locale(), 'f', 0) + ' Hz'
                                : root.range.error
                            color: root.range.valid ? S.mint : S.amber; font.family: S.mono; font.pixelSize: 10
                            wrapMode: Text.WordWrap
                        }
                        Ink {
                            width: parent.width
                            text: '区间是本次唯一写入范围 [S,E)：不含预卷、不自动延长。缺失输入以 gap 明示，绝不伪装成录到的静音。'
                            color: S.dim; font.pixelSize: 10; wrapMode: Text.WordWrap
                        }
                    }
                }

                Rectangle {
                    width: parent.width; height: modeColumn.implicitHeight + 16
                    radius: 5; color: S.panel; border.width: 1; border.color: S.line
                    Column {
                        id: modeColumn
                        anchors.fill: parent; anchors.margins: 8; spacing: 6
                        Ink { text: '录制方式'; color: S.ink; font.pixelSize: 12; font.weight: Font.DemiBold }
                        Row {
                            width: parent.width; spacing: 6
                            Pad {
                                objectName: 'audioRecord.mode.record'
                                label: '录音'; checked: root.mode === 'record'; accent: root.accent
                                enabled: !root.active && !root.armed
                                hint: '在当前快照目标上记录新的有限音频片段'
                                onClicked: { root.disarm(); root.mode = 'record' }
                            }
                            Pad {
                                objectName: 'audioRecord.mode.punch'
                                label: '补录'; checked: root.mode === 'punch'; accent: S.amber
                                enabled: !root.active && !root.armed
                                hint: '只替换本区间内确认录到的有效范围；开始前必须确认'
                                onClicked: { root.disarm(); root.mode = 'punch' }
                            }
                        }
                        Ink {
                            width: parent.width
                            text: root.mode === 'punch'
                                ? '补录会以当前轨道/区间为目标，并在正式录制前再次核对工程分支与版本；只有有效数据段替换原内容。'
                                : '普通录音保留为待检查 take；不会因录制完成而自动写入工程。'
                            color: root.mode === 'punch' ? S.amber : S.sub; font.pixelSize: 10; wrapMode: Text.WordWrap
                        }
                    }
                }

                Rectangle {
                    width: parent.width; height: recoveryColumn.implicitHeight + 16
                    radius: 5; color: S.panel; border.width: 1; border.color: root.takes.length ? Qt.alpha(S.amber, 0.55) : S.line
                    Column {
                        id: recoveryColumn
                        anchors.fill: parent; anchors.margins: 8; spacing: 7
                        Row {
                            width: parent.width; spacing: 6
                            Ink { text: '待检查 / 恢复'; color: root.takes.length ? S.amber : S.ink; font.pixelSize: 12; font.weight: Font.DemiBold; anchors.verticalCenter: parent.verticalCenter }
                            Ink { text: root.takes.length ? root.takes.length + ' 段待处理' : '未发现待恢复录音'; color: S.dim; font.pixelSize: 10; anchors.verticalCenter: parent.verticalCenter }
                            Item { width: Math.max(0, parent.width - refreshTakesButton.width - 130); height: 1 }
                            Pad {
                                id: refreshTakesButton
                                objectName: 'audioRecord.recovery.refresh'
                                label: '检查恢复'; pixels: 10; tint: S.sub
                                enabled: root.serviceReady && !root.active
                                hint: '只扫描此工程可访问的录音恢复记录，不枚举或打开任何输入设备'
                                onClicked: root.refreshTakes()
                            }
                        }
                        Ink {
                            visible: root.takes.length === 0
                            width: parent.width
                            text: '录音完成、异常停止或重启后仍须在此显式检查和选择提交。未录到的区间会显示为 gap，不是静音。'
                            color: S.sub; font.pixelSize: 10; wrapMode: Text.WordWrap
                        }
                        Repeater {
                            model: root.takes
                            delegate: Rectangle {
                                id: takeCard
                                required property var modelData
                                required property int index
                                readonly property var take: modelData
                                readonly property string takeId: String(take.id || '')
                                objectName: 'audioRecord.take.' + takeId
                                width: recoveryColumn.width; height: takeContent.implicitHeight + 14
                                radius: 4; color: S.recess; border.width: 1
                                border.color: take.unknown_residual || take.partial ? S.amber : S.line
                                Column {
                                    id: takeContent
                                    anchors.fill: parent; anchors.margins: 7; spacing: 4
                                    Row {
                                        width: parent.width; spacing: 6
                                        Ink { text: root.takeLabel(takeCard.take); color: S.ink; font.pixelSize: 11; font.weight: Font.DemiBold }
                                        Item { width: Math.max(0, parent.width - takeStatus.width - 150); height: 1 }
                                        Ink {
                                            id: takeStatus
                                            objectName: 'audioRecord.take.' + takeCard.takeId + '.status'
                                            text: root.takeTargetCurrent(takeCard.take) ? '目标匹配' : '目标版本已变化'
                                            color: root.takeTargetCurrent(takeCard.take) ? S.mint : S.red
                                            font.pixelSize: 9
                                        }
                                    }
                                    Ink {
                                        width: parent.width
                                        text: 'Take ' + takeCard.takeId + ' · 工程 ' + String(takeCard.take.project_id || '未知')
                                            + ' · 分支/版本 ' + String(takeCard.take.branch || '未知') + ' / ' + String(takeCard.take.expected_head || '未知')
                                        color: S.dim; font.family: S.mono; font.pixelSize: 9; wrapMode: Text.WrapAnywhere
                                    }
                                    Ink {
                                        width: parent.width
                                        text: '录音帧 [' + (root.decimalText(takeCard.take.start_frame) || '未知') + ', '
                                            + (root.decimalText(takeCard.take.end_frame) || '未知') + ') · 已捕获 '
                                            + root.frameLabel(takeCard.take.captured_frames) + ' · 掉帧 '
                                            + root.frameLabel(takeCard.take.dropped_frames)
                                            + (takeCard.take.unknown_residual ? ' · 尾部范围未知' : '')
                                        color: takeCard.take.dropped_frames && String(takeCard.take.dropped_frames) !== '0' ? S.amber : S.sub
                                        font.pixelSize: 10; wrapMode: Text.WordWrap
                                    }
                                    Ink {
                                        width: parent.width
                                        text: '轨道：' + (root.takeTrackIds(takeCard.take).map(id => root.trackName(id)).join('、') || '未记录')
                                        color: S.sub; font.pixelSize: 10; wrapMode: Text.WordWrap
                                    }
                                    Column {
                                        width: parent.width; spacing: 2; visible: root.takeGaps(takeCard.take).length > 0
                                        Ink { text: '未录到的 gap（不是静音）：'; color: S.amber; font.pixelSize: 10; font.weight: Font.DemiBold }
                                        Repeater {
                                            model: root.takeGaps(takeCard.take)
                                            delegate: Ink {
                                                required property var modelData; required property int index
                                                width: recoveryColumn.width - 16
                                                text: '• ' + root.gapDescription(modelData)
                                                color: S.amber; font.pixelSize: 9; wrapMode: Text.WordWrap
                                            }
                                        }
                                    }
                                    Ink {
                                        visible: !!takeCard.take.reason || !!takeCard.take.error || !!takeCard.take.message
                                        width: parent.width
                                        text: String(takeCard.take.error || takeCard.take.message || takeCard.take.reason || '')
                                        color: S.red; font.pixelSize: 10; wrapMode: Text.WordWrap
                                    }
                                    Ink {
                                        visible: !root.validTakeBytes(takeCard.take)
                                        width: parent.width
                                        text: '没有可验证的捕获帧或明确轨道；不可提交。可保留记录等待检查或在确认后删除。'
                                        color: S.red; font.pixelSize: 10; wrapMode: Text.WordWrap
                                    }
                                    Row {
                                        width: parent.width; spacing: 6
                                        Pad {
                                            objectName: 'audioRecord.take.' + takeCard.takeId + '.accept'
                                            label: takeCard.take.recovered || takeCard.take.partial ? '确认恢复并提交' : '接收到工程'
                                            icon: 'check'; tint: S.mint; accent: S.mint
                                            enabled: !root.active && root.serviceReady && root.takeTargetCurrent(takeCard.take)
                                                && root.validTakeBytes(takeCard.take)
                                            hint: !root.takeTargetCurrent(takeCard.take)
                                                ? '该 take 钉定的工程分支/版本已改变；避免写入错误目标'
                                                : '显式写入工程；恢复/不完整内容会再要求确认'
                                            onClicked: root.acceptTake(takeCard.take)
                                        }
                                        Pad {
                                            objectName: 'audioRecord.take.' + takeCard.takeId + '.discard'
                                            label: '删除…'; icon: 'delete'; tint: S.red; accent: S.red
                                            enabled: !root.active && root.serviceReady
                                            hint: '删除待恢复录音前必须再次确认'
                                            onClicked: root.discardTake(takeCard.take)
                                        }
                                    }
                                }
                            }
                        }
                    }
                }

                Rectangle {
                    width: parent.width; height: 42
                    radius: 4; color: '#30271e'; border.width: 1; border.color: '#745631'
                    visible: !!root.notice || !!root.recordingState.error
                    Ink {
                        anchors.fill: parent; anchors.margins: 7
                        text: root.notice || String(root.recordingState.error || '')
                        color: root.recordingState.error ? S.red : '#e7c99d'; font.pixelSize: 10; wrapMode: Text.WordWrap
                    }
                }
            }
        }
    }

    Dialog {
        id: punchDialog
        objectName: 'audioRecord.punch.dialog'
        title: '确认补录范围与覆盖目标'
        modal: true; focus: true
        standardButtons: Dialog.Ok | Dialog.Cancel
        parent: Overlay.overlay
        x: Math.round((parent.width - width) / 2); y: Math.round((parent.height - height) / 2)
        width: Math.min(500, root.width - 24)
        onOpened: { root.punchAcknowledged = false; punchAck.forceActiveFocus() }
        onAccepted: {
            const target = root.pendingPunch
            if (!root.punchAcknowledged) { root.notice = '请先明确确认补录可能替换原有音频范围。'; return }
            root.pendingPunch = null
            root.startCapture(target)
        }
        onRejected: { root.pendingPunch = null; root.punchAcknowledged = false }
        contentItem: Column {
            spacing: 8
            Ink {
                width: parent.width
                text: {
                    const target = root.pendingPunch
                    if (!target) return '补录目标已失效。'
                    return '工程 ' + target.project_id + ' · 分支/版本 ' + target.branch + ' / ' + target.expected_head
                        + '\n范围 [' + target.start_frame + ', ' + target.end_frame + ') 帧；轨道：'
                        + root.currentPunchTargets({routes:target.routes})
                        + '\n仅实际捕获的有效片段会替换原内容；未捕获的 gap 不是静音。输入丢失后，原始目标仍受版本校验保护。'
                }
                color: punchDialog.palette.windowText; font.pixelSize: 11; wrapMode: Text.WrapAtWordBoundaryOrAnywhere
            }
            CheckBox {
                id: punchAck
                objectName: 'audioRecord.punch.confirm'
                text: '我已核对工程版本、轨道和范围，并同意仅有效片段替换原内容。'
                checked: root.punchAcknowledged
                onToggled: root.punchAcknowledged = checked
                contentItem: Ink { text: punchAck.text; color: punchDialog.palette.windowText; font.pixelSize: 10; wrapMode: Text.WordWrap; leftPadding: 24 }
                indicator: Rectangle {
                    implicitWidth: 16; implicitHeight: 16; x: 0; y: (parent.height - height) / 2
                    radius: 3; color: punchAck.checked ? root.accent : S.edge
                    border.width: 1; border.color: punchAck.checked ? root.accent : S.dim
                    Glyph { anchors.centerIn: parent; width: 11; height: 11; icon: 'check'; tint: S.edge; visible: punchAck.checked }
                }
            }
        }
    }
    Dialog {
        id: recoveryDialog
        objectName: 'audioRecord.recovery.dialog'
        title: '确认接收不完整或恢复的录音'
        modal: true; focus: true
        standardButtons: Dialog.Ok | Dialog.Cancel
        parent: Overlay.overlay
        x: Math.round((parent.width - width) / 2); y: Math.round((parent.height - height) / 2)
        width: Math.min(500, root.width - 24)
        onOpened: { root.recoveryAcknowledged = false; recoveryAck.forceActiveFocus() }
        onAccepted: {
            const take = root.pendingAccept
            if (!root.recoveryAcknowledged) { root.notice = '请勾选确认；不完整范围不会补为静音。'; return }
            root.pendingAccept = null
            root.submitAccept(take, true)
        }
        onRejected: { root.pendingAccept = null; root.recoveryAcknowledged = false }
        contentItem: Column {
            spacing: 8
            Ink {
                width: parent.width
                text: {
                    const take = root.pendingAccept
                    if (!take) return '恢复目标已失效。'
                    const gaps = root.takeGaps(take).map(gap => root.gapDescription(gap)).join('\n')
                    return '工程 ' + String(take.project_id || '未知') + ' · 分支/版本 '
                        + String(take.branch || '未知') + ' / ' + String(take.expected_head || '未知')
                        + '\n录音帧 [' + String(take.start_frame || '未知') + ', ' + String(take.end_frame || '未知') + ')'
                        + ' · 已捕获 ' + root.frameLabel(take.captured_frames)
                        + (gaps ? '\n未录到（不是静音）：\n' + gaps : '')
                        + (take.unknown_residual ? '\n尾部范围不确定；不会把未知尾部声称为已录。' : '')
                }
                color: recoveryDialog.palette.windowText; font.pixelSize: 11; wrapMode: Text.WrapAtWordBoundaryOrAnywhere
            }
            CheckBox {
                id: recoveryAck
                objectName: 'audioRecord.recovery.confirm'
                text: '我已检查缺口/恢复状态，并确认仅提交实际捕获的数据。'
                checked: root.recoveryAcknowledged
                onToggled: root.recoveryAcknowledged = checked
                contentItem: Ink { text: recoveryAck.text; color: recoveryDialog.palette.windowText; font.pixelSize: 10; wrapMode: Text.WordWrap; leftPadding: 24 }
                indicator: Rectangle {
                    implicitWidth: 16; implicitHeight: 16; x: 0; y: (parent.height - height) / 2
                    radius: 3; color: recoveryAck.checked ? root.accent : S.edge
                    border.width: 1; border.color: recoveryAck.checked ? root.accent : S.dim
                    Glyph { anchors.centerIn: parent; width: 11; height: 11; icon: 'check'; tint: S.edge; visible: recoveryAck.checked }
                }
            }
        }
    }
    Dialog {
        id: discardDialog
        objectName: 'audioRecord.recovery.discardDialog'
        title: '永久删除待恢复录音？'
        modal: true; focus: true
        standardButtons: Dialog.Yes | Dialog.Cancel
        parent: Overlay.overlay
        x: Math.round((parent.width - width) / 2); y: Math.round((parent.height - height) / 2)
        width: Math.min(460, root.width - 24)
        onAccepted: root.submitDiscard()
        onRejected: root.pendingDiscard = null
        contentItem: Ink {
            width: discardDialog.width - 32
            text: {
                const take = root.pendingDiscard
                if (!take) return '录音记录已变化。'
                return '删除 take ' + String(take.id || '未知') + '（工程 ' + String(take.project_id || '未知')
                    + '，' + root.frameLabel(take.captured_frames) + '）？此操作不可撤销。'
            }
            color: discardDialog.palette.windowText; font.pixelSize: 11; wrapMode: Text.WrapAtWordBoundaryOrAnywhere
        }
    }
}
