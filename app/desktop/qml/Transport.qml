pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import "Style.js" as S

Rectangle {
    id: root
    color: S.panel
    required property var studio
    required property var shortcutsModel
    required property bool monitoring
    required property bool unsupportedAlgorithm
    property bool readOnlyRecovery: false
    readonly property bool recoveryGraphReady: {
        if (!readOnlyRecovery) return true
        const graph = studio.liveGraphStatus || ({})
        const dependencies = studio.externalRecoveryStatus?.devices || []
        const frozenEligible = dependencies.every(device =>
            (device.track_ids || []).every(trackId =>
                (device.current_frozen_track_ids || []).includes(trackId)))
        return frozenEligible && !graph.compiling && !graph.error && !graph.rendering_original_sources &&
            String(graph.active_project_id || '') === String(studio.project?.id || '') &&
            String(graph.active_branch || '') === String(studio.branchName || '') &&
            String(graph.active_revision || '') === String(studio.revisionId || '')
    }
    readonly property bool canTogglePlay: available && !monitoring &&
        (studio.playing || (!unsupportedAlgorithm && recoveryGraphReady))
    function keyText(id) {
        const keys = shortcutsModel.sequenceFor(id)
        return keys ? shortcutsModel.formatSequence(keys) : ''
    }
    property bool compact: width < 1280
    readonly property bool narrow: width < 1010
    readonly property bool recording: (studio.midiTakes || []).some(t => ['starting','recording','stopping'].includes(t.status))
    readonly property bool audio: !!studio.capabilities?.audio
    readonly property var armed: S.byId(studio.project.tracks,studio.armedMidiTrackId)
    readonly property real bpm: Number(studio.project.tempo_map?.[0]?.bpm || 0)
    readonly property var playheadTime: available && studio.musicTime
        ? studio.musicTime.positionAt(studio.playheadQuarterNotes) : ({valid:false})
    readonly property real activeBpm: playheadTime.valid ? Number(playheadTime.bpm) : 0
    readonly property string playheadText: {
        if (!playheadTime.valid) return '—'
        const bar = String(playheadTime.bar).padStart(3, '0')
        const beat = String(playheadTime.beat)
        const subdivision = String(Math.max(0, Math.min(959, Math.floor(Number(playheadTime.fraction) * 960 + 0.5)))).padStart(3, '0')
        return bar + '.' + beat + '.' + subdivision
    }
    readonly property real barPosition: {
        if (!playheadTime.valid || !(playheadTime.barEnd > playheadTime.barStart)) return 1
        return Number(playheadTime.bar) +
            (Number(studio.playheadQuarterNotes) - Number(playheadTime.barStart)) /
            (Number(playheadTime.barEnd) - Number(playheadTime.barStart))
    }
    readonly property string activeSignature: playheadTime.valid
        ? Number(playheadTime.numerator) + '/' + Number(playheadTime.denominator) : '—'
    property string tempoFeedback: ''
    property string positionFeedback: ''
    property var bpmEditContext: null
    property var positionEditContext: null
    readonly property bool available: !!studio.project.id && !studio.loading
    signal fileAction(string action)
    function editContextSnapshot() {
        return {
            projectId: String(studio.project.id || ''),
            branch: String(studio.branchName || ''),
            revision: String(studio.revisionId || ''),
            epoch: String(studio.projectEpoch)
        }
    }
    function editContextCurrent(snapshot) {
        return !!snapshot && snapshot.projectId === String(studio.project.id || '') &&
            snapshot.branch === String(studio.branchName || '') &&
            snapshot.revision === String(studio.revisionId || '') &&
            snapshot.epoch === String(studio.projectEpoch)
    }
    function record() {
        if (!available) return
        if (recording) { studio.stopMidiTake(); return }
        fileAction('performance')
        if (audio && armed) studio.beginMidiTake()
    }
    function editGlobalTempo(text) {
        if (recording || monitoring || !available) return
        if (!editContextCurrent(bpmEditContext)) {
            tempoFeedback = '工程版本、分支或项目已变化；已取消过期的速度输入。'
            return
        }
        const value = Number(text)
        if (!Number.isFinite(value) || value < 10 || value > 1000) {
            tempoFeedback = '速度必须为 10–1000 BPM。'
            return
        }
        tempoFeedback = ''
        // The explicit global first point is updated transactionally; other map nodes survive.
        studio.dispatchBatch([{op: 'tempo.set', bpm: value}], '设置全局首点速度',
            bpmEditContext.revision, bpmEditContext.branch)
    }
    function seekBar(text) {
        if (recording || monitoring || !available || !studio.musicTime) return
        if (!editContextCurrent(positionEditContext)) {
            positionFeedback = '工程版本、分支或项目已变化；已取消过期的小节定位。'
            return
        }
        const bar = Number(text)
        if (!Number.isFinite(bar) || bar < 1) {
            positionFeedback = '小节位置必须是大于或等于 1 的数字。'
            return
        }
        const qn = Number(studio.musicTime.quarterNotesAtBar(bar))
        if (!Number.isFinite(qn) || qn < 0) {
            positionFeedback = '该小节超出工程时间范围，未定位。'
            return
        }
        positionFeedback = ''
        studio.seek(qn)
    }
    function togglePlay() {
        if (!canTogglePlay) return
        if (studio.playing) studio.pause()
        else studio.play()
    }
    function loop() {
        const start = studio.loopStartQuarterNotes
        const end = studio.loopEndQuarterNotes
        studio.setLoop(!studio.loopEnabled, start, end > start ? end : start + 4)
    }
    Row {
        id: logo
        x: 14; spacing: 8; anchors.verticalCenter: parent.verticalCenter
        Glyph { icon: 'logo'; tint: S.amber; width: 27; anchors.verticalCenter: parent.verticalCenter }
        Ink {
            visible: !root.compact
            font.family: 'Noto Sans'; font.weight: Font.Bold; font.pixelSize: 18
            font.letterSpacing: 1.3; text: 'DIVISI'; anchors.verticalCenter: parent.verticalCenter
        }
        Pad {
            id: menu
            objectName: 'project.menu'
            icon: 'menu'; hint: '工程菜单'; checked: fileMenu.visible
            flat: true; onClicked: fileMenu.open()
        }
    }
    DockPopup {
        id: fileMenu
        x: logo.x + menu.x; y: logo.y + logo.height + 6
        width: 238; height: fileOptions.height + 12; padding: 6; margins: 6
        background: Rectangle { color: S.panel; border.color: S.line; radius: 5 }
        Column {
            id: fileOptions
            spacing: 2
            Repeater {
                model: [['new','新建工程'],['open','打开工程…'],['save','保存'],['saveAs','工程另存为…'],
                        ['audio','导入音频…'],['reference','导入参考曲…'],['kit','安装鼓组…'],
                        ['repair','修复工程素材…'],['delivery','导出与交付'],['shortcuts','快捷键设置…'],['demo','打开示例工程']]
                delegate: Pad {
                    required property var modelData
                    objectName: 'project.' + modelData[0]
                    width: fileMenu.availableWidth; height: 32; alignLeft: true; flat: true
                    enabled: (!root.recording || !['new','open','saveAs','demo'].includes(modelData[0])) &&
                        (!root.readOnlyRecovery || ['open','saveAs','delivery'].includes(modelData[0]))
                    label: modelData[1]; tint: S.ink
                    onClicked: { fileMenu.close(); root.fileAction(modelData[0]) }
                    Ink {
                        anchors.right: parent.right; anchors.rightMargin: 8; height: parent.height
                        width: 108; horizontalAlignment: Text.AlignRight
                        text: root.keyText(parent.modelData[0] === 'delivery' ? 'dock.delivery' : parent.objectName)
                        font.pixelSize: 11; color: S.dim
                    }
                }
            }
        }
    }
    Item {
        id: project
        x: logo.x + logo.width + 10
        width: tray.x - x - 12; height: 42; anchors.verticalCenter: parent.verticalCenter
        Entry {
            objectName: 'project.name'
            width: parent.width; height: 22; pixels: 14
            value: root.studio.projectName || 'Divisi'
            display: (root.studio.dirty ? '• ' : '') + value
            hint: '双击修改工程名称'
            onCommit: text => { if (text.trim()) root.studio.dispatchOperation('project.update',{fields:{name:text.trim()}}) }
        }
        Row {
            y: 23; height: 17; spacing: 5
            Glyph { width: 14; icon: 'branch'; tint: S.dim; anchors.verticalCenter: parent.verticalCenter }
            Ink {
                height: parent.height; width: project.width - 20; numeric: true; font.pixelSize: 11; color: S.sub
                text: (root.studio.branchName || '—') + '   ' + root.studio.revisionId.slice(0, 10)
            }
        }
        HoverHandler { id: hover }
        ToolTip.visible: hover.hovered; ToolTip.delay: 500
        ToolTip.text: root.studio.projectName + '\n' + root.studio.projectPath + '\n' + root.studio.revisionId
    }
    Row {
        id: tray
        anchors.centerIn: parent
        spacing: root.narrow ? 3 : 6
        enabled: root.available
        Pad {
            icon: root.studio.playing ? 'pause' : 'play'; glyphSize: 22
            width: root.narrow ? 31 : 45; height: 38; checked: root.studio.playing; solid: true; tint: S.amber
            enabled: root.canTogglePlay
            hint: '播放 / 暂停    ' + root.keyText(objectName); objectName: 'transport.play'
            onClicked: root.togglePlay()
        }
        Pad {
            icon: 'stop'; width: root.narrow ? 30 : 38; height: 38; tint: S.ink
            objectName: 'transport.stop'
            enabled: !root.monitoring
            hint: '停止    ' + root.keyText(objectName); onClicked: root.studio.stop()
        }
        Pad {
            icon: 'record'; width: root.narrow ? 29 : 38; height: 38
            objectName: 'transport.record'
            checked: root.recording; tint: S.red; solid: true; accent: S.red
            enabled: (!root.monitoring || root.recording) && (!root.readOnlyRecovery || root.recording)
            hint: (checked ? '结束录音' : root.audio && root.armed ? '录制 MIDI · ' + root.armed.name : '打开演奏面板，选择 MIDI 录音轨道') + '    ' + root.keyText(objectName)
            onClicked: root.record()
        }
        Pad {
            icon: 'loop'; checked: root.studio.loopEnabled; width: root.narrow ? 30 : 38; height: 38
            objectName: 'transport.loop'
            enabled: !root.monitoring
            hint: '循环    ' + root.keyText(objectName); onClicked: root.loop()
        }
        Pad {
            icon: 'metronome'; width: root.narrow ? 29 : 38; height: 38
            objectName: 'transport.metronome'
            enabled: !root.monitoring && !root.readOnlyRecovery
            checked: root.studio.metronomeEnabled
            hint: root.audio ? '节拍器' : '打开演奏面板查看音频设备'
            onClicked: { if (root.audio) root.studio.setMetronomeEnabled(!checked); else root.fileAction('performance') }
        }
        Rectangle {
            id: positionBox
            color: '#111519'; radius: 4; width: root.narrow ? 136 : root.compact ? 166 : 184; height: 38; border.color: S.edge
            Entry {
                x: 3; width: parent.width - 48; height: parent.height
                value: String(root.barPosition)
                objectName: 'transport.position'
                enabled: !root.monitoring && !root.recording && root.available
                onEditingChanged: if (editing) root.positionEditContext = root.editContextSnapshot()
                display: root.playheadText
                numeric: true; pixels: root.narrow ? 13 : root.compact ? 15 : 17; tint: S.amber
                hint: root.positionFeedback || '当前小节 · 拍 · 分拍；双击输入小节位置定位'
                onCommit: text => root.seekBar(text)
            }
            Column {
                x: parent.width - 45; width: 42; height: parent.height - 4; y: 2; spacing: 0
                Ink {
                    objectName: 'transport.activeBpm'
                    width: parent.width; height: 19; text: root.activeBpm ? root.activeBpm.toFixed(1) : '—'
                    color: S.mint; font.pixelSize: root.narrow ? 10 : 11; numeric: true
                    horizontalAlignment: Text.AlignHCenter; verticalAlignment: Text.AlignVCenter
                }
                Ink {
                    width: parent.width; height: 12; text: 'BPM'; color: S.dim; font.pixelSize: 8
                    horizontalAlignment: Text.AlignHCenter; verticalAlignment: Text.AlignVCenter
                }
            }
            ToolTip.visible: positionHover.hovered
            ToolTip.delay: 450
            ToolTip.text: root.playheadTime.valid
                ? '播放头：第 ' + root.playheadTime.bar + ' 小节 · 第 ' + root.playheadTime.beat +
                    ' 拍 · ' + Math.round(root.playheadTime.fraction * 960) + ' 分拍\n当前速度：' +
                    root.activeBpm.toFixed(2) + ' BPM · ' + root.activeSignature
                : '工程时间信息暂不可用'
            HoverHandler { id: positionHover }
        }
        Rectangle {
            color: S.recess; radius: 4; width: root.width < 820 ? 60 : root.narrow ? 86 : root.compact ? 96 : 115; height: 38
            Entry {
                x: 3; width: parent.width - (root.width < 820 ? 6 : 37); height: parent.height
                numeric: true; pixels: root.narrow ? 13 : 15; value: String(root.bpm); display: root.bpm ? root.bpm.toFixed(1) : '—'
                objectName: 'transport.bpm'
                enabled: !root.monitoring && !root.recording && root.available && !root.readOnlyRecovery
                onEditingChanged: if (editing) root.bpmEditContext = root.editContextSnapshot()
                hint: root.tempoFeedback || '双击设置全局首点速度（0 QN）；不会清除其他速度点'
                onCommit: text => root.editGlobalTempo(text)
            }
            Ink { visible: root.width >= 820; x: parent.width - 34; height: parent.height; text: 'BPM'; color: S.dim; font.pixelSize: 11 }
        }
        Pad {
            id: signatureButton
            objectName: 'transport.timeSignature'
            width: root.width < 820 ? 68 : root.narrow ? 70 : root.compact ? 74 : 78; height: 38
            label: root.activeSignature; pixels: root.narrow ? 11 : 13
            checked: tempoMapEditor.visible; accent: S.amber; tint: S.ink
            enabled: root.available && !root.readOnlyRecovery
            hint: root.playheadTime.valid
                ? '点击编辑速度 / 拍号图 · 播放头当前 ' + root.activeSignature
                : '编辑速度 / 拍号图'
            onClicked: if (tempoMapEditor.visible) tempoMapEditor.close(); else tempoMapEditor.open()
        }
    }
    TempoMapEditor {
        id: tempoMapEditor
        studio: root.studio
        recording: root.recording
        monitoring: root.monitoring
        anchorItem: signatureButton
        hostVisible: root.visible
    }
    Row {
        anchors.right: parent.right; anchors.rightMargin: 13; anchors.verticalCenter: parent.verticalCenter
        spacing: root.compact ? 5 : 9
        Item {
            visible: root.width >= 785
            width: root.narrow ? 54 : root.compact ? 84 : Math.min(180, Math.floor(root.width * 0.09)); height: 36
            Ink { text: root.narrow ? 'M' : 'MASTER'; font.pixelSize: 10; font.letterSpacing: 0.75; color: S.sub }
            Ink {
                anchors.right: parent.right; font.pixelSize: 10; numeric: true
                text: S.db(Math.max(root.studio.masterPeakLeft, root.studio.masterPeakRight)); color: S.mint
            }
            PeakMeter {
                y: 20; width: parent.width; height: 11; horizontal: true
                peaks: [root.studio.masterPeakLeft, root.studio.masterPeakRight]
            }
        }
        Rectangle { width: 1; height: 27; color: S.line; anchors.verticalCenter: parent.verticalCenter }
        Pad { objectName: 'edit.undo'; icon: 'undo'; hint: '撤销    ' + root.keyText(objectName); enabled: !root.readOnlyRecovery && root.studio.canUndo; flat: true; onClicked: root.studio.undo(); anchors.verticalCenter: parent.verticalCenter }
        Pad { objectName: 'edit.redo'; icon: 'redo'; hint: '重做    ' + root.keyText(objectName); enabled: !root.readOnlyRecovery && root.studio.canRedo; flat: true; onClicked: root.studio.redo(); anchors.verticalCenter: parent.verticalCenter }
        Pad { icon: 'save'; hint: '保存工程    ' + root.keyText('project.save'); flat: true; enabled: root.available && !root.readOnlyRecovery; onClicked: root.fileAction('save'); anchors.verticalCenter: parent.verticalCenter }
    }
}
