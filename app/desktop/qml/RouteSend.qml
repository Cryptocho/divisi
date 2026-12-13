pragma ComponentBehavior: Bound
import QtQuick
import "Style.js" as S

Rectangle {
    id: root
    required property var studio
    required property var track
    required property var send
    required property var targets
    property real densityScale: 1
    readonly property real gainDb: send.gain > 0 ? 20 * Math.log(send.gain) / Math.LN10 : -120
    signal rejected(string message)

    implicitHeight: Math.round(48 * densityScale)
    radius: 5
    color: S.light
    objectName: "routeSend:" + send.id

    function update(fields) {
        studio.dispatchOperation("routing.send.update", {
            track_id: track.id, send_id: send.id, fields: fields
        })
    }

    RoutePicker {
        id: destination
        x: 6
        y: 6
        width: Math.max(130, Math.min(300, parent.width * 0.31))
        height: parent.height - 12
        studio: root.studio
        densityScale: root.densityScale
        options: root.targets
        value: root.send.target_track_id
        placeholder: "选择 FX Return / Bus"
        onChosen: (value, option) => root.update({target_track_id: value})
    }

    Entry {
        id: gain
        x: destination.x + destination.width + 8
        y: 6
        width: 92
        height: parent.height - 12
        numeric: true
        singleClick: true
        pixels: 11
        base: S.recess
        value: String(Math.round(root.gainDb * 10) / 10)
        display: root.gainDb <= -120 ? "−∞ dB" : root.gainDb.toFixed(1) + " dB"
        hint: "发送增益（dB，−120 至 +36）"
        onCommit: text => {
            const db = Number(text)
            if (!Number.isFinite(db) || db < -120 || db > 36) {
                root.rejected("发送增益需在 −120 至 +36 dB 之间")
                return
            }
            root.update({gain: db <= -120 ? 0 : Math.pow(10, db / 20)})
        }
    }

    Pad {
        id: pre
        x: gain.x + gain.width + 8
        y: 6
        width: 73
        height: parent.height - 12
        label: root.send.pre_fader ? "Pre" : "Post"
        hint: root.send.pre_fader ? "发送取推子前信号" : "发送取推子后信号"
        checked: root.send.pre_fader
        accent: S.lilac
        pixels: 11
        onClicked: root.update({pre_fader: !root.send.pre_fader})
    }

    Pad {
        id: detector
        x: pre.x + pre.width + 6
        y: 6
        width: 98
        height: parent.height - 12
        label: root.send.sidechain ? "侧链检测" : "音频发送"
        hint: root.send.sidechain ? "仅进入目标轨道检测器，不叠加到目标音频" : "发送并叠加到目标总线音频"
        checked: root.send.sidechain
        accent: root.send.sidechain ? S.mint : S.sub
        pixels: 11
        onClicked: root.update({sidechain: !root.send.sidechain})
    }

    Pad {
        id: remove
        x: parent.width - width - 6
        y: 6
        width: 34
        height: parent.height - 12
        icon: "close"
        hint: "移除这条发送"
        tint: S.red
        flat: true
        enabled: root.targets.length > 0 || !!root.send.id
        onClicked: root.studio.dispatchOperation("routing.send.remove", {
            track_id: root.track.id, send_id: root.send.id
        })
    }
}
