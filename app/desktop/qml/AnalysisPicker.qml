pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import "Style.js" as S

Pad {
    id: root
    required property var options
    required property string value
    property string placeholder: "请选择"
    property int menuWidth: 212
    readonly property int selected: options.findIndex(item => item.value === root.value)
    readonly property var option: selected >= 0 ? options[selected] : null
    signal chosen(string value, var option)

    implicitWidth: 142
    enabled: options.length > 0
    hint: option ? option.label + (option.detail ? "  ·  " + option.detail : "") : placeholder
    checked: menu.opened
    onVisibleChanged: if (!visible) menu.close()
    onClicked: menu.open()
    Keys.onDownPressed: menu.open()
    Ink {
        anchors.fill: parent
        anchors.leftMargin: 8; anchors.rightMargin: 23
        text: root.option?.label || root.placeholder
        color: root.option ? S.ink : S.sub
    }
    Ink {
        anchors.right: parent.right; anchors.rightMargin: 8
        height: parent.height
        text: "▾"; color: root.checked ? S.amber : S.sub
    }
    DockPopup {
        id: menu
        parent: root
        y: root.height + 2
        width: Math.max(root.width, root.menuWidth)
        height: Math.min(298, choices.contentHeight + 10)
        margins: 6
        padding: 5
        focus: true
        onOpened: {
            choices.currentIndex = Math.max(0, root.selected)
            choices.positionViewAtIndex(choices.currentIndex, ListView.Contain)
            choices.forceActiveFocus()
        }
        closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside
        background: Rectangle { color: S.panel; border.color: S.hover; radius: 5 }
        contentItem: ListView {
            id: choices
            clip: true
            model: root.options
            boundsBehavior: Flickable.StopAtBounds
            keyNavigationEnabled: true
            highlightMoveDuration: 0
            ScrollBar.vertical: ScrollBar { width: 7 }
            function accept() {
                const item = root.options[currentIndex]
                if (!item) return
                menu.close()
                root.chosen(item.value, item)
            }
            Keys.onReturnPressed: accept()
            Keys.onEnterPressed: accept()
            delegate: Rectangle {
                id: row
                required property var modelData
                required property int index
                readonly property bool active: root.value === modelData.value
                objectName: root.objectName + "." + modelData.value
                width: choices.width - 7
                height: modelData.detail ? 47 : 31
                radius: 3
                color: mouse.containsMouse ? S.hover : ListView.isCurrentItem ? S.light : "transparent"
                Ink {
                    x: 7; width: parent.width - 14; height: row.modelData.detail ? 26 : parent.height
                    color: row.active ? S.amber : S.ink
                    text: row.modelData.label
                }
                Ink {
                    x: 7; y: 24; width: parent.width - 14; height: 19
                    color: S.sub; font.pixelSize: 12
                    text: row.modelData.detail || ""
                }
                MouseArea {
                    id: mouse
                    anchors.fill: parent
                    hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                    onClicked: { choices.currentIndex = row.index; choices.accept() }
                }
                ToolTip.visible: mouse.containsMouse
                ToolTip.delay: 650
                ToolTip.text: row.modelData.label + (row.modelData.detail ? "\n" + row.modelData.detail : "")
            }
        }
    }
}
