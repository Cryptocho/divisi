pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import "Style.js" as S

Rectangle {
    id: root
    required property var studio
    required property var tracks
    required property var trackColors
    required property int rowHeight
    required property int headerHeight
    required property real scrollY
    required property bool readOnlyRecovery
    signal scroll(real value)
    signal addTrack(string kind)
    signal removeTrack(string id)
    signal route(string id)
    signal newPhrase(string id)
    color: S.panel
    function setFields(id, fields) { studio.dispatchOperation('track.update', {track_id: id, fields: fields}) }
    function focusTrack(index) {
        const i = S.clamp(index, 0, tracks.length - 1)
        if (!tracks[i]) return
        studio.selectTrack(tracks[i].id)
        if (i * rowHeight < scrollY) scroll(i * rowHeight)
        if ((i + 1) * rowHeight > scrollY + rows.height) scroll((i + 1) * rowHeight - rows.height)
    }
    activeFocusOnTab: true
    Keys.onDownPressed: focusTrack(tracks.findIndex(t => t.id === studio.selectedTrackId) + 1)
    Keys.onUpPressed: focusTrack(tracks.findIndex(t => t.id === studio.selectedTrackId) - 1)
    Rectangle {
        width: parent.width; height: root.headerHeight - 1; color: S.light
        Ink {
            x: 13; height: parent.height; text: '轨道    ' + S.pad(root.tracks.length)
            font.pixelSize: 12; color: root.activeFocus ? S.amber : S.sub
        }
        Pad {
            objectName: 'tracks.add'
            anchors.right: parent.right; anchors.rightMargin: 7; anchors.verticalCenter: parent.verticalCenter
            icon: 'plus'; height: Math.min(25, parent.height); width: 26; hint: '添加轨道'
            enabled: !root.readOnlyRecovery
            onClicked: createMenu.open()
        }
    }
    DockPopup {
        id: createMenu
        x: root.width - width; y: root.headerHeight
        width: 163; height: choices.height + 12; padding: 6; margins: 6
        background: Rectangle { color: S.panel; border.color: S.line; radius: 5 }
        Column {
            id: choices
            Repeater {
                model: ['synth','sampler','drums','instrument','audio','bus','reference']
                delegate: Pad {
                    required property string modelData
                    objectName: 'tracks.create:' + modelData
                    width: 151; height: 31; alignLeft: true; flat: true
                    icon: S.instrument(modelData) ? 'keys' : S.instrumentIcon(modelData)
                    label: (modelData === 'instrument' ? '空白乐器' : S.kinds[modelData] || S.deviceName(modelData)) + '轨道'
                    enabled: !root.readOnlyRecovery
                    onClicked: { createMenu.close(); root.addTrack(modelData) }
                }
            }
        }
    }
    DockPopup {
        id: options
        property string trackId
        readonly property var current: S.byId(root.tracks,trackId)
        x: 13; width: 184; height: menuItems.height + 18; padding: 9; margins: 6
        background: Rectangle { color: S.panel; border.color: S.line; radius: 5 }
        Column {
            id: menuItems
            spacing: 6
            Ink { text: '轨道颜色'; color: S.sub; font.pixelSize: 12 }
            Grid {
                columns: 6; spacing: 4
                Repeater {
                    model: S.colors
                    delegate: Rectangle {
                        required property string modelData
                        objectName: 'track.color:' + modelData
                        color: modelData; width: 24; height: 21; radius: 3
                        border.color: S.ink; border.width: choose.hovered ? 1 : 0
                        HoverHandler { id: choose; cursorShape: Qt.PointingHandCursor }
                        TapHandler {
                            enabled: !root.readOnlyRecovery
                            onTapped: { root.setFields(options.trackId, {color: parent.modelData}); options.close() }
                        }
                    }
                }
            }
            Pad {
                objectName: 'track.phrase'
                width: 164; alignLeft: true; flat: true; icon: 'piano'; label: '新建四小节乐句'
                visible: options.current?.kind === 'instrument'
                enabled: !root.readOnlyRecovery
                onClicked: { options.close(); root.newPhrase(options.trackId) }
            }
            Pad {
                objectName: 'track.route'
                width: 164; alignLeft: true; flat: true; icon: 'route'; label: '路由与发送'
                visible: options.current?.kind !== 'reference'
                enabled: !root.readOnlyRecovery
                onClicked: { options.close(); root.route(options.trackId) }
            }
            Pad {
                width: 164; alignLeft: true; flat: true; icon: 'delete'; tint: S.red; label: '移除轨道…'
                enabled: !root.readOnlyRecovery && S.byId(root.tracks, options.trackId)?.kind !== 'master'
                onClicked: { options.close(); root.removeTrack(options.trackId) }
            }
        }
    }
    Item {
        id: rows
        y: root.headerHeight; width: parent.width; height: parent.height - y; clip: true
        WheelHandler {
            onWheel: event => {
                root.scroll(root.scrollY - (event.pixelDelta.y || event.angleDelta.y / 120 * root.rowHeight))
                event.accepted = true
            }
        }
        Column {
            width: parent.width; y: -Math.round(root.scrollY)
            Repeater {
                model: root.tracks
                delegate: Rectangle {
                    id: row
                    objectName: 'track:' + modelData.id
                    required property var modelData
                    required property int index
                    readonly property bool current: root.studio.selectedTrackId === modelData.id
                    readonly property color accent: root.trackColors[index] || S.sub
                    readonly property int middle: Math.floor(height / 2)
                    width: rows.width; height: root.rowHeight
                    color: current ? Qt.tint(S.panel, Qt.alpha(accent, 0.15)) : area.containsMouse ? S.light : S.panel
                    Rectangle { width: parent.width; height: 1; color: S.edge; anchors.bottom: parent.bottom }
                    Rectangle {
                        width: area.overStrip ? 8 : 5; height: parent.height - 1
                        color: area.overStrip ? Qt.lighter(row.accent, 1.25) : row.accent
                    }
                    MouseArea {
                        id: area
                        anchors.fill: parent; hoverEnabled: true; acceptedButtons: Qt.LeftButton | Qt.RightButton
                        readonly property bool overStrip: containsMouse && mouseX < 8
                        cursorShape: overStrip ? Qt.PointingHandCursor : Qt.ArrowCursor
                        ToolTip.visible: overStrip && !pressed
                        ToolTip.text: '更改轨道颜色 · 轨道菜单'
                        ToolTip.delay: 350
                        onPressed: event => {
                            root.forceActiveFocus()
                            root.studio.selectTrack(row.modelData.id)
                            if (event.button === Qt.RightButton || event.x < 8) {
                                options.trackId = row.modelData.id
                                options.y = S.clamp(row.mapToItem(root, 0, event.y).y, 0, root.height - options.height)
                                options.open()
                            }
                        }
                    }
                    Ink {
                        x: 10; height: row.middle; width: 21
                        text: S.pad(row.index + 1); numeric: true; color: row.accent; font.pixelSize: 11
                    }
                    Glyph {
                        x: 33; y: Math.floor((row.middle - width) / 2)
                        width: 15; tint: row.accent; icon: S.instrumentIcon(row.modelData.kind)
                    }
                    Entry {
                        id: name
                        objectName: 'track.name:' + row.modelData.id
                        x: 51; y: Math.max(0, (row.middle - height) / 2); width: row.width - x - (type.visible ? 66 : 22)
                        value: row.modelData.name; display: S.title(value)
                        tint: row.current ? S.ink : '#d5d8df'; pixels: root.rowHeight >= 53 ? 14 : 13
                        hint: value + '   ·   单击选择，双击改名，右击打开轨道菜单'
                        enabled: !root.readOnlyRecovery
                        onPressed: { root.forceActiveFocus(); root.studio.selectTrack(row.modelData.id) }
                        onCommit: text => root.setFields(row.modelData.id, {name: text})
                    }
                    Ink {
                        id: type
                        visible: row.width >= 250
                        x: row.width - 60; height: row.middle; width: 38
                        text: S.kinds[row.modelData.kind] || ''
                        horizontalAlignment: Text.AlignRight; color: S.dim; font.pixelSize: 11
                    }
                    Row {
                        x: 32; y: row.middle + Math.max(0, Math.floor((row.height - row.middle - height - 3) / 2))
                        spacing: 4
                        Pad {
                            width: 23; height: Math.min(22, row.middle - 2); label: 'M'; pixels: 11
                            checked: row.modelData.muted; solid: true; accent: S.red
                            enabled: !root.readOnlyRecovery
                            hint: '静音'; onClicked: root.setFields(row.modelData.id, {muted: !row.modelData.muted})
                        }
                        Pad {
                            width: 23; height: Math.min(22, row.middle - 2); label: 'S'; pixels: 11
                            checked: row.modelData.solo; solid: true
                            enabled: !root.readOnlyRecovery
                            hint: '独听'; onClicked: root.setFields(row.modelData.id, {solo: !row.modelData.solo})
                        }
                        Entry {
                            width: Math.min(72, row.width - 141); height: Math.min(22, row.middle - 2)
                            base: S.recess; numeric: true; pixels: 11; singleClick: true
                            value: String(row.modelData.fader_db); display: row.modelData.fader_db.toFixed(1) + ' dB'
                            enabled: !root.readOnlyRecovery
                            hint: '轨道增益  dB'; tint: S.sub
                            onCommit: text => root.setFields(row.modelData.id, {fader_db: Number(text)})
                        }
                        Entry {
                            width: 36; height: Math.min(22, row.middle - 2)
                            numeric: true; pixels: 11; singleClick: true
                            value: String(Math.round(row.modelData.pan * 100))
                            enabled: !root.readOnlyRecovery
                            display: row.modelData.pan === 0 ? 'C' : (row.modelData.pan < 0 ? 'L' : 'R') + Math.abs(Number(value))
                            hint: '声像  −100 至 100'; tint: S.sub
                            onCommit: text => root.setFields(row.modelData.id, {pan: S.clamp(Number(text) / 100, -1, 1)})
                        }
                    }
                    PeakMeter {
                        x: row.width - 14; width: 9; y: 5; height: row.height - 11
                        peaks: root.studio.trackPeaks[row.modelData.id]
                    }
                }
            }
        }
    }
}
