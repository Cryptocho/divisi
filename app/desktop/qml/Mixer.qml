pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import "Style.js" as S

Flickable {
    id: root
    required property var studio
    required property var tracks
    required property var trackColors
    signal route(string trackId)
    property real densityScale: 1
    readonly property int minimumStrip: Math.max(106, Math.round(114 * densityScale))
    readonly property int page: Math.max(1, Math.min(tracks.length, Math.floor(width / (minimumStrip + 1))))
    readonly property int stripWidth: S.clamp(Math.floor(width / page) - 1, minimumStrip, 181)
    function revealSelection() {
        if (!visible) return
        const index = tracks.findIndex(t => t.id === studio.selectedTrackId)
        if (index < 0) return
        const left = index * (stripWidth + 1)
        if (left < contentX) contentX = left
        else if (left + stripWidth > contentX + width) contentX = left + stripWidth - width
    }
    onVisibleChanged: if (visible) Qt.callLater(revealSelection)
    onWidthChanged: if (visible) Qt.callLater(revealSelection)
    Connections { target: root.studio; function onSelectionChanged() { root.revealSelection() } }
    contentWidth: channels.width; contentHeight: height
    clip: true; boundsBehavior: Flickable.StopAtBounds
    ScrollBar.horizontal: ScrollBar { height: 8; policy: root.contentWidth > root.width ? ScrollBar.AlwaysOn : ScrollBar.AlwaysOff }
    WheelHandler {
        enabled: root.contentWidth > root.width
        onWheel: event => {
            const delta = event.pixelDelta.x || event.pixelDelta.y || (event.angleDelta.x || event.angleDelta.y) * (root.stripWidth + 1) / 120
            root.contentX = S.clamp(root.contentX - delta, 0, root.contentWidth - root.width)
            event.accepted = true
        }
    }
    Row {
        id: channels
        height: root.height; spacing: 1
        Repeater {
            model: root.visible ? root.tracks : []
            delegate: Rectangle {
                id: channel
                required property int index
                required property var modelData
                readonly property color accent: root.trackColors[index] || S.sub
                readonly property bool current: root.studio.selectedTrackId === modelData.id
                readonly property var output: S.byId(root.tracks,modelData.output_id) || S.byId(root.studio.project.outputs,modelData.output_id)
                readonly property var peaks: root.studio.trackPeaks[modelData.id]
                function set(fields) { root.studio.dispatchOperation('track.update', {track_id:modelData.id, fields:fields}) }
                width: root.stripWidth
                height: channels.height
                color: current ? Qt.tint(S.panel, Qt.alpha(accent,0.1)) : S.panel
                Rectangle { width: parent.width; height: 3; color: channel.accent }
                Ink {
                    x: 6; width: parent.width - 12; y: 4; height: 25
                    text: S.pad(channel.index + 1) + '  ' + S.title(channel.modelData.name)
                    font.pixelSize: 12; color: channel.accent
                    TapHandler { onTapped: root.studio.selectTrack(channel.modelData.id) }
                }
                Pad {
                    objectName: 'mixer.route:' + channel.modelData.id
                    x: 4; width: parent.width - 8; y: 30; height: 20; pixels: 11
                    visible: channel.height > 225; flat: true; alignLeft: true
                    icon: 'route'; glyphSize: 13
                    label: S.title(channel.output?.name) || (channel.modelData.kind === 'reference' ? '参考监听' : 'Master')
                    hint: '路由与发送    ' + label; enabled: channel.modelData.kind !== 'reference'
                    onClicked: root.route(channel.modelData.id)
                }
                Row {
                    id: controls
                    y: channel.height > 225 ? 55 : 31; spacing: 4; anchors.horizontalCenter: parent.horizontalCenter
                    Pad {
                        width: 23; height: 22; label: 'M'; pixels: 11; solid: true; accent: S.red
                        checked: channel.modelData.muted; hint: '静音'; onClicked: channel.set({muted:!checked})
                    }
                    Pad {
                        width: 23; height: 22; label: 'S'; pixels: 11; solid: true
                        checked: channel.modelData.solo; hint: '独听'; onClicked: channel.set({solo:!checked})
                    }
                    Entry {
                        width: 42; height: 22; pixels: 11; numeric: true; singleClick: true; base: S.recess
                        value: String(Math.round(channel.modelData.pan * 100))
                        display: Number(value) === 0 ? 'C' : (Number(value) < 0 ? 'L' : 'R') + Math.abs(Number(value))
                        hint: '声像  −100 至 100'; onCommit: text => channel.set({pan:S.clamp(Number(text) / 100,-1,1)})
                    }
                }
                Item {
                    id: slider
                    width: Math.min(118, channel.width - 10); y: controls.y + controls.height + 9
                    anchors.horizontalCenter: parent.horizontalCenter
                    height: parent.height - y - 42
                    property real preview: 0
                    property bool dragging: false
                    readonly property real value: dragging ? preview : channel.modelData.fader_db
                    function at(db) { return Math.round((12 - S.clamp(db,-60,12)) / 72 * (height - 12)) }
                    activeFocusOnTab: true
                    Keys.onEscapePressed: dragging = false
                    Keys.onUpPressed: channel.set({fader_db:Math.min(12,value+0.5)})
                    Keys.onDownPressed: channel.set({fader_db:Math.max(-60,value-0.5)})
                    Rectangle { x: 22; width: 5; height: parent.height; color: S.edge; radius: 3 }
                    Repeater {
                        model: slider.height > 154 ? [12,6,0,-6,-12,-24,-36,-48,-60] : [12,0,-24,-60]
                        delegate: Item {
                            required property int modelData
                            x: 39; width: 32; height: 12; y: slider.at(modelData)
                            Rectangle { width: 5; height: 1; y: 6; color: parent.modelData === 0 ? S.ink : S.dim }
                            Ink { x: 7; text: String(parent.modelData); numeric: true; height: parent.height; font.pixelSize: 10; color: S.dim }
                        }
                    }
                    Rectangle {
                        x: 10; width: 29; height: 15; radius: 3; y: slider.at(slider.value) - 1
                        color: slider.activeFocus ? channel.accent : '#a6acb5'; border.color: S.edge
                        Rectangle { y: 7; width: parent.width; height: 1; color: S.edge }
                    }
                    MouseArea {
                        width: 46; height: parent.height; preventStealing: true; cursorShape: Qt.SizeVerCursor
                        property real startY
                        onPressed: event => {
                            slider.forceActiveFocus(); startY = event.y
                            slider.preview = slider.value; slider.dragging = true
                        }
                        onPositionChanged: event => {
                            if (slider.dragging)
                                slider.preview = S.clamp(Math.round(10 * (channel.modelData.fader_db + (startY-event.y) * 72 / Math.max(slider.height,120))) / 10,-60,12)
                        }
                        onReleased: {
                            if (slider.dragging && slider.preview !== channel.modelData.fader_db) channel.set({fader_db:slider.preview})
                            slider.dragging = false
                        }
                        onCanceled: slider.dragging = false
                    }
                    PeakMeter { width: 19; x: parent.width - 24; y: 6; height: parent.height - 12; ceiling: 12; peaks: channel.peaks }
                }
                Entry {
                    y: parent.height - 32; width: parent.width - 16; x: 8; height: 21
                    singleClick: true; numeric: true; pixels: 12; base: S.recess
                    value: slider.value.toFixed(1); display: value + ' dB'
                    hint: '输入推子增益'; onCommit: text => channel.set({fader_db:Number(text)})
                }
            }
        }
    }
}
