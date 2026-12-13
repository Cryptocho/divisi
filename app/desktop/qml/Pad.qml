import QtQuick
import QtQuick.Controls
import "Style.js" as S

Rectangle {
    id: root
    property string icon: ''
    property string label: ''
    property string hint: ''
    property color accent: S.amber
    property color tint: S.sub
    property bool checked: false
    property bool flat: false
    property bool solid: false
    property bool alignLeft: false
    property bool takeFocusOnPress: true
    property int pixels: 13
    property int glyphSize: 17
    readonly property bool hovered: mouse.containsMouse
    readonly property color foreground: checked ? solid ? S.edge : accent : hovered ? S.ink : tint
    signal clicked()
    implicitHeight: 28
    implicitWidth: Math.max(28, contents.implicitWidth + 16)
    radius: 4
    opacity: enabled ? 1 : 0.38
    color: mouse.pressed ? S.edge : checked ? solid ? accent : Qt.alpha(accent, 0.13)
                         : hovered ? S.hover : flat ? 'transparent' : S.light
    border.width: activeFocus ? 1 : 0
    border.color: Qt.alpha(accent, 0.72)
    activeFocusOnTab: enabled
    Accessible.role: Accessible.Button
    Accessible.name: hint || label
    Accessible.onPressAction: clicked()
    Keys.onReturnPressed: clicked()
    Keys.onEnterPressed: clicked()
    Row {
        id: contents
        x: root.alignLeft ? 8 : Math.round((root.width - width) / 2)
        anchors.verticalCenter: parent.verticalCenter
        spacing: 6
        Glyph {
            visible: root.icon !== ''
            anchors.verticalCenter: parent.verticalCenter
            width: root.glyphSize
            icon: root.icon
            tint: root.foreground
        }
        Ink {
            visible: root.label !== ''
            text: root.label
            color: root.foreground
            font.pixelSize: root.pixels
            font.weight: root.checked ? Font.DemiBold : Font.Medium
        }
    }
    MouseArea {
        id: mouse
        anchors.fill: parent
        hoverEnabled: true
        cursorShape: Qt.PointingHandCursor
        onPressed: if (root.takeFocusOnPress) root.forceActiveFocus(Qt.MouseFocusReason)
        onClicked: root.clicked()
    }
    ToolTip.visible: hovered && !mouse.pressed && hint !== ''
    ToolTip.delay: 500
    ToolTip.text: hint
}
