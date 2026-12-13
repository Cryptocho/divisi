pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import "Style.js" as S

Item {
    id: root
    required property var studio
    property real densityScale: 1
    property var options: []
    property string value: ""
    property string placeholder: "选择…"
    property int popupLimit: 250
    signal chosen(string value, var option)

    readonly property var selectedOption: options.find(item => item.value === value)
    implicitHeight: Math.round(28 * densityScale)
    implicitWidth: 120
    objectName: "routePicker"

    Pad {
        id: trigger
        anchors.fill: parent
        enabled: root.enabled && root.options.length > 0
        flat: false
        alignLeft: true
        accent: S.amber
        label: root.selectedOption?.label || root.placeholder
        pixels: 12
        onClicked: menu.open()
        Ink {
            anchors.right: parent.right
            anchors.rightMargin: 8
            width: 14
            height: parent.height
            horizontalAlignment: Text.AlignRight
            text: "▾"
            color: S.dim
            font.pixelSize: 13
        }
    }

    DockPopup {
        id: menu
        parent: root
        x: 0
        y: root.height
        width: root.width
        height: Math.min(root.popupLimit, Math.max(34, list.contentHeight + 8))
        padding: 4
        modal: false
        closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside
        background: Rectangle {
            color: S.light
            border.color: S.line
            radius: 5
        }
        contentItem: ListView {
            id: list
            clip: true
            spacing: 2
            model: root.options
            boundsBehavior: Flickable.StopAtBounds
            ScrollBar.vertical: ScrollBar { width: 7 }
            delegate: Pad {
                required property var modelData
                width: list.width - 8
                height: Math.round(29 * root.densityScale)
                label: modelData.label
                hint: modelData.hint || modelData.label
                alignLeft: true
                flat: true
                checked: root.value === modelData.value
                enabled: modelData.enabled !== false
                onClicked: {
                    root.chosen(modelData.value, modelData)
                    menu.close()
                }
            }
            Ink {
                visible: list.count === 0
                anchors.centerIn: parent
                text: "没有可用选项"
                color: S.dim
                font.pixelSize: 11
            }
        }
    }
}
