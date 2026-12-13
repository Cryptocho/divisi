pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Window
import "Style.js" as S

Item {
    id: root
    property real densityScale: 1
    property int baseNote: 48
    property bool notesEnabled: false
    property bool captureEnabled: false
    readonly property var hostWindow: Window.window
    readonly property bool keyboardActive: captureEnabled && visible && keyFocus.activeFocus && !!hostWindow?.active
    signal noteOn(int pitch, int velocity)
    signal noteOff(int pitch)
    signal releaseRequested()

    readonly property var whiteNotes: [0, 2, 4, 5, 7, 9, 11, 12, 14, 16, 17, 19, 21, 23]
    readonly property var blackKeys: [
        { note: 1, white: 0 }, { note: 3, white: 1 },
        { note: 6, white: 3 }, { note: 8, white: 4 }, { note: 10, white: 5 },
        { note: 13, white: 7 }, { note: 15, white: 8 },
        { note: 18, white: 10 }, { note: 20, white: 11 }, { note: 22, white: 12 }
    ]
    readonly property var keyNotes: {
        const m = {}
        m[Qt.Key_Z] = 0; m[Qt.Key_S] = 1; m[Qt.Key_X] = 2; m[Qt.Key_D] = 3
        m[Qt.Key_C] = 4; m[Qt.Key_V] = 5; m[Qt.Key_G] = 6; m[Qt.Key_B] = 7
        m[Qt.Key_H] = 8; m[Qt.Key_N] = 9; m[Qt.Key_J] = 10; m[Qt.Key_M] = 11
        m[Qt.Key_Q] = 12; m[Qt.Key_2] = 13; m[Qt.Key_W] = 14; m[Qt.Key_3] = 15
        m[Qt.Key_E] = 16; m[Qt.Key_R] = 17; m[Qt.Key_5] = 18; m[Qt.Key_T] = 19
        m[Qt.Key_6] = 20; m[Qt.Key_Y] = 21; m[Qt.Key_7] = 22; m[Qt.Key_U] = 23
        return m
    }
    property var heldSources: ({})

    function startNote(source, semitone) {
        if (!notesEnabled || heldSources[source] !== undefined) return
        const pitch = baseNote + semitone
        let alreadyHeld = false
        for (const key in heldSources) {
            if (heldSources[key] === pitch) { alreadyHeld = true; break }
        }
        const nextHeld = Object.assign({}, heldSources)
        nextHeld[source] = pitch
        heldSources = nextHeld
        if (!alreadyHeld) noteOn(pitch, 100)
    }
    function endNote(source) {
        if (heldSources[source] === undefined) return
        const pitch = heldSources[source]
        const nextHeld = Object.assign({}, heldSources)
        delete nextHeld[source]
        heldSources = nextHeld
        for (const key in heldSources)
            if (heldSources[key] === pitch) return
        noteOff(pitch)
    }
    function releaseAll() {
        heldSources = ({})
        releaseRequested()
    }
    function resetCapture() {
        if (captureEnabled) {
            captureEnabled = false
            return
        }
        releaseAll()
    }
    function pitchForKey(key) {
        const semitone = keyNotes[key]
        return semitone === undefined ? -1 : semitone
    }
    function noteName(pitch) {
        const names = ['C', 'C♯', 'D', 'D♯', 'E', 'F', 'F♯', 'G', 'G♯', 'A', 'A♯', 'B']
        return names[pitch % 12] + (Math.floor(pitch / 12) - 1)
    }
    function pitchHeld(semitone) {
        const pitch = baseNote + semitone
        for (const source in heldSources)
            if (heldSources[source] === pitch) return true
        return false
    }
    onBaseNoteChanged: if (Object.keys(heldSources).length) releaseAll()

    onNotesEnabledChanged: if (!notesEnabled) resetCapture()
    onVisibleChanged: if (!visible) resetCapture()
    onCaptureEnabledChanged: {
        if (!captureEnabled) releaseAll()
        else Qt.callLater(() => { if (root.captureEnabled && root.visible) keyFocus.forceActiveFocus() })
    }
    Connections {
        target: root.hostWindow
        function onActiveChanged() {
            if (!root.hostWindow?.active) root.resetCapture()
        }
    }

    FocusScope {
        id: keyFocus
        objectName: 'performance.keyboard.focus'
        anchors.fill: parent
        focus: root.captureEnabled
        activeFocusOnTab: true
        Keys.priority: Keys.AfterItem
        onActiveFocusChanged: if (!activeFocus && root.captureEnabled) root.resetCapture()
        Keys.onPressed: event => {
            if (!root.keyboardActive) return
            if (event.key === Qt.Key_Escape) {
                root.resetCapture()
                event.accepted = true
                return
            }
            if (event.modifiers & (Qt.ControlModifier | Qt.AltModifier | Qt.MetaModifier)) {
                event.accepted = true
                return
            }
            const semitone = root.pitchForKey(event.key)
            if (semitone >= 0 && !event.isAutoRepeat) root.startNote("key:" + event.key, semitone)
            event.accepted = true
        }
        Keys.onReleased: event => {
            if (!root.keyboardActive) return
            if (event.key === Qt.Key_Escape) { event.accepted = true; return }
            const semitone = root.pitchForKey(event.key)
            if (semitone >= 0 && !event.isAutoRepeat) {
                root.endNote("key:" + event.key)
                event.accepted = true
                return
            }
            event.accepted = true
        }
        Repeater {
            model: root.whiteNotes
            delegate: Rectangle {
                id: whiteKey
                objectName: 'performance.keyboard.white.' + (root.baseNote + whiteKey.modelData)
                required property int modelData
                required property int index
                x: index * root.width / 14
                width: root.width / 14
                height: root.height
                radius: 0
                color: root.pitchHeld(whiteKey.modelData) ? '#ffd166'
                       : whiteMouse.containsMouse ? '#e2ded3' : '#f4f2eb'
                border.width: 1
                border.color: '#a6a39b'
                z: 0
                Ink {
                    anchors.left: parent.left; anchors.bottom: parent.bottom
                    anchors.leftMargin: 4; anchors.bottomMargin: 3
                    width: parent.width - 8; height: 15
                    text: whiteKey.modelData % 12 === 0 ? root.noteName(root.baseNote + whiteKey.modelData) : ''
                    color: '#4b4d50'; font.pixelSize: 10; numeric: true
                }
                MouseArea {
                    id: whiteMouse
                    objectName: 'performance.keyboard.mouse.white.' + (root.baseNote + whiteKey.modelData)
                    anchors.fill: parent
                    hoverEnabled: true
                    preventStealing: true
                    enabled: root.notesEnabled
                    cursorShape: enabled ? Qt.PointingHandCursor : Qt.ArrowCursor
                    onPressed: {
                        if (root.captureEnabled) keyFocus.forceActiveFocus()
                        root.startNote('mouse:' + whiteKey.modelData, whiteKey.modelData)
                    }
                    onReleased: root.endNote('mouse:' + whiteKey.modelData)
                    onCanceled: root.endNote('mouse:' + whiteKey.modelData)
                }
            }
        }
        Repeater {
            model: root.blackKeys
            delegate: Rectangle {
                id: blackKey
                objectName: 'performance.keyboard.black.' + (root.baseNote + blackKey.modelData.note)
                required property var modelData
                x: ((Math.floor(blackKey.modelData.note / 12) * 7 + blackKey.modelData.white % 7 + 0.64) * root.width / 14)
                width: root.width / 14 * 0.58
                height: root.height * 0.59
                radius: 0
                color: root.pitchHeld(blackKey.modelData.note) ? '#ff995e'
                       : blackMouse.containsMouse ? '#3a3d43' : '#202328'
                border.width: 1
                border.color: '#07080a'
                z: 2
                MouseArea {
                    id: blackMouse
                    objectName: 'performance.keyboard.mouse.black.' + (root.baseNote + blackKey.modelData.note)
                    anchors.fill: parent
                    hoverEnabled: true
                    preventStealing: true
                    enabled: root.notesEnabled
                    cursorShape: enabled ? Qt.PointingHandCursor : Qt.ArrowCursor
                    onPressed: {
                        if (root.captureEnabled) keyFocus.forceActiveFocus()
                        root.startNote('mouse:' + blackKey.modelData.note, blackKey.modelData.note)
                    }
                    onReleased: root.endNote('mouse:' + blackKey.modelData.note)
                    onCanceled: root.endNote('mouse:' + blackKey.modelData.note)
                }
            }
        }
        Rectangle {
            anchors.fill: parent
            visible: !root.notesEnabled
            color: '#aa171a20'
            z: 3
            Ink {
                anchors.centerIn: parent
                width: parent.width - 20; height: 22
                text: '连接音频并选择乐器轨道即可演奏'
                horizontalAlignment: Text.AlignHCenter
                color: S.sub; font.pixelSize: 12
            }
        }
    }
}
