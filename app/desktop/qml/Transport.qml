pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import "Style.js" as S

Rectangle {
    id: root
    required property var studio
    property bool compact: width < 1280
    readonly property bool narrow: width < 950
    readonly property real bpm: studio.project.tempo_map?.[0]?.bpm || 0
    readonly property bool available: !!studio.project.id && !studio.loading
    signal fileAction(string action)
    signal toggleStudio()
    color: S.panel
    function togglePlay() { if (studio.playing) studio.pause(); else studio.play() }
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
            icon: 'menu'; hint: '工程菜单'; checked: fileMenu.visible
            flat: true; onClicked: fileMenu.open()
        }
    }
    DockPopup {
        id: fileMenu
        x: logo.x + menu.x; y: logo.y + logo.height + 6
        width: 208; height: fileOptions.height + 12; padding: 6
        background: Rectangle { color: S.panel; border.color: S.line; radius: 5 }
        Column {
            id: fileOptions
            spacing: 2
            Repeater {
                model: [ ['new', '新建工程', 'Ctrl+N'], ['open', '打开工程…', 'Ctrl+O'], ['save', '保存', 'Ctrl+S'],
                         ['demo', '打开示例工程', ''] ]
                delegate: Pad {
                    required property var modelData
                    width: fileMenu.availableWidth; height: 32; alignLeft: true; flat: true
                    label: modelData[1]; tint: S.ink
                    onClicked: { fileMenu.close(); root.fileAction(modelData[0]) }
                    Ink {
                        anchors.right: parent.right; anchors.rightMargin: 8; height: parent.height
                        text: parent.modelData[2]; font.pixelSize: 11; color: S.dim
                    }
                }
            }
        }
    }
    Item {
        id: project
        x: logo.x + logo.width + 10
        width: tray.x - x - 12; height: 42; anchors.verticalCenter: parent.verticalCenter
        Ink {
            width: parent.width; height: 22; font.pixelSize: 14; font.weight: Font.DemiBold
            text: (root.studio.dirty ? '• ' : '') + (root.studio.projectName || 'Divisi')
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
            hint: '播放 / 暂停    Space'; objectName: 'transport.play'
            onClicked: root.togglePlay()
        }
        Pad {
            icon: 'stop'; width: root.narrow ? 30 : 38; height: 38; tint: S.ink
            objectName: 'transport.stop'
            hint: '停止    Shift+Space'; onClicked: root.studio.stop()
        }
        Pad {
            icon: 'loop'; checked: root.studio.loopEnabled; width: root.narrow ? 30 : 38; height: 38
            objectName: 'transport.loop'
            hint: '循环    L'; onClicked: root.loop()
        }
        Rectangle {
            color: '#111519'; radius: 4; width: root.narrow ? 126 : root.compact ? 144 : 166; height: 38; border.color: S.edge
            Entry {
                anchors.fill: parent; value: String(root.studio.playheadQuarterNotes / 4 + 1)
                objectName: 'transport.position'
                display: S.bars(root.studio.playheadQuarterNotes)
                numeric: true; pixels: root.narrow ? 14 : root.compact ? 16 : 18; tint: S.amber
                hint: '小节 · 拍 · 分拍    双击定位到小节'
                onCommit: text => root.studio.seek(Math.max(0, (Number(text) - 1) * 4))
            }
        }
        Rectangle {
            color: S.recess; radius: 4; width: root.narrow ? 86 : root.compact ? 96 : 115; height: 38
            Entry {
                x: 3; width: parent.width - 37; height: parent.height
                numeric: true; pixels: root.narrow ? 13 : 15; value: String(root.bpm); display: root.bpm ? root.bpm.toFixed(1) : '—'
                objectName: 'transport.bpm'
                hint: '双击设置全曲速度'
                onCommit: text => root.studio.dispatchOperation('tempo.set', {bpm: Number(text)})
            }
            Ink { x: parent.width - 34; height: parent.height; text: 'BPM'; color: S.dim; font.pixelSize: 11 }
        }
        Ink {
            height: 38; width: root.narrow ? 30 : 42; text: '4/4'; horizontalAlignment: Text.AlignHCenter; numeric: true
            font.pixelSize: 14; color: S.sub
        }
    }
    Row {
        anchors.right: parent.right; anchors.rightMargin: 13; anchors.verticalCenter: parent.verticalCenter
        spacing: root.compact ? 5 : 9
        Item {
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
        Pad { objectName: 'edit.undo'; icon: 'undo'; hint: '撤销    Ctrl+Z'; enabled: root.studio.canUndo; flat: true; onClicked: root.studio.undo(); anchors.verticalCenter: parent.verticalCenter }
        Pad { objectName: 'edit.redo'; icon: 'redo'; hint: '重做    Ctrl+Shift+Z'; enabled: root.studio.canRedo; flat: true; onClicked: root.studio.redo(); anchors.verticalCenter: parent.verticalCenter }
        Pad { icon: 'save'; hint: '保存工程    Ctrl+S'; flat: true; enabled: root.available; onClicked: root.fileAction('save'); anchors.verticalCenter: parent.verticalCenter }
    }
}
