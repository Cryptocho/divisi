pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import "Style.js" as S

Rectangle {
    id: root
    required property var studio
    required property var tracks
    required property var trackColors
    required property var track
    required property real snap
    property int rowHeight: 30
    signal openClip(string id)
    signal insertedDevice(string id)
    readonly property string query: search.text.toLowerCase().trim()
    readonly property var clips: studio.project.clips || []
    readonly property var patterns: (studio.project.patterns || []).map(p => {
        const matches = clips.filter(c => c.pattern_id === p.id)
        const index = tracks.findIndex(t => t.id === matches[0]?.track_id)
        return {id:p.id, name:p.name, index:index, matches:matches, duration:p.loop_duration, notes:p.notes.length}
    }).filter(p => p.name.toLowerCase().includes(query) || tracks[p.index]?.name.toLowerCase().includes(query))
      .sort((a,b) => a.index - b.index)
    readonly property var catalog: Object.keys(studio.deviceCatalog).filter(kind =>
        (kind + S.deviceName(kind)).toLowerCase().includes(query)).sort()
    function focusSearch() { search.forceActiveFocus(); search.selectAll() }
    function insert(p) {
        const grid = snap || 1 / 960
        const tick = Math.round(Math.round(studio.playheadQuarterNotes / grid) * grid * 960)
        studio.dispatchOperation('clip.create', {clip: {
            id: 'clip.' + Date.now(), track_id: track.id, pattern_id: p.id,
            start: {numerator: tick, denominator: 960},
            length: S.time(p.duration) > 0 ? p.duration : p.matches[0]?.length || {numerator:4, denominator:1}
        }})
    }
    function addDevice(kind) {
        const id = 'device.' + Date.now()
        const device = {id:id, kind:kind, track_id:track.id}
        if (kind === 'synth') device.index = 0
        studio.dispatchOperation('device.create', {device:device})
        insertedDevice(id)
    }
    color: '#1d2127'
    clip: true
    Rectangle {
        id: input
        x: 9; y: 9; width: parent.width - 18; height: 29; radius: 4; color: S.recess
        border.color: search.activeFocus ? S.amber : S.line
        Glyph { x: 8; width: 15; icon: 'search'; anchors.verticalCenter: parent.verticalCenter }
        Ink { x: 31; height: parent.height; color: S.dim; font.pixelSize: 12; text: '搜索素材'; visible: !search.text && !search.activeFocus }
        TextInput {
            id: search
            x: 31; width: parent.width - 58; height: parent.height
            color: S.ink; selectionColor: S.amber; selectedTextColor: S.edge
            font.family: S.face; font.pixelSize: 13; verticalAlignment: TextInput.AlignVCenter
            selectByMouse: true; clip: true
            Keys.onEscapePressed: { clear(); focus = false }
        }
        Pad {
            anchors.right: parent.right; visible: !!search.text
            flat: true; icon: 'close'; glyphSize: 14; onClicked: search.clear()
        }
    }
    Flickable {
        y: 45; width: parent.width; height: parent.height - y
        contentHeight: lists.height + 8; boundsBehavior: Flickable.StopAtBounds; clip: true
        ScrollBar.vertical: ScrollBar { width: 6 }
        Column {
            id: lists
            width: parent.width
            Section { id: phrases; label: '工程乐句'; count: root.patterns.length }
            Repeater {
                model: phrases.expanded ? root.patterns : []
                delegate: Rectangle {
                    id: pattern
                    required property var modelData
                    readonly property var firstClip: modelData.matches[0]
                    readonly property bool detailed: width >= 265 && height >= 35
                    readonly property bool current: modelData.matches.some(c => c.id === root.studio.selectedClipId)
                    width: lists.width; height: root.rowHeight
                    color: current ? Qt.alpha(S.amber, 0.12) : over.hovered ? S.light : 'transparent'
                    Glyph {
                        x: 14; anchors.verticalCenter: parent.verticalCenter
                        icon: 'piano'; width: 16; tint: root.trackColors[pattern.modelData.index] || S.sub
                    }
                    Ink {
                        x: 38; width: parent.width - 73; height: pattern.detailed ? 19 : parent.height
                        text: pattern.modelData.name; color: pattern.current ? S.amber : S.ink; font.pixelSize: 12
                    }
                    Ink {
                        visible: pattern.detailed
                        x: 38; y: 18; width: parent.width - 73; height: 16; color: S.dim; font.pixelSize: 10
                        text: pattern.modelData.notes + ' 个音符   ·   ' + pattern.modelData.matches.length + ' 处引用'
                    }
                    MouseArea {
                        width: parent.width - 34; height: parent.height
                        enabled: !!pattern.firstClip; cursorShape: Qt.PointingHandCursor
                        onClicked: root.openClip(pattern.firstClip.id)
                    }
                    HoverHandler { id: over }
                    Pad {
                        anchors.right: parent.right; anchors.rightMargin: 5; anchors.verticalCenter: parent.verticalCenter
                        icon: 'plus'; flat: true; width: 25; height: 24; glyphSize: 14
                        enabled: !!root.track && ['instrument','reference'].includes(root.track.kind)
                        hint: '在当前轨播放头处插入共享引用'
                        onClicked: root.insert(pattern.modelData)
                    }
                    ToolTip.visible: over.hovered && over.point.position.x < width - 34
                    ToolTip.text: modelData.name + '    ·    引用 ' + modelData.matches.length
                    ToolTip.delay: 600
                }
            }
            Section { id: plugins; label: '内置设备'; count: root.catalog.length }
            Repeater {
                model: plugins.expanded ? root.catalog : []
                delegate: Rectangle {
                    id: plugin
                    required property string modelData
                    readonly property bool synth: modelData === 'synth'
                    width: lists.width; height: root.rowHeight
                    color: deviceHover.hovered ? S.light : 'transparent'
                    Glyph {
                        x: 14; width: 16; icon: plugin.synth ? 'keys' : 'rack'
                        tint: plugin.synth ? S.amber : S.dim; anchors.verticalCenter: parent.verticalCenter
                    }
                    Ink {
                        x: 38; width: parent.width - (kindName.visible ? 180 : 73); height: parent.height
                        text: S.deviceName(plugin.modelData); font.pixelSize: 12; color: '#d8dce2'
                    }
                    Ink {
                        id: kindName
                        visible: plugin.width >= 265
                        x: parent.width - 140; height: parent.height; width: 104
                        text: plugin.modelData.toUpperCase(); font.pixelSize: 10; numeric: true
                        horizontalAlignment: Text.AlignRight; color: S.dim
                    }
                    HoverHandler { id: deviceHover }
                    Pad {
                        anchors.right: parent.right; anchors.rightMargin: 5; anchors.verticalCenter: parent.verticalCenter
                        icon: 'plus'; flat: true; width: 25; height: 24; glyphSize: 14
                        enabled: !!root.track && (!plugin.synth || (['instrument','reference'].includes(root.track.kind)
                            && !root.track.device_ids.some(id => S.byId(root.studio.project.devices,id)?.kind === 'synth')))
                        hint: '添加到当前轨道'
                        onClicked: root.addDevice(plugin.modelData)
                    }
                }
            }
        }
    }
    component Section: Rectangle {
        required property string label
        required property int count
        property bool expanded: true
        width: lists.width; height: 31; color: head.containsMouse ? S.light : '#242930'
        Glyph { x: 10; width: 14; anchors.verticalCenter: parent.verticalCenter; icon: parent.expanded ? 'down' : 'right' }
        Ink { x: 31; height: parent.height; text: parent.label; color: S.sub; font.pixelSize: 12 }
        Ink {
            anchors.right: parent.right; anchors.rightMargin: 13; height: parent.height
            text: S.pad(parent.count); numeric: true; color: S.dim; font.pixelSize: 11
        }
        MouseArea { id: head; hoverEnabled: true; anchors.fill: parent; onClicked: parent.expanded = !parent.expanded }
    }
}
