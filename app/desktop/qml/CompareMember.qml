pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import "Style.js" as S

Rectangle {
    id: slot
    required property int index
    required property string title
    required property bool blind
    required property bool selected
    required property bool audible
    required property bool switching
    required property bool selectable
    // No branch, gain or revision data is passed into a blind slot.
    required property var identity
    required property bool matching
    required property bool inspectable
    signal select()
    signal inspect()

    property real gap: 10
    property int buttonHeight: 68
    readonly property bool detailed: !blind && !!identity
    readonly property int inset: width < 255 ? 10 : 16
    color: S.recess
    radius: 5
    implicitHeight: buttonHeight + (detailed ? info.implicitHeight + 2 * gap : 0)
    function level(value, signed = false) {
        if (!Number.isFinite(value)) return '—'
        const n = Number(value.toFixed(2))
        return (signed && n > 0 ? '+' : '') + n.toFixed(2)
    }

    Pad {
        id: key
        objectName: 'compare.slot.' + slot.index
        width: slot.width; height: slot.buttonHeight
        checked: slot.selected
        solid: slot.audible && slot.selected
        enabled: slot.selectable
        Accessible.name: '选择' + slot.title + '，' + activity.text
        onClicked: slot.select()
        Ink {
            objectName: 'compare.title.' + slot.index
            x: slot.inset; height: key.height
            text: slot.title; color: key.foreground
            font.pixelSize: slot.blind ? Math.min(54, key.height * 0.42) : slot.width < 230 ? 18 : 23
            font.weight: Font.DemiBold
        }
        Ink {
            id: activity
            anchors.right: parent.right; anchors.rightMargin: slot.inset; height: key.height
            text: slot.switching && slot.selected ? '切换中' : slot.audible ? '监听中'
                  : slot.selected ? '已选' : '选择'
            color: key.foreground
            font.weight: Font.DemiBold
        }
    }
    Column {
        id: info
        visible: slot.detailed
        x: slot.inset; y: key.height + slot.gap
        width: slot.width - 2 * x
        spacing: slot.gap
        Column {
            width: info.width
            Ink {
                width: parent.width; height: 24
                text: slot.identity?.branch || ''
                font.pixelSize: 15; font.weight: Font.DemiBold
                elide: Text.ElideMiddle
            }
            Ink {
                width: parent.width; height: 23; font.pixelSize: 12
                text: slot.identity?.revisionText || ''
                color: slot.identity?.preview ? S.lilac : S.sub
            }
            HoverHandler { id: hover }
            ToolTip {
                id: details
                visible: slot.detailed && slot.visible && hover.hovered
                delay: 500
                text: slot.identity?.description || ''
                contentItem: Ink { text: details.text; wrapMode: Text.Wrap }
                background: Rectangle { color: S.panel; radius: 4; border.color: S.line }
                width: Math.min(455, Math.max(245, slot.width))
            }
        }
        Rectangle { width: info.width; height: 1; color: S.line }
        Column {
            width: info.width
            // The gain and remaining true-peak headroom describe this setting,
            // not the transient mix while the transport crossfades.
            Reading { field: 'lufs'; caption: '原始响度'; value: slot.identity?.lufs; unit: 'LUFS' }
            Reading { field: 'truePeak'; caption: '原始真峰值'; value: slot.identity?.truePeak; unit: 'dBTP' }
            Reading { field: 'gain'; caption: '监听补偿'; value: slot.identity?.gain; signed: true; tint: slot.matching ? S.mint : S.sub }
            Reading { field: 'headroom'; caption: '真峰值余量'; value: slot.identity?.headroom; tint: value < 0 ? S.red : S.ink }
            Reading {
                field: 'confidence'; caption: '匹配置信度'; value: slot.identity?.confidence; unit: ''
                visible: Number.isFinite(value)
            }
            Reading {
                field: 'latency'; caption: '延迟补偿'; value: slot.identity?.latency; unit: '帧'
                display: Number.isFinite(value) ? String(value) : '—'
            }
        }
        Rectangle { width: info.width; height: 1; color: S.line }
        Pad {
            visible: slot.inspectable; enabled: visible && slot.detailed
            objectName: 'compare.inspect.' + slot.index
            width: info.width; height: 32
            tint: S.lilac; accent: S.lilac; icon: 'branch'; label: '查看差异与合并'
            onClicked: if (enabled) slot.inspect()
        }
        Ink {
            visible: !slot.inspectable
            width: info.width; height: 32
            text: slot.identity?.status || ''
            color: S.sub; font.pixelSize: 12; horizontalAlignment: Text.AlignHCenter
        }
    }
    component Reading: Item {
        id: metric
        required property string field
        required property string caption
        required property var value
        property string unit: 'dB'
        property color tint: S.ink
        property bool signed: false
        property string display: slot.level(value, signed)
        width: info.width; height: Math.max(25, slot.gap + 16)
        Ink { height: parent.height; text: metric.caption; color: S.sub; font.pixelSize: 12 }
        Ink {
            objectName: 'compare.' + metric.field + '.' + slot.index
            height: parent.height; anchors.right: units.left; anchors.rightMargin: 6
            width: Math.max(0, parent.width - 102)
            horizontalAlignment: Text.AlignRight
            text: metric.display; numeric: true; color: metric.tint
            font.pixelSize: slot.width >= 300 ? 15 : 13
        }
        Ink {
            id: units
            height: parent.height; anchors.right: parent.right; width: 31
            text: metric.unit; numeric: true; color: S.sub; font.pixelSize: 11
        }
    }
}
