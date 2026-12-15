pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import "Style.js" as S

Rectangle {
    id: root
    required property var studio
    required property var track
    required property var devices
    required property var device
    required property color accent
    required property int heading
    required property real densityScale
    readonly property int selectedIndex: devices.findIndex(d => d.id === device?.id)
    readonly property bool canAddInstrument: track?.kind === 'instrument' &&
        !devices.some(d => S.instrument(d.kind) || (d.kind === 'external' && d.external?.role === 'instrument'))
    readonly property var available: Object.keys(studio.deviceCatalog).filter(k => canAddInstrument || !S.instrument(k)).sort()
    required property bool missingDevice
    required property bool frozenSource
    required property bool readOnlyRecovery
    signal choose(string id)
    signal addKind(string kind)
    signal requestRemoval(string id, string kind)
    required property bool presetsAvailable
    signal showPresets()
    signal routing()
    color: '#1e2228'
    clip: true
    function openCatalog() { if (track && !frozenSource && !readOnlyRecovery) addMenu.open() }
    function move(delta) {
        if (!device || !track || frozenSource || readOnlyRecovery || missingDevice || selectedIndex < 0) return
        const index = selectedIndex + delta
        if (index < 0 || index >= devices.length) return
        choose(device.id)
        studio.dispatchOperation('device.chain.move',{track_id:track.id, device_id:device.id, index:index})
    }
    Row {
        x: 10; height: root.heading; spacing: 6
        Glyph { icon: 'route'; tint: root.accent; width: 16; anchors.verticalCenter: parent.verticalCenter }
        Ink { text: '设备链'; height: parent.height; color: S.sub; font.pixelSize: 12 }
        Ink { text: S.pad(root.devices.length); color: S.dim; height: parent.height; numeric: true; font.pixelSize: 11 }
    }
    Pad {
        objectName: 'chain.add'; icon: 'plus'; hint: '添加设备'; enabled: !!root.track && !root.frozenSource && !root.readOnlyRecovery
        flat: true; width: 26; height: Math.min(root.heading,26)
        x: parent.width - width - 6; y: (root.heading - height)/2
        onClicked: root.openCatalog()
    }
    DockPopup {
        id: addMenu
        x: 4; y: root.heading
        width: 204; height: Math.min(320, Math.max(160, root.available.length * 29 + 16))
        padding: 6; margins: 8; focus: true
        background: Rectangle { color: S.panel; border.color: S.line; radius: 5 }
        contentItem: ListView {
            model: root.available; clip: true; spacing: 1
            ScrollBar.vertical: ScrollBar { width: 7 }
            delegate: Pad {
                required property string modelData
                objectName: 'chain.insert:' + modelData
                width: ListView.view.width - 7; height: 28; flat: true; alignLeft: true
                icon: S.instrument(modelData) ? 'keys' : 'rack'
                label: S.deviceName(modelData); hint: '添加 ' + modelData
                onClicked: { addMenu.close(); root.addKind(modelData) }
            }
        }
    }
    ListView {
        id: list
        x: 6; y: root.heading
        width: parent.width - 12; height: Math.max(0,buttons.y - y - 2)
        clip: true; spacing: 2; model: root.devices; currentIndex: root.selectedIndex
        highlightMoveDuration: 0; highlightResizeDuration: 0
        ScrollBar.vertical: ScrollBar { width: 6 }
        delegate: Pad {
            required property var modelData
            required property int index
            objectName: 'chain.device:' + modelData.id
            width: list.width; height: root.height < 185 ? 25 : Math.round(35 * root.densityScale)
            checked: index === root.selectedIndex; flat: true; accent: root.accent
            hint: modelData.kind === 'external'
                ? [modelData.external?.format || '插件',modelData.external?.class_id || modelData.id,
                   modelData.external?.version || ''].filter(Boolean).join(' · ')
                : modelData.id
            onClicked: root.choose(modelData.id)
            Ink {
                x: 7; height: parent.height; width: parent.width - (parent.checked ? 24 : 11); color: parent.foreground
                text: S.pad(parent.index + 1) + '   ' +
                    (parent.modelData.kind === 'external' ? '缺失插件' : S.deviceName(parent.modelData.kind))
                font.pixelSize: root.width < 170 ? 12 : 13
                elide: Text.ElideRight
            }
            Glyph {
                visible: parent.checked; icon: 'right'; width: 13; tint: root.accent
                anchors.right: parent.right; anchors.rightMargin: 5; anchors.verticalCenter: parent.verticalCenter
            }
            Ink {
                visible: parent.modelData.kind === 'external'
                anchors.right: parent.right; anchors.rightMargin: parent.checked ? 20 : 4
                height: parent.height; color: S.red; text: '缺失'; font.pixelSize: 10
            }
        }
    }
    Row {
        id: buttons
        anchors.horizontalCenter: parent.horizontalCenter
        y: root.height - height - 4; spacing: 2
        component Tool: Pad { width: Math.min(31, Math.floor((root.width - 54)/4)); height: 24; glyphSize: 15; flat: true }
        Tool { objectName: 'chain.up'; icon: 'up'; enabled: root.selectedIndex > 0 && !root.missingDevice && !root.frozenSource && !root.readOnlyRecovery; hint: root.missingDevice ? '缺失插件保留原位，不会移动' : root.readOnlyRecovery ? '只读恢复状态，不可编辑工程' : '上移设备'; onClicked: root.move(-1) }
        Tool { objectName: 'chain.down'; icon: 'down'; enabled: root.selectedIndex >= 0 && root.selectedIndex + 1 < root.devices.length && !root.missingDevice && !root.frozenSource && !root.readOnlyRecovery; hint: root.missingDevice ? '缺失插件保留原位，不会移动' : root.readOnlyRecovery ? '只读恢复状态，不可编辑工程' : '下移设备'; onClicked: root.move(1) }
        Tool { objectName: 'chain.route'; icon: 'route'; enabled: !!root.track && !root.frozenSource && !root.readOnlyRecovery; hint: '路由、发送与侧链'; onClicked: root.routing() }
        Tool { objectName: 'chain.presets'; label: '预设'; width: 38; pixels: 12; enabled: root.presetsAvailable && !root.frozenSource && !root.readOnlyRecovery; hint: '浏览、保存与恢复设备预设'; onClicked: root.showPresets() }
        Tool { objectName: 'chain.remove'; icon: 'delete'; enabled: !!root.device && !root.missingDevice && !root.frozenSource && !root.readOnlyRecovery; hint: root.missingDevice ? '缺失插件保留原位，不会移除' : root.readOnlyRecovery ? '只读恢复状态，不可编辑工程' : '移除设备…'; onClicked: root.requestRemoval(root.device.id,root.device.kind) }
    }
}
