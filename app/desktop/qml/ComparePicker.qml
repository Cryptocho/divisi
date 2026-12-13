pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import "Style.js" as S

Pad {
    id: picker
    required property string roleName
    required property var options
    required property var choice
    signal picked(var option)

    readonly property int selectedIndex: choice ? options.findIndex(o => o.key === choice.key) : -1
    readonly property bool unavailable: !!choice && selectedIndex < 0
    implicitHeight: 54
    accent: S.lilac
    checked: menu.visible
    enabled: options.length > 0
    Accessible.name: roleName + '，' + name.text + '，' + detail.text
    onClicked: menu.open()
    Keys.onDownPressed: menu.open()
    onVisibleChanged: if (!visible) menu.close()
    onEnabledChanged: if (!enabled) menu.close()

    Ink {
        id: name
        x: 12; y: 4; width: picker.width - 44; height: (picker.height - 6) / 2
        text: picker.choice?.name || (picker.options.length ? '选择分支、版本或暂存' : '暂无可选版本')
        color: picker.choice ? S.ink : S.sub
        font.weight: Font.DemiBold
    }
    Ink {
        id: detail
        x: name.x; y: name.y + name.height; height: name.height; width: name.width
        text: (picker.unavailable ? '列表已更新，需重选   ' : '') + (picker.choice?.detail || '展开列表选择')
        color: picker.unavailable ? S.amber : S.sub
        font.pixelSize: 12
    }
    Glyph {
        anchors.right: parent.right; anchors.rightMargin: 10; anchors.verticalCenter: parent.verticalCenter
        icon: menu.visible ? 'up' : 'down'; tint: picker.foreground; width: 15
    }
    DockPopup {
        id: menu
        parent: picker
        width: Math.max(390, picker.width)
        height: Math.min(404, picker.options.length * 54 + 12,
                         (hostWindow?.height ?? 700) / scale - 30)
        y: picker.height + 3
        padding: 6; margins: 6; focus: true
        closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside
        background: Rectangle { color: S.panel; border.color: S.hover; radius: 5 }
        onOpened: {
            list.currentIndex = Math.max(0, picker.selectedIndex)
            list.positionViewAtIndex(list.currentIndex, ListView.Contain)
            list.forceActiveFocus()
        }
        function choose(index: int) {
            const item = picker.options[index]
            if (!item || !picker.visible || !picker.enabled) return
            close()
            picker.picked(item)
        }
        contentItem: ListView {
            id: list
            model: menu.visible ? picker.options : []
            clip: true; boundsBehavior: Flickable.StopAtBounds
            keyNavigationEnabled: true
            Keys.onReturnPressed: menu.choose(currentIndex)
            Keys.onEnterPressed: menu.choose(currentIndex)
            ScrollBar.vertical: ScrollBar { width: 8 }
            delegate: Rectangle {
                id: row
                required property var modelData
                required property int index
                readonly property bool chosen: index === picker.selectedIndex
                objectName: picker.objectName + '.option.' + index
                width: list.width - 8; height: 54; radius: 3
                color: mouse.containsMouse ? S.hover : ListView.isCurrentItem ? S.light : 'transparent'
                border.color: ListView.isCurrentItem ? S.lilac : 'transparent'
                Accessible.role: Accessible.ListItem
                Accessible.name: modelData.name + '，' + modelData.detail
                Accessible.onPressAction: menu.choose(index)
                Ink {
                    x: 10; y: 4; width: row.width - 44; height: 24
                    text: row.modelData.name; color: row.chosen ? S.lilac : S.ink
                    elide: Text.ElideMiddle
                }
                Ink {
                    x: 10; y: 28; width: row.width - 44; height: 22
                    text: row.modelData.detail; font.pixelSize: 12; color: S.sub
                }
                Glyph {
                    visible: row.chosen; icon: 'check'; tint: S.lilac
                    anchors.right: parent.right; anchors.rightMargin: 10; anchors.verticalCenter: parent.verticalCenter
                }
                MouseArea {
                    id: mouse
                    anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                    onClicked: menu.choose(row.index)
                }
            }
        }
    }
}
