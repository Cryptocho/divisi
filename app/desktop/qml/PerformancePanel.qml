pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import QtQuick.Window
import "Style.js" as S

Item {
    id: root
    objectName: 'performance.panel'
    required property var studio
    required property var track
    property color accent: S.amber
    property real densityScale: 1
    readonly property string projectContextKey: JSON.stringify([
        String(studio.project?.id || ""), Number(studio.projectEpoch || 0)
    ])
    readonly property bool selectedInstrument: !!track && track.kind === 'instrument'
    readonly property bool selectedSourceFrozen: !!track?.pre_fader_freeze
    readonly property bool audioReady: !!studio.capabilities?.audio && !studio.audioOutputError
    readonly property bool selectedArmed: selectedInstrument && studio.armedMidiTrackId === track.id
    readonly property bool midiMonitoring: !!studio.midiMonitorEnabled
    readonly property bool midiInputReady: !!studio.capabilities?.midi_input && !studio.midiInputError
    readonly property var takes: studio.midiTakes || []
    readonly property var activeTake: takes.find(t => ['starting', 'recording', 'stopping'].includes(t.status)) || null
    readonly property var retainedTakes: takes.filter(t => !['starting', 'recording', 'stopping'].includes(t.status))
    readonly property string keyboardTargetTrackId: activeTake?.track_id || track?.id || ''
    readonly property string keyboardNoteTargetTrackId:
        selectedArmed || (activeTake && studio.armedMidiTrackId === activeTake.track_id)
            ? String(studio.armedMidiTrackId || '') : keyboardTargetTrackId
    readonly property bool keyboardTargetFrozen: trackFrozen(keyboardTargetTrackId) ||
        trackFrozen(keyboardNoteTargetTrackId)
    readonly property bool armedSourceFrozen: trackFrozen(studio.armedMidiTrackId)
    readonly property string sourceFreezeNotice: keyboardTargetFrozen
        ? '当前键盘 / Take 目标已冻结；请在混音器该轨道点击「解冻」后再输入。'
        : selectedSourceFrozen ? '所选音源已冻结；请在混音器该轨道点击「解冻」后再编辑。'
        : armedSourceFrozen ? '已布置的 MIDI 目标已冻结；外部输入监听已停用，请在混音器解冻。' : ''
    readonly property bool drumTarget: {
        const owner = (studio.project.tracks || []).find(item => item.id === keyboardNoteTargetTrackId)
        const devices = studio.project.devices || []
        return (owner?.device_ids || []).some(deviceId =>
            devices.some(device => device.id === deviceId && device.kind === 'drums'))
    }
    property int keyboardOctaveOffset: 0
    readonly property int keyboardBaseNote: (drumTarget ? 36 : 48) + keyboardOctaveOffset * 12
    readonly property string keyboardRangeLabel: noteName(keyboardBaseNote) + '–' + noteName(keyboardBaseNote + 23)
    readonly property string midiTargetLabel: studio.armedMidiTrackId ? trackName(studio.armedMidiTrackId)
        : selectedInstrument ? (track.name || track.id) : '请先选择乐器轨道'
    readonly property bool keyboardTargetInstrument: !!studio.project?.tracks?.find(item => item.id === keyboardNoteTargetTrackId && item.kind === 'instrument')
    readonly property bool canPlayKeyboard: audioReady && keyboardTargetInstrument && !keyboardTargetFrozen
    readonly property bool keyboardApiAvailable: typeof studio.keyboardMidiNote === 'function' &&
                                                 typeof studio.auditionMidiNote === 'function' &&
                                                 typeof studio.releaseKeyboardMidiNotes === 'function'
    readonly property bool keyboardActive: keyboard.keyboardActive
    readonly property string connectionText: {
        const issues = []
        if (!audioReady) issues.push(studio.audioOutputError || 'PipeWire 音频输出未连接')
        if (studio.midiInputError) issues.push('MIDI 输入：' + studio.midiInputError)
        else if (!midiInputReady) issues.push((studio.midiInputDevices || []).length
            ? 'MIDI 输入尚未连接；布置轨道或开启监听时会建立连接'
            : '未发现 MIDI 输入源；可刷新或连接设备')
        if (!keyboardTargetInstrument) issues.push('选择乐器轨道后才能布置与演奏')
        if (selectedInstrument && !selectedArmed) issues.push('当前乐器尚未布置为外部 MIDI 输入目标')
        if (selectedArmed && !midiMonitoring) issues.push('外部 MIDI 监听已关闭；电脑键盘仍可试听')
        if (!keyboardApiAvailable) issues.push('主机尚未提供电脑键盘实时 MIDI 接口')
        return issues.join('　·　')
    }
    readonly property var audioChoices: {
        const rows = [{ id: '', label: '系统默认音频输出', selectable: true }]
        const devices = studio.audioOutputDevices || []
        const selectedId = String(studio.audioOutputDeviceId || '')
        if (selectedId && !devices.some(d => d.id === selectedId))
            rows.push({ id: selectedId, label: studio.audioOutputError || '所选音频输出已断开', selectable: false })
        for (const device of devices)
            rows.push({ id: device.id, label: device.description || device.name || device.id, selectable: true })
        return rows
    }
    readonly property int audioChoiceIndex: {
        const index = audioChoices.findIndex(choice => choice.id === String(studio.audioOutputDeviceId || ''))
        return index < 0 ? 0 : index
    }
    readonly property var midiChoices: {
        const rows = [{ id: '', source_slot: 0, label: '系统默认 MIDI 输入', selectable: true }]
        const devices = studio.midiInputDevices || []
        const selectedId = String(studio.midiInputDeviceId || '')
        if (selectedId && !devices.some(d => d.id === selectedId))
            rows.push({ id: selectedId, source_slot: -1,
                        label: studio.midiInputDeviceName || '所选 MIDI 输入已断开', selectable: false })
        for (const device of devices)
            rows.push({ id: device.id, source_slot: device.source_slot,
                        label: device.description || device.name || device.id, selectable: true })
        return rows
    }
    readonly property int midiChoiceIndex: {
        const index = midiChoices.findIndex(choice => choice.id === String(studio.midiInputDeviceId || ''))
        return index < 0 ? 0 : index
    }
    property string discardRequestId: ''

    function trackName(trackId) {
        const tracks = studio.project.tracks || []
        const found = tracks.find(item => item.id === trackId)
        return found?.name || trackId || '未知轨道'
    }
    function trackById(trackId) {
        return (studio.project.tracks || []).find(item => item.id === trackId) || null
    }
    function trackFrozen(trackId) {
        return !!trackById(trackId)?.pre_fader_freeze
    }
    function enforceFrozenMidiInput() {
        if (armedSourceFrozen && midiMonitoring)
            studio.setMidiMonitorEnabled(false)
        if (keyboardTargetFrozen && keyboard)
            keyboard.resetCapture()
    }
    function noteName(pitch) {
        const names = ['C', 'C♯', 'D', 'D♯', 'E', 'F', 'F♯', 'G', 'G♯', 'A', 'A♯', 'B']
        return names[pitch % 12] + (Math.floor(pitch / 12) - 1)
    }
    function statusLabel(status) {
        if (status === 'ready') return '已保留 · 可提交'
        if (status === 'incomplete') return '部分录音 · 需明确提交'
        if (status === 'stale') return '版本冲突 · 基线已变化'
        if (status === 'failed') return '提交失败 · 录音已保留'
        if (status === 'committing') return '正在提交'
        if (status === 'empty') return '没有可用音符或控制事件'
        if (status === 'invalid') return '录音计划无效'
        return status || '已保留'
    }
    function takeStatusLabel(take) {
        let label = statusLabel(take.status)
        if (take.partial && take.status !== 'incomplete') label += ' · 部分'
        if (take.interrupted) label += ' · 音频中断'
        if (take.source_terminal) label += ' · MIDI 源终止'
        if (take.partial_accepted) label += ' · 已接受部分'
        return label
    }
    function hasTakeContent(take) {
        return Number(take?.note_count || 0) > 0 ||
               Number(take?.control_count || 0) > 0
    }
    function takeContentSummary(take) {
        const parts = []
        const noteCount = Number(take?.note_count || 0)
        const controlCount = Number(take?.control_count || 0)
        if (noteCount > 0) parts.push(noteCount + ' 个音符')
        if (controlCount > 0) parts.push(controlCount + ' 个控制事件（CC/弯音）')
        return parts.length ? parts.join(' · ') : '0 个 MIDI 事件'
    }
    function hasConflict(take) {
        if (take.status === 'stale') return true
        if (take.project_id && studio.project.id && take.project_id !== studio.project.id) return true
        if (take.base_revision && studio.revisionId && take.base_revision !== studio.revisionId) return true
        if (take.branch && studio.branchName && take.branch !== studio.branchName) return true
        return false
    }
    function isRepositoryMismatch(take) {
        return !!take.project_id && !!studio.project?.id && take.project_id !== studio.project.id
    }
    function acceptHint(take) {
        const branchLabel = take.branch ? '“' + take.branch + '”' : '录音时的原分支'
        const explicitPartial = take.partial ? '明确接受部分录音后，' : ''
        if (isRepositoryMismatch(take))
            return explicitPartial + '请先重新打开录音时的原工程并切回分支 ' + branchLabel +
                   ' 后再提交。只作用于冻结的原工程/分支/版本，不会写入当前另存副本或自动重基线。'
        if (take.status === 'stale')
            return explicitPartial + '请先切回录音时的冻结分支 ' + branchLabel +
                   ' 后再提交；只使用冻结版本，不会自动重基线。'
        return take.partial ? '明确接受部分录音并作为一个事务提交' : '将录音作为一个事务提交到原工程分支'
    }
    function hasOverflow(take) {
        const reason = String(take.reason || '').toLowerCase()
        return !!take.overflowed || Number(take.dropped_events || 0) > 0 ||
               Number(take.rejected_events || 0) > 0 || !!take.partial || !!take.loss_reason ||
               !!take.interrupted || !!take.source_terminal ||
               reason.includes('rejected') || reason.includes('溢出') || reason.includes('丢弃')
    }
    function overflowSummary(take) {
        const dropped = Number(take.dropped_events || 0)
        const rejected = Number(take.rejected_events || 0)
        const parts = []
        if (dropped > 0)
            parts.push((take.dropped_events_exact === false ? '至少丢失 ' : '丢失 ') + dropped + ' 个 MIDI 事件')
        else if (take.overflowed)
            parts.push(take.dropped_events_exact === false ? '丢失事件数量不精确' : '检测到捕获缺口')
        if (rejected > 0) parts.push('拒收 ' + rejected + ' 个事件')
        if (!parts.length && take.partial && !take.interrupted && !take.source_terminal)
            parts.push('部分录音')
        return parts.join(' · ')
    }
    function lossSpan(take) {
        const parts = []
        const firstFrame = take.loss_start_frame
        const endFrame = take.loss_end_frame
        if (firstFrame !== undefined && firstFrame !== null && endFrame !== undefined && endFrame !== null &&
            (Number(firstFrame) !== 0 || Number(endFrame) !== 0))
            parts.push('捕获帧 [' + firstFrame + ', ' + endFrame + ')')
        const firstSequence = take.loss_first_sequence
        const lastSequence = take.loss_last_sequence
        if (firstSequence !== undefined && firstSequence !== null && lastSequence !== undefined &&
            lastSequence !== null && (Number(firstSequence) !== 0 || Number(lastSequence) !== 0))
            parts.push('事件序号 ' + firstSequence + '–' + lastSequence)
        return parts.join(' · ')
    }
    function takeReason(take) {
        const parts = []
        const loss = overflowSummary(take)
        if (loss) parts.push(loss)
        if (take.partial)
            parts.push(take.partial_accepted ? '部分录音已被明确接受' : '录音内容不完整')
        if (take.interrupted) parts.push('PipeWire 音频流中断；Take 已保留且不会自动提交')
        if (take.source_terminal) parts.push('MIDI 输入源已终止')
        if (take.loss_reason) parts.push('缺口原因：' + take.loss_reason)
        if (take.termination_reason) parts.push('终止原因：' + take.termination_reason)
        const span = lossSpan(take)
        if (span) parts.push(span)
        if (take.reason && take.reason !== take.loss_reason && take.reason !== take.termination_reason)
            parts.push(take.reason)
        if (hasConflict(take)) {
            let detail = '基线 ' + (take.base_revision || '未知') + '，当前 ' + (studio.revisionId || '未知')
            if (take.branch) detail += ' · 分支 ' + take.branch
            parts.push(isRepositoryMismatch(take)
                ? '当前工程是另存副本；请先重新打开录音来源的原工程并切回冻结分支。提交只使用冻结基线，不写入当前副本或自动重基线（' + detail + '）'
                : '录音不会自动重基线；显式提交/重试仍使用冻结基线（' + detail + '）')
        }
        return parts.join(' · ')
    }
    function requestDiscard(takeId) {
        discardRequestId = takeId
        discardDialog.open()
    }
    function armSelectedTrack() {
        const current = trackById(track?.id || '')
        if (!current || String(studio.selectedTrackId || '') !== current.id ||
            current.pre_fader_freeze || !selectedInstrument || activeTake) return
        studio.armMidiTake(current.id)
    }
    function performKeyboardNote(pitch, velocity, pressed) {
        if (!keyboardApiAvailable || !canPlayKeyboard || keyboardTargetFrozen) return
        if (selectedArmed || (activeTake && studio.armedMidiTrackId === activeTake.track_id))
            studio.keyboardMidiNote(pitch, velocity, pressed)
        else studio.auditionMidiNote(keyboardTargetTrackId, pitch, velocity, pressed)
    }
    onVisibleChanged: if (!visible) {
        if (keyboard) keyboard.resetCapture()
        if (discardDialog) discardDialog.close()
        discardRequestId = ''
    }
    onProjectContextKeyChanged: {
        keyboardOctaveOffset = 0
        if (keyboard) keyboard.resetCapture()
        if (discardDialog) discardDialog.close()
        discardRequestId = ''
    }
    onTrackChanged: if (keyboard) keyboard.releaseAll()
    onSelectedArmedChanged: if (keyboard) keyboard.releaseAll()
    onKeyboardTargetTrackIdChanged: {
        keyboardOctaveOffset = 0
        if (keyboard) keyboard.releaseAll()
    }
    onDrumTargetChanged: {
        keyboardOctaveOffset = 0
        if (keyboard) keyboard.releaseAll()
    }
    onSelectedSourceFrozenChanged: {
        if (keyboardTargetFrozen && keyboard) keyboard.resetCapture()
        enforceFrozenMidiInput()
    }
    onKeyboardTargetFrozenChanged: if (keyboard) keyboard.resetCapture()
    onArmedSourceFrozenChanged: enforceFrozenMidiInput()
    Connections {
        target: root.studio
        function onSelectionChanged() { if (keyboard) keyboard.releaseAll() }
        function onMidiStateChanged() {
            root.enforceFrozenMidiInput()
            if (!root.canPlayKeyboard && keyboard) keyboard.resetCapture()
        }
        function onCapabilitiesChanged() { if (!root.canPlayKeyboard && keyboard) keyboard.resetCapture() }
        function onProjectChanged() {
            root.enforceFrozenMidiInput()
            if (!root.keyboardTargetInstrument && keyboard) keyboard.resetCapture()
        }
    }

    Component.onCompleted: {
        studio.refreshAudioOutputDevices()
        studio.refreshMidiInputDevices()
        enforceFrozenMidiInput()
    }

    Flickable {
        id: scroll
        anchors.fill: parent
        clip: true
        boundsBehavior: Flickable.StopAtBounds
        contentWidth: width
        contentHeight: content.implicitHeight + Math.round(18 * root.densityScale)
        ScrollBar.vertical: ScrollBar { policy: scroll.contentHeight > scroll.height ? ScrollBar.AsNeeded : ScrollBar.AlwaysOff }

        Column {
            id: content
            x: Math.round(10 * root.densityScale)
            y: Math.round(7 * root.densityScale)
            width: scroll.width - x * 2
            spacing: Math.round(6 * root.densityScale)

            Row {
                width: parent.width
                height: Math.round(31 * root.densityScale)
                spacing: 9
                Glyph { icon: 'keys'; width: 20; height: 20; anchors.verticalCenter: parent.verticalCenter; tint: root.accent }
                Column {
                    anchors.verticalCenter: parent.verticalCenter
                    width: Math.max(100, parent.width - captureToggle.width - 48)
                    spacing: 0
                    Ink { text: '演奏 · MIDI 录入'; font.pixelSize: 15; font.weight: Font.DemiBold; height: 18 }
                    Ink {
                        width: parent.width; height: 14
                        text: root.activeTake?.status === 'starting' ? '等待实时传输 · ' + root.trackName(root.activeTake.track_id)
                            : root.activeTake?.status === 'stopping' ? '正在收尾 · ' + root.trackName(root.activeTake.track_id)
                            : root.activeTake ? '录制中：' + root.trackName(root.activeTake.track_id) + ' · ' + root.takeContentSummary(root.activeTake)
                            : root.selectedInstrument ? root.track.name : '尚未选择乐器轨道'
                        color: root.activeTake?.status === 'recording' ? S.red : root.activeTake ? S.amber : S.sub; font.pixelSize: 11
                    }
                }
                Pad {
                    id: captureToggle
                    objectName: 'performance.keyboard.capture'
                    takeFocusOnPress: false
                    anchors.verticalCenter: parent.verticalCenter
                    label: keyboard.captureEnabled ? '键盘输入已启用' : '电脑键盘输入'
                    icon: 'keys'; checked: keyboard.keyboardActive; accent: root.accent
                    enabled: root.canPlayKeyboard && root.keyboardApiAvailable
                    hint: '启用后使用 Z S X D C V G B H N J M / Q 2 W 3 E R 5 T 6 Y 7 U 演奏；Esc 退出'
                    onClicked: keyboard.captureEnabled = !keyboard.captureEnabled
                }
            }

            Rectangle {
                width: parent.width
                height: root.connectionText ? Math.round(29 * root.densityScale) : 0
                visible: !!root.connectionText
                radius: 4
                color: '#30271e'
                border.width: 1; border.color: '#745631'
                Row {
                    anchors.fill: parent; anchors.leftMargin: 8; anchors.rightMargin: 8; spacing: 7
                    Glyph { icon: 'diamond'; width: 15; anchors.verticalCenter: parent.verticalCenter; tint: S.amber }
                    Ink {
                        width: parent.width - 23; height: parent.height
                        text: root.connectionText
                        color: '#e7c99d'; font.pixelSize: 11
                        verticalAlignment: Text.AlignVCenter; elide: Text.ElideRight
                        ToolTip.visible: hover.hovered && truncated
                        ToolTip.text: root.connectionText
                        HoverHandler { id: hover }
                    }
                }
            }
            Rectangle {
                objectName: 'performance.frozenSourceNotice'
                width: parent.width
                height: root.sourceFreezeNotice ? Math.round(29 * root.densityScale) : 0
                visible: !!root.sourceFreezeNotice
                radius: 4
                color: '#30271e'
                border.width: 1; border.color: '#745631'
                Ink {
                    anchors.fill: parent; anchors.leftMargin: 8; anchors.rightMargin: 8
                    text: root.sourceFreezeNotice
                    color: '#e7c99d'; font.pixelSize: 11
                    verticalAlignment: Text.AlignVCenter; elide: Text.ElideRight
                }
            }
            LatencyControl {
                objectPrefix: 'performance.latency'
                studio: root.studio
                densityScale: root.densityScale
                width: parent.width
            }

            Rectangle {
                width: parent.width
                height: Math.round(91 * root.densityScale)
                color: S.panel; radius: 5; border.width: 1; border.color: S.line
                Row {
                    anchors.fill: parent
                    anchors.margins: Math.round(8 * root.densityScale)
                    spacing: Math.round(12 * root.densityScale)
                    Column {
                        width: (parent.width - parent.spacing * 2 - 1) * 0.50
                        spacing: 3
                        Row {
                            width: parent.width; height: 17; spacing: 6
                            Ink { text: '音频输出'; color: S.ink; font.pixelSize: 12; font.weight: Font.DemiBold }
                            Ink {
                                text: root.audioReady ? '已连接' : '未连接'
                                color: root.audioReady ? S.mint : S.red; font.pixelSize: 11
                            }
                        }
                        Row {
                            width: parent.width; height: Math.round(29 * root.densityScale); spacing: 5
                            ComboBox {
                                id: audioSelector
                                objectName: 'performance.audio.output'
                                width: parent.width - audioRefresh.width - parent.spacing
                                height: parent.height
                                leftPadding: 9; rightPadding: 24
                                model: root.audioChoices
                                textRole: 'label'
                                currentIndex: root.audioChoiceIndex
                                enabled: !root.activeTake
                                onActivated: index => {
                                    const item = root.audioChoices[index]
                                    if (item?.selectable) root.studio.selectAudioOutputDevice(item.id)
                                }
                                contentItem: Ink {
                                    text: audioSelector.displayText
                                    color: audioSelector.enabled ? S.ink : S.dim
                                    font.pixelSize: 12; verticalAlignment: Text.AlignVCenter
                                }
                                indicator: Glyph {
                                    icon: 'down'; width: 12; height: 12
                                    x: audioSelector.width - width - 7
                                    anchors.verticalCenter: parent.verticalCenter
                                    tint: S.sub
                                }
                                background: Rectangle {
                                    color: S.recess; radius: 4
                                    border.width: audioSelector.activeFocus ? 1 : 0
                                    border.color: root.accent
                                }
                                delegate: ItemDelegate {
                                    id: audioChoice
                                    required property var modelData
                                    required property int index
                                    width: audioSelector.width; height: 29
                                    text: audioChoice.modelData.label
                                    enabled: audioChoice.modelData.selectable
                                    highlighted: audioSelector.highlightedIndex === index
                                    contentItem: Ink {
                                        text: audioChoice.modelData.label; color: parent.enabled ? S.ink : S.dim
                                        font.pixelSize: 12; verticalAlignment: Text.AlignVCenter
                                    }
                                    background: Rectangle { color: audioSelector.highlightedIndex === audioChoice.index ? S.hover : S.panel }
                                }
                            }
                            Pad {
                                id: audioRefresh
                                objectName: 'performance.audio.refresh'
                                width: Math.round(61 * root.densityScale); height: parent.height
                                label: '刷新'; pixels: 11
                                hint: '重新枚举 PipeWire 音频输出设备'
                                onClicked: root.studio.refreshAudioOutputDevices()
                            }
                        }
                    }
                    Rectangle { width: 1; height: parent.height; color: S.line }
                    Column {
                        width: (parent.width - parent.spacing * 2 - 1) * 0.50
                        spacing: 3
                        Row {
                            width: parent.width; height: 17; spacing: 6
                            Ink { text: 'MIDI 输入'; color: S.ink; font.pixelSize: 12; font.weight: Font.DemiBold }
                            Ink {
                                text: root.studio.midiInputError ? '连接异常'
                                    : root.midiInputReady ? (root.studio.midiInputDeviceName || '系统默认 · 已连接')
                                    : root.studio.midiInputDeviceId ? (root.studio.midiInputDeviceName || '已选择 · 待连接') : '系统默认 · 待连接'
                                width: Math.max(0, parent.width - x - 8)
                                color: root.studio.midiInputError ? S.red : root.midiInputReady ? S.mint : S.dim; font.pixelSize: 11
                                elide: Text.ElideRight
                            }
                        }
                        Row {
                            width: parent.width; height: Math.round(29 * root.densityScale); spacing: 5
                            ComboBox {
                                id: midiSelector
                                objectName: 'performance.midi.input'
                                width: parent.width - midiRefresh.width - parent.spacing
                                height: parent.height
                                leftPadding: 9; rightPadding: 24
                                model: root.midiChoices
                                textRole: 'label'
                                currentIndex: root.midiChoiceIndex
                                enabled: !root.activeTake
                                onActivated: index => {
                                    const item = root.midiChoices[index]
                                    if (item?.selectable) root.studio.selectMidiInputDevice(item.id, item.source_slot)
                                }
                                contentItem: Ink {
                                    text: midiSelector.displayText
                                    color: midiSelector.enabled ? S.ink : S.dim
                                    font.pixelSize: 12; verticalAlignment: Text.AlignVCenter
                                }
                                indicator: Glyph {
                                    icon: 'down'; width: 12; height: 12
                                    x: midiSelector.width - width - 7
                                    anchors.verticalCenter: parent.verticalCenter
                                    tint: S.sub
                                }
                                background: Rectangle {
                                    color: S.recess; radius: 4
                                    border.width: midiSelector.activeFocus ? 1 : 0
                                    border.color: root.accent
                                }
                                delegate: ItemDelegate {
                                    id: midiChoice
                                    required property var modelData
                                    required property int index
                                    width: midiSelector.width; height: 29
                                    text: midiChoice.modelData.label
                                    enabled: midiChoice.modelData.selectable
                                    highlighted: midiSelector.highlightedIndex === index
                                    contentItem: Ink {
                                        text: midiChoice.modelData.label; color: parent.enabled ? S.ink : S.dim
                                        font.pixelSize: 12; verticalAlignment: Text.AlignVCenter
                                    }
                                    background: Rectangle { color: midiSelector.highlightedIndex === midiChoice.index ? S.hover : S.panel }
                                }
                            }
                            Pad {
                                id: midiRefresh
                                objectName: 'performance.midi.refresh'
                                width: Math.round(61 * root.densityScale); height: parent.height
                                label: '刷新'; pixels: 11
                                hint: '重新枚举 PipeWire MIDI 输入源'
                                onClicked: root.studio.refreshMidiInputDevices()
                            }
                        }
                    }
                }
                Row {
                    anchors.left: parent.left; anchors.leftMargin: Math.round(8 * root.densityScale)
                    width: parent.width - Math.round(16 * root.densityScale)
                    anchors.bottom: parent.bottom; anchors.bottomMargin: Math.round(5 * root.densityScale)
                    height: Math.round(27 * root.densityScale); spacing: 5
                    Ink {
                        width: Math.max(80, parent.width * 0.34); height: parent.height
                        text: root.selectedArmed ? 'MIDI 目标 · ' + root.midiTargetLabel
                            : root.studio.armedMidiTrackId ? '当前 MIDI 目标 · ' + root.midiTargetLabel
                            : root.selectedInstrument ? '未布置 · ' + root.midiTargetLabel : '未布置 · 请选择乐器轨道'
                        color: root.selectedArmed ? root.accent : root.studio.armedMidiTrackId ? S.amber : S.dim; font.pixelSize: 11
                        verticalAlignment: Text.AlignVCenter; elide: Text.ElideRight
                    }
                    Pad {
                        objectName: 'performance.arm'
                        height: parent.height
                        label: root.selectedSourceFrozen ? '已冻结' : root.selectedArmed ? '已布置' : '布置所选乐器'
                        icon: root.selectedSourceFrozen ? 'diamond' : root.selectedArmed ? 'check' : 'keys'
                        checked: root.selectedArmed && !root.selectedSourceFrozen
                        accent: root.accent; pixels: 11
                        enabled: root.audioReady && root.selectedInstrument && !root.selectedSourceFrozen && !root.activeTake
                        hint: root.selectedSourceFrozen ? '冻结来源不接受 MIDI 输入；请在混音器解冻后再布置'
                            : '将 MIDI 输入目标设为当前选中的乐器轨道'
                        onClicked: root.armSelectedTrack()
                    }
                    Pad {
                        objectName: 'performance.monitor'
                        height: parent.height
                        label: root.midiMonitoring ? '监听已开' : '监听'
                        icon: 'scope'; checked: root.midiMonitoring; pixels: 11
                        enabled: root.audioReady && !root.activeTake &&
                            (root.midiMonitoring || (root.selectedArmed && !root.selectedSourceFrozen))
                        hint: root.armedSourceFrozen
                            ? '已布置目标已冻结，监听会关闭；解冻后可重新监听'
                            : '监听已布置轨道上的外部实时 MIDI 输入；电脑键盘试听独立控制'
                        onClicked: root.studio.setMidiMonitorEnabled(!root.midiMonitoring)
                    }
                    Pad {
                        objectName: 'performance.metronome'
                        height: parent.height
                        label: root.studio.metronomeEnabled ? '节拍器已开' : '节拍器'
                        icon: 'metronome'; checked: !!root.studio.metronomeEnabled; pixels: 11
                        enabled: root.audioReady
                        hint: '切换实时监听用节拍器'
                        onClicked: root.studio.setMetronomeEnabled(!root.studio.metronomeEnabled)
                    }
                }
            }

            Rectangle {
                width: parent.width
                height: Math.round(136 * root.densityScale)
                color: S.panel; radius: 5; border.width: 1; border.color: S.line
                Column {
                    anchors.fill: parent
                    anchors.margins: Math.round(7 * root.densityScale)
                    spacing: Math.round(4 * root.densityScale)
                    Row {
                        width: parent.width; height: Math.round(26 * root.densityScale); spacing: 4
                        Ink { text: '电脑键盘'; font.pixelSize: 12; font.weight: Font.DemiBold; anchors.verticalCenter: parent.verticalCenter }
                        Pad {
                            objectName: 'performance.keyboard.octave.down'
                            width: Math.round(26 * root.densityScale); height: Math.round(22 * root.densityScale)
                            icon: 'minus'; pixels: 12; accent: root.accent
                            enabled: root.keyboardTargetInstrument && !root.keyboardTargetFrozen && root.keyboardBaseNote >= 12
                            hint: '键盘音域下移一个八度'
                            onClicked: root.keyboardOctaveOffset -= 1
                        }
                        Ink {
                            objectName: 'performance.keyboard.range'
                            text: root.keyboardRangeLabel; width: 68; height: parent.height
                            color: root.accent; font.pixelSize: 11; numeric: true
                            horizontalAlignment: Text.AlignHCenter
                        }
                        Pad {
                            objectName: 'performance.keyboard.octave.up'
                            width: Math.round(26 * root.densityScale); height: Math.round(22 * root.densityScale)
                            icon: 'plus'; pixels: 12; accent: root.accent
                            enabled: root.keyboardTargetInstrument && !root.keyboardTargetFrozen && root.keyboardBaseNote + 35 <= 127
                            hint: '键盘音域上移一个八度'
                            onClicked: root.keyboardOctaveOffset += 1
                        }
                        Ink {
                            text: root.keyboardTargetFrozen ? '音源已冻结；请在混音器解冻后输入'
                                : root.canPlayKeyboard && root.keyboardApiAvailable
                                    ? '鼠标按住或开启电脑键盘演奏 · 可随同 Take 录入'
                                    : '等待音频与可演奏的乐器轨道'
                            width: parent.width - x - 4; height: parent.height
                            color: S.sub; font.pixelSize: 11; elide: Text.ElideRight
                            verticalAlignment: Text.AlignVCenter
                        }
                    }
                    PerformanceKeyboard {
                        id: keyboard
                        objectName: 'performance.keyboard'
                        width: parent.width
                        height: Math.round(72 * root.densityScale)
                        baseNote: root.keyboardBaseNote
                        densityScale: root.densityScale
                        notesEnabled: root.canPlayKeyboard && root.keyboardApiAvailable
                        onNoteOn: (pitch, velocity) => root.performKeyboardNote(pitch, velocity, true)
                        onNoteOff: pitch => root.performKeyboardNote(pitch, 0, false)
                        onReleaseRequested: if (typeof root.studio.releaseKeyboardMidiNotes === 'function') root.studio.releaseKeyboardMidiNotes()
                    }
                    Ink {
                        objectName: 'performance.keyboard.map'
                        width: parent.width; height: 15
                        text: root.keyboardRangeLabel + ' · Z S X D C V G B H N J M　·　Q 2 W 3 E R 5 T 6 Y 7 U　·　Esc 释放'
                        color: S.dim; font.pixelSize: 10; numeric: true; elide: Text.ElideRight
                    }
                }
            }

            Row {
                width: parent.width; height: Math.round(19 * root.densityScale); spacing: 7
                Glyph { icon: 'record'; width: 14; height: 14; anchors.verticalCenter: parent.verticalCenter; tint: root.activeTake?.status === 'recording' ? S.red : root.activeTake ? S.amber : S.dim }
                Ink {
                    text: root.activeTake?.status === 'starting' ? '正在启动 MIDI Take'
                        : root.activeTake?.status === 'stopping' ? '正在完成 MIDI Take' : root.activeTake ? '正在录制 MIDI Take' : '保留的 Take'
                    font.pixelSize: 12; font.weight: Font.DemiBold
                }
                Ink {
                    text: root.activeTake?.status === 'starting' ? '等待实时传输就绪；确认后才进入录制状态'
                        : root.activeTake?.status === 'stopping' ? (root.takeContentSummary(root.activeTake) + ' · 正在排空结束边界')
                        : root.activeTake ? root.takeContentSummary(root.activeTake) + ' · 停止请使用顶部 Record 按钮'
                        : root.retainedTakes.length ? root.retainedTakes.length + ' 条待处理录音' : '停止录音后会在此保留，可提交、重试或丢弃'
                    color: root.activeTake?.status === 'recording' ? S.red : root.activeTake ? S.amber : S.sub; font.pixelSize: 11
                    width: Math.max(0, parent.width - x - 6); elide: Text.ElideRight
                }
            }
            Rectangle {
                visible: !!root.activeTake
                width: parent.width; height: visible ? Math.round(46 * root.densityScale) : 0
                color: '#2a2022'; radius: 4; border.width: 1; border.color: '#704044'
                Row {
                    anchors.fill: parent; anchors.margins: 8; spacing: 8
                    Glyph { icon: 'record'; width: 16; height: 16; anchors.verticalCenter: parent.verticalCenter; tint: root.activeTake?.status === 'recording' ? S.red : S.amber }
                    Column {
                        width: parent.width - 30; height: parent.height
                        Ink {
                            text: root.activeTake?.status === 'starting' ? '等待实时传输，准备启动 Take…'
                                : root.activeTake?.status === 'stopping' ? '正在收尾并保留 Take…' : '录制中 · ' + root.trackName(root.activeTake?.track_id)
                            color: S.ink; font.pixelSize: 12; font.weight: Font.DemiBold; height: 17
                        }
                        Ink {
                            text: root.activeTake ? '已接收 ' + root.takeContentSummary(root.activeTake) + ' · 基线 ' +
                                  (root.activeTake.base_revision || '—') +
                                  (root.takeReason(root.activeTake) ? ' · ' + root.takeReason(root.activeTake) : '') : ''
                            color: root.activeTake && root.hasConflict(root.activeTake) ? S.red
                                 : root.activeTake && root.hasOverflow(root.activeTake) ? S.amber : S.sub
                            font.pixelSize: 10; height: 14; elide: Text.ElideRight
                            ToolTip.visible: activeInfo.hovered && truncated && !!root.activeTake
                            ToolTip.text: root.activeTake ? root.takeReason(root.activeTake) || text : text
                            HoverHandler { id: activeInfo }
                        }
                    }
                }
            }
            Repeater {
                model: root.retainedTakes
                delegate: Rectangle {
                    id: takeRow
                    required property var modelData
                    width: content.width
                    height: Math.round(76 * root.densityScale)
                    radius: 4
                    color: root.hasConflict(takeRow.modelData) || root.hasOverflow(takeRow.modelData) ? '#2b2422' : S.panel
                    border.width: 1
                    border.color: root.hasConflict(takeRow.modelData) ? S.red : root.hasOverflow(takeRow.modelData) ? S.amber : S.line
                    Column {
                        anchors.fill: parent; anchors.margins: Math.round(7 * root.densityScale)
                        spacing: Math.round(3 * root.densityScale)
                        Row {
                            width: parent.width; height: 19; spacing: 7
                            Glyph { icon: root.hasConflict(takeRow.modelData) ? 'diamond' : 'record'; width: 14; height: 14; anchors.verticalCenter: parent.verticalCenter; tint: root.hasConflict(takeRow.modelData) ? S.red : S.amber }
                            Ink {
                                text: 'Take ' + takeRow.modelData.id + ' · ' + root.trackName(takeRow.modelData.track_id) + ' · ' + root.takeContentSummary(takeRow.modelData)
                                color: S.ink; font.pixelSize: 12; font.weight: Font.DemiBold
                                width: Math.max(100, parent.width - actions.width - x - 8); elide: Text.ElideRight
                            }
                            Row {
                                id: actions
                                height: parent.height; spacing: 4
                                visible: takeRow.modelData.status !== 'committing'
                                Pad {
                                    objectName: 'performance.take.accept.' + takeRow.modelData.id
                                    height: parent.height; pixels: 10
                                    label: takeRow.modelData.partial ? '提交部分'
                                        : takeRow.modelData.status === 'stale' ? '回原工程提交' : '提交'
                                    checked: true; solid: true
                                    visible: !takeRow.modelData.submission_attempted &&
                                             ['ready', 'incomplete', 'stale'].includes(takeRow.modelData.status) &&
                                             root.hasTakeContent(takeRow.modelData)
                                    enabled: !root.trackFrozen(takeRow.modelData.track_id)
                                    hint: root.trackFrozen(takeRow.modelData.track_id)
                                        ? '来源轨道已冻结；请在混音器解冻后再提交此 Take'
                                        : root.acceptHint(takeRow.modelData)
                                    onClicked: if (!root.trackFrozen(takeRow.modelData.track_id))
                                        root.studio.acceptTake(takeRow.modelData.id)
                                }
                                Pad {
                                    objectName: 'performance.take.retry.' + takeRow.modelData.id
                                    height: parent.height; pixels: 10
                                    label: '重试原提交'
                                    visible: !!takeRow.modelData.submission_attempted
                                    enabled: takeRow.modelData.status !== 'committing' &&
                                        !root.trackFrozen(takeRow.modelData.track_id)
                                    hint: root.trackFrozen(takeRow.modelData.track_id)
                                        ? '来源轨道已冻结；请在混音器解冻后再重试此 Take'
                                        : '在冻结的录音基线上显式重试，不自动重基线'
                                    onClicked: if (!root.trackFrozen(takeRow.modelData.track_id))
                                        root.studio.retryTake(takeRow.modelData.id)
                                }
                                Pad {
                                    objectName: 'performance.take.discard.' + takeRow.modelData.id
                                    height: parent.height; pixels: 10
                                    label: '丢弃'
                                    enabled: takeRow.modelData.status !== 'committing'
                                    hint: '永久移除此保留的录音计划'
                                    onClicked: root.requestDiscard(takeRow.modelData.id)
                                }
                            }
                        }
                        Ink {
                            width: parent.width; height: 15
                            text: root.takeStatusLabel(takeRow.modelData) + (takeRow.modelData.base_revision ? ' · 基线 ' + takeRow.modelData.base_revision : '')
                            color: root.hasConflict(takeRow.modelData) ? S.red : root.hasOverflow(takeRow.modelData) ? S.amber : S.sub
                            font.pixelSize: 10; elide: Text.ElideRight
                        }
                        Ink {
                            visible: !!root.takeReason(takeRow.modelData)
                            width: parent.width; height: visible ? 15 : 0
                            text: root.takeReason(takeRow.modelData)
                            color: root.hasConflict(takeRow.modelData) ? '#e9b2ac' : '#dfc392'
                            font.pixelSize: 10; elide: Text.ElideRight
                            ToolTip.visible: reasonHover.hovered && truncated
                            ToolTip.text: root.takeReason(takeRow.modelData)
                            HoverHandler { id: reasonHover }
                        }
                    }
                }
            }
            Ink {
                visible: !root.activeTake && !root.retainedTakes.length
                width: parent.width; height: Math.round(28 * root.densityScale)
                text: '尚无 MIDI Take。顶部 Record 可开始录入；电脑键盘可直接试听，外部 MIDI 输入需开启监听。'
                color: S.dim; font.pixelSize: 11; horizontalAlignment: Text.AlignHCenter
            }
        }
    }

    DockPopup {
        id: discardDialog
        anchors.centerIn: root
        width: Math.min(420, root.width - 32); height: 142
        modal: true; focus: true; padding: 16
        background: Rectangle { color: S.panel; radius: 6; border.color: S.line }
        Column {
            anchors.fill: parent; spacing: 8
            Ink { width: parent.width; height: 42; text: '丢弃保留的 MIDI Take？此操作会删除录音计划，且无法撤销。'; wrapMode: Text.WordWrap; font.pixelSize: 14 }
            Row {
                anchors.right: parent.right; spacing: 7
                Pad { label: '保留'; onClicked: discardDialog.close() }
                Pad {
                    label: '确认丢弃'; accent: S.red; checked: true; solid: true
                    onClicked: {
                        discardDialog.close()
                        if (root.discardRequestId) root.studio.discardTake(root.discardRequestId)
                        root.discardRequestId = ''
                    }
                }
            }
        }
    }
}
