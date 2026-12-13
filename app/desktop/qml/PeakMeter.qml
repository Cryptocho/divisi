pragma ComponentBehavior: Bound
import QtQuick
import "Style.js" as S

Item {
    id: root
    property var peaks: null
    property bool horizontal: false
    property real ceiling: 3
    Repeater {
        model: 2
        delegate: Rectangle {
            id: channel
            required property int index
            readonly property real peak: root.peaks?.[index] || 0
            readonly property real level: peak > 0 ? S.clamp((60 + 20 * Math.log10(peak)) / (60 + root.ceiling), 0, 1) : 0
            x: root.horizontal ? 0 : index * (width + 1)
            y: root.horizontal ? index * (height + 1) : 0
            width: root.horizontal ? root.width : Math.floor((root.width - 1) / 2)
            height: root.horizontal ? Math.floor((root.height - 1) / 2) : root.height
            color: S.edge
            Rectangle {
                id: fill
                anchors.bottom: parent.bottom
                width: root.horizontal ? Math.round(channel.width * decay) : channel.width
                height: root.horizontal ? channel.height : Math.round(channel.height * decay)
                property real decay: channel.level
                Behavior on decay {
                    enabled: channel.level < fill.decay
                    NumberAnimation { duration: 175; easing.type: Easing.OutQuad }
                }
                color: channel.peak >= 1 ? S.red : channel.peak >= 0.71 ? S.amber : S.mint
            }
            Rectangle {
                width: root.horizontal ? 1 : parent.width
                height: root.horizontal ? parent.height : 1
                x: root.horizontal ? Math.floor(parent.width * 60 / (60 + root.ceiling)) : 0
                y: root.horizontal ? 0 : Math.floor(parent.height * root.ceiling / (60 + root.ceiling))
                color: Qt.alpha(S.sub, 0.55)
            }
        }
    }
}
