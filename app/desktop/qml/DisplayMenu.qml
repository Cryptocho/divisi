pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import "Style.js" as S

DockPopup {
    id: root
    required property var settings
    property int percent: 100
    property int density: 1
    width: 324; height: 231; padding: 15
    focus: true
    closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside
    function loadSettings() {
        const savedPercent = Number(settings.value('textPercent', 100))
        const savedDensity = Number(settings.value('density', 1))
        if (Number.isInteger(savedPercent) && savedPercent >= 85 && savedPercent <= 140) percent = savedPercent
        if (Number.isInteger(savedDensity) && savedDensity >= 0 && savedDensity <= 2) density = savedDensity
    }
    function apply(nextDensity, nextPercent) {
        const size = S.clamp(Math.round(nextPercent), 85, 140)
        if (density === nextDensity && percent === size) return
        // Bound Settings properties buffer writes even across sync(). Commit explicit
        // user actions directly, without writing default values on startup.
        if (density !== nextDensity) settings.setValue('density', nextDensity)
        if (percent !== size) settings.setValue('textPercent', size)
        settings.sync()
        density = nextDensity
        percent = size
    }
    function setPercent(n) { apply(density, n) }
    background: Rectangle { color: S.panel; radius: 6; border.color: '#515963' }
    Ink { font.pixelSize: 15; font.weight: Font.DemiBold; text: '显示设置' }
    Pad {
        x: parent.width - width; y: -3; flat: true; icon: 'close'; hint: '关闭显示设置'
        onClicked: root.close()
    }
    Ink { y: 40; text: '信息密度'; color: S.sub }
    Row {
        y: 66; spacing: 6
        Repeater {
            model: [['compact','紧凑'],['normal','标准'],['comfortable','宽松']]
            delegate: Pad {
                required property int index
                required property var modelData
                objectName: 'display.' + modelData[0]
                hint: '信息密度：' + label
                label: modelData[1]; width: 94; height: 31
                checked: root.density === index
                onClicked: root.apply(index, root.percent)
            }
        }
    }
    Ink { y: 114; height: 30; text: '文字大小'; color: S.sub }
    Row {
        anchors.right: parent.right; y: 114; spacing: 5
        Pad {
            objectName: 'display.minus'; icon: 'minus'; hint: '缩小文字 5%'
            width: 31; height: 30; enabled: root.percent > 85
            onClicked: root.setPercent(root.percent - 5)
        }
        Entry {
            objectName: 'display.scale'; base: S.recess; width: 68; height: 30
            value: String(root.percent); display: value + '%'; singleClick: true; numeric: true; tint: S.amber
            hint: '输入百分比，范围 85–140，回车确定'
            onCommit: text => {
                root.setPercent(Number(text))
                root.contentItem.forceActiveFocus()
            }
        }
        Pad {
            objectName: 'display.plus'; icon: 'plus'; hint: '放大文字 5%'
            width: 31; height: 30; enabled: root.percent < 140
            onClicked: root.setPercent(root.percent + 5)
        }
    }
    Rectangle { y: 162; width: parent.width; height: 1; color: S.line }
    Ink { y: 175; height: 27; text: '不影响时间线缩放'; color: S.dim; font.pixelSize: 12 }
    Pad {
        objectName: 'display.reset'; anchors.right: parent.right; y: 175; flat: true; icon: 'undo'; label: '恢复默认'
        onClicked: root.apply(1, 100)
    }
}
