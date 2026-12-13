import QtQuick
import QtQuick.Controls
import "Style.js" as S

Rectangle {
    id: root
    required property string value
    property string display: value
    property string hint: ''
    property bool numeric: false
    property bool singleClick: false
    property color tint: S.ink
    property color base: 'transparent'
    property int pixels: 13
    property int alignment: numeric ? Text.AlignHCenter : Text.AlignLeft
    readonly property bool editing: field.activeFocus
    signal commit(string value)
    signal pressed()
    function edit() {
        field.text = value
        field.forceActiveFocus()
        field.selectAll()
    }
    activeFocusOnTab: enabled
    Keys.onReturnPressed: edit()
    Keys.onEnterPressed: edit()
    implicitHeight: 23
    radius: 3
    color: editing ? S.edge : mouse.containsMouse ? S.hover : base
    border.width: editing || activeFocus ? 1 : 0
    border.color: S.amber
    Ink {
        anchors.fill: parent
        anchors.leftMargin: 3; anchors.rightMargin: 3
        visible: !root.editing
        text: root.display
        numeric: root.numeric
        font.pixelSize: root.pixels
        color: root.tint
        horizontalAlignment: root.alignment
    }
    TextInput {
        id: field
        objectName: root.objectName ? root.objectName + '.input' : ''
        anchors.fill: parent
        anchors.leftMargin: 3; anchors.rightMargin: 3
        activeFocusOnTab: false
        opacity: activeFocus ? 1 : 0
        selectByMouse: true
        clip: true
        color: S.ink
        selectedTextColor: S.edge
        selectionColor: S.amber
        font.family: root.numeric ? S.mono : S.face
        font.pixelSize: root.pixels
        verticalAlignment: TextInput.AlignVCenter
        horizontalAlignment: root.alignment
        // After TextInput commits, don't let the same Enter reopen the editor.
        Keys.priority: Keys.AfterItem
        Keys.onReturnPressed: event => event.accepted = true
        Keys.onEnterPressed: event => event.accepted = true
        Keys.onEscapePressed: focus = false
        onAccepted: {
            const next = text.trim()
            focus = false
            if (next && next !== root.value && (!root.numeric || Number.isFinite(Number(next))))
                root.commit(next)
        }
    }
    MouseArea {
        id: mouse
        anchors.fill: parent
        enabled: !root.editing
        hoverEnabled: true
        cursorShape: Qt.IBeamCursor
        onPressed: root.pressed()
        onClicked: if (root.singleClick) root.edit()
        onDoubleClicked: root.edit()
    }
    ToolTip.visible: mouse.containsMouse && !editing && !!hint
    ToolTip.delay: 600
    ToolTip.text: hint
}
