pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import QtQuick.Dialogs
import "Style.js" as S

DockPopup {
    id: root
    required property var studio
    required property var device
    required property color accent
    property bool second: false
    signal inspect(string key)
    readonly property string bank: second ? 'B' : 'A'
    readonly property string wave: second ? 'oscillator2_waveform' : 'waveform'
    readonly property string slotKey: second ? 'osc2_wavetable_index' : 'wavetable_index'
    readonly property string deviceId: device?.id || ''
    readonly property var slots: device?.asset_ids || []
    readonly property int currentSlot: device?.parameters?.[slotKey] ?? 0
    readonly property var assets: studio?.project?.assets || []
    readonly property var choices: {
        const bound = slots.map(id => S.byId(assets, id)).filter(Boolean)
        return bound.concat(assets.filter(a => !slots.includes(a.id) && a.frames >= 8 && a.frames <= 262144 && a.channels > 0))
    }
    property bool replace: false
    objectName: 'synth.wavetable'
    parent: Overlay.overlay
    width: Math.min(540, parent ? parent.width / scale - 24 : 540)
    height: Math.min(402, parent ? parent.height / scale - 24 : 402)
    x: parent ? (parent.width - width * scale) / 2 : 0
    y: parent ? (parent.height - height * scale) / 2 : 0
    padding: 14; focus: true; modal: true
    closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside
    onDeviceIdChanged: if (opened) close()
    onAboutToShow: { replace = false; list.positionViewAtBeginning() }
    background: Rectangle { color: S.panel; radius: 6; border.color: '#515963' }

    function bind(id) {
        if (!deviceId || device.kind !== 'synth') return
        const ops = []
        let slot = slots.indexOf(id)
        if (slot < 0) {
            if (replace && slots[currentSlot]) {
                // Replace in place: no reindexing of other slots, automation or bank B.
                slot = currentSlot
                ops.push({op:'device.asset.unbind', device_id:deviceId, asset_id:slots[slot]})
            } else slot = slots.length
            ops.push({op:'device.asset.bind', device_id:deviceId, asset_id:id, index:slot})
        }
        if (slot > 15) return
        if (currentSlot !== slot) ops.push({op:'parameter.set', target:deviceId + '/' + slotKey, unit:'index', value:slot})
        if (device.parameters?.[wave] !== 5) ops.push({op:'parameter.set', target:deviceId + '/' + wave, unit:'enum', value:5})
        inspect(slotKey)
        if (ops.length) studio.dispatchBatch(ops, '振荡器 ' + bank + ' · 选择波表', studio.revisionId, studio.branchName)
        close()
    }

    Ink { height: 25; font.pixelSize: 15; text: '振荡器 ' + root.bank + '   /   波表     ' + root.slots.length + ' / 16' }
    Pad {
        objectName: 'synth.wavetable.import'
        anchors.right: parent.right; anchors.rightMargin: 40
        pixels: 12; label: '导入到新槽'
        enabled: root.slots.length < 16 && !!root.deviceId
        hint: '将单周期音频追加到槽表，完成后在列表中选用'
        onClicked: {
            file.head = root.studio.revisionId
            file.branch = root.studio.branchName
            file.deviceId = root.deviceId
            file.index = root.slots.length
            file.open()
        }
    }
    FileDialog {
        id: file
        objectName: 'synth.wavetable.fileDialog'
        property string head
        property string branch
        property string deviceId
        property int index
        title: '导入单周期波表'
        fileMode: FileDialog.OpenFile
        nameFilters: ['音频文件 (*.wav *.wave *.aif *.aiff *.flac)', '所有文件 (*)']
        onAccepted: {
            if (root.deviceId !== deviceId || !root.opened) return
            root.studio.importWavetableAsset(selectedFile.toString(), branch, head, deviceId, index)
        }
    }
    Pad {
        anchors.right: parent.right; flat: true; icon: 'close'; hint: '关闭波表选择'
        onClicked: root.close()
    }
    Ink {
        y: 32; height: 28; width: parent.width; font.pixelSize: 12; color: S.sub
        text: '整段素材作为单周期，立体声混为单声道。支持 8 至 262144 帧。'
    }
    ListView {
        id: list
        y: 66; width: parent.width; height: parent.height - y - 54
        clip: true; spacing: 2; model: root.choices
        ScrollBar.vertical: ScrollBar { width: 7 }
        delegate: Rectangle {
            id: item
            required property var modelData
            readonly property int slot: root.slots.indexOf(modelData.id)
            readonly property bool selected: slot === root.currentSlot
            readonly property string title: modelData.id
            objectName: 'synth.wavetable.' + modelData.id
            width: list.width - 9; height: 44; radius: 4
            enabled: slot >= 0 || root.slots.length < 16 || root.replace
            opacity: enabled ? 1 : 0.45
            color: selected ? Qt.alpha(root.accent, 0.15) : area.containsMouse ? S.hover : S.light
            border.color: activeFocus ? S.amber : 'transparent'
            activeFocusOnTab: enabled
            Accessible.role: Accessible.Button
            Accessible.name: title + '，' + modelData.frames + ' 帧'
            Keys.onReturnPressed: root.bind(modelData.id)
            Keys.onEnterPressed: root.bind(modelData.id)
            Ink {
                width: 74; height: parent.height; horizontalAlignment: Text.AlignHCenter
                font.pixelSize: 12; color: item.slot < 0 ? S.sub : root.accent
                text: item.slot < 0 ? (root.replace ? '替换' : '+ 绑定') : '槽 ' + S.pad(item.slot + 1)
            }
            Ink { x: 76; y: 1; height: 20; width: parent.width - x - 6; text: item.title }
            Ink {
                x: 76; y: 21; height: 20; width: parent.width - x - 6; font.pixelSize: 11; color: S.sub
                text: item.modelData.frames + ' 帧   ·   ' + item.modelData.channels + ' 声道   ·   ' + item.modelData.sample_rate + ' Hz'
            }
            MouseArea {
                id: area
                anchors.fill: parent; cursorShape: Qt.PointingHandCursor; hoverEnabled: true
                onClicked: root.bind(item.modelData.id)
                ToolTip.visible: containsMouse; ToolTip.delay: 450
                ToolTip.text: item.Accessible.name
            }
        }
    }
    Ink {
        anchors.centerIn: list; visible: !root.choices.length
        text: '没有可用波表，请先导入单周期音频。'; color: S.sub
    }
    Pad {
        id: overwrite
        y: parent.height - height; pixels: 12
        objectName: 'synth.wavetable.replace'
        enabled: !!root.slots[root.currentSlot]; checked: root.replace; accent: S.amber
        label: '替换槽 ' + S.pad(root.currentSlot + 1)
        hint: '启用后，选择新素材将替换当前槽。A、B 和自动化均使用同一槽表。'
        onClicked: root.replace = !root.replace
    }
    Ink {
        x: overwrite.width + 12; y: overwrite.y; width: parent.width - x; height: overwrite.height
        font.pixelSize: 12; color: root.replace ? S.amber : S.sub
        text: root.replace ? '替换会影响两组振荡器及该槽的自动化。'
                           : (root.slots.length >= 16 ? '槽已满。选中旧槽后可启用替换。' : '两组共用，选择新素材将追加到槽表。')
    }
}
