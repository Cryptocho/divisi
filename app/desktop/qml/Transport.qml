pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import "Style.js" as S

Rectangle {
    id: root
    required property var studio
    required property var shortcutsModel
    required property bool monitoring
    required property bool unsupportedAlgorithm
    readonly property bool canTogglePlay: available && !monitoring && (studio.playing || !unsupportedAlgorithm)
    function keyText(id) {
        const keys = shortcutsModel.sequenceFor(id)
        return keys ? shortcutsModel.formatSequence(keys) : ''
    }
    property bool compact: width < 1280
    readonly property bool narrow: width < 1010
    readonly property bool recording: (studio.midiTakes || []).some(t => ['starting','recording','stopping'].includes(t.status))
    readonly property bool audio: !!studio.capabilities?.audio
    readonly property var armed: S.byId(studio.project.tracks,studio.armedMidiTrackId)
    readonly property real bpm: studio.project.tempo_map?.[0]?.bpm || 0
    readonly property bool available: !!studio.project.id && !studio.loading
    signal fileAction(string action)
    function record() {
        if (!available) return
        if (recording) { studio.stopMidiTake(); return }
        fileAction('performance')
        if (audio && armed) studio.beginMidiTake()
    }
    color: S.panel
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
                    enabled: !root.recording || !['new','open','saveAs','demo'].includes(modelData[0])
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
            enabled: !root.monitoring || root.recording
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
            enabled: !root.monitoring
            checked: root.studio.metronomeEnabled
            hint: root.audio ? '节拍器' : '打开演奏面板查看音频设备'
            onClicked: { if (root.audio) root.studio.setMetronomeEnabled(!checked); else root.fileAction('performance') }
        }
        Rectangle {
            color: '#111519'; radius: 4; width: root.narrow ? 126 : root.compact ? 144 : 166; height: 38; border.color: S.edge
            Entry {
                anchors.fill: parent; value: String(root.studio.playheadQuarterNotes / 4 + 1)
                objectName: 'transport.position'
                enabled: !root.monitoring
                display: S.bars(root.studio.playheadQuarterNotes)
                numeric: true; pixels: root.narrow ? 14 : root.compact ? 16 : 18; tint: S.amber
                hint: '小节 · 拍 · 分拍    双击定位到小节'
                onCommit: text => root.studio.seek(Math.max(0, (Number(text) - 1) * 4))
            }
        }
        Rectangle {
            color: S.recess; radius: 4; width: root.width < 820 ? 60 : root.narrow ? 86 : root.compact ? 96 : 115; height: 38
            Entry {
                x: 3; width: parent.width - (root.width < 820 ? 6 : 37); height: parent.height
                numeric: true; pixels: root.narrow ? 13 : 15; value: String(root.bpm); display: root.bpm ? root.bpm.toFixed(1) : '—'
                objectName: 'transport.bpm'
                hint: '双击设置全曲速度'
                onCommit: text => root.studio.dispatchOperation('tempo.set', {bpm: Number(text)})
            }
            Ink { visible: root.width >= 820; x: parent.width - 34; height: parent.height; text: 'BPM'; color: S.dim; font.pixelSize: 11 }
        }
        Ink {
            visible: root.width >= 860
            height: 38; width: root.narrow ? 30 : 42; text: '4/4'; horizontalAlignment: Text.AlignHCenter; numeric: true
            font.pixelSize: 14; color: S.sub
        }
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
        Pad { objectName: 'edit.undo'; icon: 'undo'; hint: '撤销    ' + root.keyText(objectName); enabled: root.studio.canUndo; flat: true; onClicked: root.studio.undo(); anchors.verticalCenter: parent.verticalCenter }
        Pad { objectName: 'edit.redo'; icon: 'redo'; hint: '重做    ' + root.keyText(objectName); enabled: root.studio.canRedo; flat: true; onClicked: root.studio.redo(); anchors.verticalCenter: parent.verticalCenter }
        Pad { icon: 'save'; hint: '保存工程    ' + root.keyText('project.save'); flat: true; enabled: root.available; onClicked: root.fileAction('save'); anchors.verticalCenter: parent.verticalCenter }
    }
}
