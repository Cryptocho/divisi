pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import "DisplayProfiles.js" as Profiles
import "Style.js" as S

DockPopup {
    id: root
    objectName: 'display.menu'
    required property var settings
    required property var screen
    property int percent: 100
    property int density: 1
    property bool perScreen: false
    property bool settingsLoaded: false
    property string profileKey: ''
    width: 324; height: 292; padding: 15
    focus: true
    closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside
    function screenKey(value) {
        if (!value) return Qt.md5('divisi-display-profile-v1|fallback')
        const text = v => typeof v === 'string' ? v.trim() : ''
        const manufacturer = text(value.manufacturer), model = text(value.model)
        const serial = text(value.serialNumber), connector = text(value.name)
        const hardware = [manufacturer,model].filter(Boolean).join('|')
        const identity = serial ? 'hardware|' + hardware + '|' + serial
            : connector ? 'connector|' + connector
            : hardware ? 'hardware|' + hardware : 'fallback'
        return Qt.md5('divisi-display-profile-v1|' + identity).toLowerCase()
    }
    function globalValues() {
        const savedPercent = Number(settings.value('textPercent', 100))
        const savedDensity = Number(settings.value('density', 1))
        return {
            percent: Number.isInteger(savedPercent) && savedPercent >= 85 && savedPercent <= 140 ? savedPercent : 100,
            density: Number.isInteger(savedDensity) && savedDensity >= 0 && savedDensity <= 2 ? savedDensity : 1
        }
    }
    function profileStore() { return Profiles.normalize(settings.value('screenProfiles', '')) }
    function persistProfile(store) {
        const serialized = JSON.stringify(store)
        if (serialized === JSON.stringify(profileStore())) return
        settings.setValue('screenProfiles', serialized)
        settings.sync()
    }
    function activateScreenProfile(key) {
        const store = profileStore()
        let profile = Profiles.get(store,key)
        if (!profile) {
            const global = globalValues()
            const updated = Profiles.put(store,key,global.density,global.percent)
            settings.setValue('screenProfiles',JSON.stringify(updated))
            settings.sync()
            profile = Profiles.get(updated,key)
        }
        profileKey = key
        density = profile.density; percent = profile.percent
    }
    function loadSettings() {
        const global = globalValues()
        percent = global.percent; density = global.density
        const savedMode = settings.value('perScreen',false)
        perScreen = savedMode === true || savedMode === 1 || savedMode === 'true'
        profileKey = screenKey(screen)
        settingsLoaded = true
        if (perScreen) activateScreenProfile(profileKey)
    }
    function handleScreenChanged() {
        if (!settingsLoaded) return
        const next = screenKey(screen)
        if (next === profileKey) return
        profileKey = next
        if (perScreen) activateScreenProfile(next)
    }
    onScreenChanged: handleScreenChanged()
    function setPerScreen(enabled) {
        if (!settingsLoaded || enabled === perScreen) return
        const key = screenKey(screen)
        if (enabled) {
            const store = profileStore(), existing = Profiles.get(store,key)
            const global = globalValues()
            if (!existing) settings.setValue('screenProfiles',
                JSON.stringify(Profiles.put(store,key,global.density,global.percent)))
            settings.setValue('perScreen',true); settings.sync()
            perScreen = true; profileKey = key
            const profile = existing || global
            density = profile.density; percent = profile.percent
            return
        }
        settings.setValue('perScreen',false); settings.sync()
        perScreen = false; profileKey = key
        const global = globalValues()
        density = global.density; percent = global.percent
    }
    function apply(nextDensity, nextPercent) {
        const d = Math.max(0,Math.min(2,Math.round(nextDensity)))
        const size = S.clamp(Math.round(nextPercent),85,140)
        if (density === d && percent === size) return
        if (perScreen) {
            const store = profileStore()
            persistProfile(Profiles.put(store,profileKey,d,size))
        } else {
            if (density !== d) settings.setValue('density',d)
            if (percent !== size) settings.setValue('textPercent',size)
            settings.sync()
        }
        density = d; percent = size
    }
    function setPercent(n) { apply(density,n) }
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
        hint: root.perScreen ? '恢复当前屏幕的文字与密度默认值' : '恢复全局文字与密度默认值'
        onClicked: root.apply(1, 100)
    }
    Rectangle { y: 208; width: parent.width; height: 1; color: S.line }
    Pad {
        objectName: 'display.perScreen'
        x: 0; y: 214; width: 151; height: 29
        label: '按屏幕分别保存'; flat: true; checked: root.perScreen; accent: S.lilac
        hint: root.perScreen ? '关闭后立即恢复全局文字大小与信息密度'
                             : '开启后，每块屏幕可分别记忆文字大小与信息密度'
        onClicked: root.setPerScreen(!root.perScreen)
    }
    Ink {
        x: 157; y: 214; width: parent.width - x; height: 35
        text: root.perScreen ? '当前屏幕独立保存；关闭恢复全局设置。' : '默认使用全局显示设置。'
        wrapMode: Text.Wrap; font.pixelSize: 11; color: S.dim
    }
    Ink {
        x: 0; y: 245; width: parent.width; height: 16
        text: root.perScreen ? '更换屏幕后恢复该屏幕上次的显示配置。' : ''
        font.pixelSize: 10; color: S.dim
    }
}
