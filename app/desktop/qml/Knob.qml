import QtQuick
import QtQuick.Controls
import "Style.js" as S

Item {
    id: root
    required property var studio
    required property var device
    required property var spec
    required property color accent
    property bool selected: false
    readonly property string address: device?.id && spec?.key ? device.id + '/' + spec.key : ''
    readonly property bool writable: !!address && !!studio && !spec?.read_only && !spec?.readOnly
    readonly property bool automationWrite: studio?.automationWriteArmed &&
        studio.automationWriteTarget === address
    readonly property real baseValue: S.parameterBase(device?.parameters,spec) ?? 0
    readonly property bool pitched: spec?.key === 'cutoff'
    readonly property bool logarithmic: spec?.min > 0 && (pitched || spec.mapping === 'logarithmic')
    readonly property bool stepped: ['discrete','toggle'].includes(spec?.value_type || spec?.valueType)
                                    || ['enum','voices','bool'].includes(spec?.unit)
    opacity: address ? 1 : 0
    readonly property var automatedValue: studio.parameterReadouts[address]?.automation
    readonly property real value: dragging || pending ? preview :
        automationWrite && Number.isFinite(automatedValue) ? Number(automatedValue) : baseValue
    readonly property real fraction: fractionOf(value)
    readonly property string caption: (spec?.name || spec?.key || '').replace(/^Envelope /, 'Env ').replace(/^Oscillator /, 'Osc ')
                                      .replace(/ waveform$/, ' 波形').replace('Pitch envelope', 'Pitch Env').replace('Sub octave offset', 'Sub Octave')
    readonly property var displayNames: device?.kind === 'filter' && spec?.key === 'mode' ? ['低通 12', '高通', '带通', '陷波', '低通 24']
                                      : device?.kind === 'synth' && spec?.key?.endsWith('waveform') ? ['正弦波', '三角波', '锯齿波', '方波', '噪声']
                                      : spec?.value_type === 'toggle' ? ['关', '开'] : []
    property real preview: 0
    property bool dragging: false
    property bool pending: false
    signal inspected()
    activeFocusOnTab: writable
    objectName: 'dial:' + address
    Accessible.role: Accessible.Dial
    Accessible.name: caption + ' ' + S.fmt(value, spec?.unit)

    function fractionOf(v) {
        if (!spec || spec.max <= spec.min || !Number.isFinite(v)) return 0
        return S.clamp(logarithmic ? Math.log(v / spec.min) / Math.log(spec.max / spec.min)
                                  : (v - spec.min) / (spec.max - spec.min), 0, 1)
    }
    function rounded(v) {
        return S.clamp(stepped ? Math.round(v) : v, spec.min, spec.max)
    }
    function begin() {
        if (!writable || dragging) return
        forceActiveFocus()
        inspected()
        preview = value
        pending = false
        dragging = true
        studio.beginParameterGesture(device.id, spec.key, preview)
    }
    function moveTo(v) {
        if (!dragging || !writable || !Number.isFinite(v)) return
        preview = rounded(v)
        studio.previewParameterGesture(preview)
    }
    function finish(cancelled) {
        if (!dragging) return
        const automationWrite = !!studio && studio.automationWriteArmed &&
            studio.automationWriteTarget === address
        pending = !cancelled && !automationWrite && preview !== baseValue
        dragging = false
        if (!studio) return
        if (cancelled || (!pending && !automationWrite)) studio.cancelParameterGesture()
        else studio.endParameterGesture()
        if (pending) settle.restart()
    }
    function setValue(v) { begin(); moveTo(v); finish(false) }
    function step(direction, fine) {
        const delta = stepped ? 1 : pitched ? (fine ? 1 : 100) : (spec.max - spec.min) / (fine ? 1000 : 100)
        setValue(value + direction * delta)
    }
    Keys.onEscapePressed: finish(true)
    Keys.onUpPressed: event => step(1, event.modifiers & Qt.ShiftModifier)
    Keys.onDownPressed: event => step(-1, event.modifiers & Qt.ShiftModifier)
    Keys.onReturnPressed: number.edit()
    Keys.onEnterPressed: number.edit()
    onBaseValueChanged: if (!dragging) pending = false
    onAddressChanged: { pending = false; if (dragging) finish(true) }
    onVisibleChanged: if (!visible) finish(true)
    onActiveFocusChanged: if (!activeFocus && dragging) finish(true)
    Component.onDestruction: if (dragging && studio) finish(true)
    Timer { id: settle; interval: 1100; onTriggered: root.pending = false }

    Ink {
        anchors.top: parent.top
        width: parent.width
        height: 22
        horizontalAlignment: Text.AlignHCenter
        color: root.selected || root.dragging ? root.accent : S.sub
        font.pixelSize: 12
        text: root.caption
    }
    Item {
        id: wheel
        width: Math.min(root.width - 4, root.height - 48, 82)
        height: width
        anchors.centerIn: parent
        Canvas {
            id: dial
            anchors.fill: parent
            property real turn: root.fraction
            property color stroke: root.accent
            onTurnChanged: requestPaint()
            onStrokeChanged: requestPaint()
            onPaint: {
                const c = getContext('2d')
                c.reset()
                const r = width / 2
                const start = Math.PI * 0.75, range = Math.PI * 1.5
                c.lineWidth = 1
                for (let i = 0; i <= 20; ++i) {
                    const a = start + i * range / 20
                    c.strokeStyle = i % 5 === 0 ? S.sub : '#515965'
                    c.beginPath()
                    c.moveTo(r + (r - 1) * Math.cos(a), r + (r - 1) * Math.sin(a))
                    const len = i % 5 === 0 ? 5 : 3
                    c.lineTo(r + (r - len) * Math.cos(a), r + (r - len) * Math.sin(a))
                    c.stroke()
                }
                function ring(amount, color) {
                    c.strokeStyle = color
                    c.lineWidth = 3
                    c.lineCap = 'round'
                    c.beginPath()
                    c.arc(r, r, r - 7.5, start, start + amount * range)
                    c.stroke()
                }
                ring(1, '#101317')
                if (turn > 0) ring(turn, stroke)
            }
        }
        Rectangle {
            anchors.centerIn: parent
            width: parent.width - 22; height: width; radius: width / 2
            border.color: S.edge; border.width: 2
            gradient: Gradient {
                GradientStop { position: 0; color: '#626a75' }
                GradientStop { position: 0.1; color: '#424851' }
                GradientStop { position: 0.84; color: '#292e36' }
                GradientStop { position: 1; color: '#181a1e' }
            }
            Item {
                anchors.fill: parent
                rotation: -135 + root.fraction * 270
                Rectangle {
                    y: 3; width: 3; height: Math.max(6, parent.height * 0.26)
                    anchors.horizontalCenter: parent.horizontalCenter
                    radius: 1; color: root.dragging || root.activeFocus ? root.accent : S.ink
                }
            }
        }
    }
    MouseArea {
        id: mouse
        anchors.fill: parent
        anchors.bottomMargin: number.height
        enabled: root.writable
        cursorShape: Qt.SizeVerCursor
        hoverEnabled: true
        preventStealing: true
        property real startY
        property real initial
        property real previousY
        property bool fineMode
        onPressed: event => {
            startY = event.y
            previousY = startY
            fineMode = !!(event.modifiers & Qt.ShiftModifier)
            root.begin()
            initial = root.value
        }
        onPositionChanged: event => {
            if (!root.dragging) return
            const fine = !!(event.modifiers & Qt.ShiftModifier)
            if (fine !== fineMode) {
                initial = root.value
                startY = previousY
                fineMode = fine
            }
            previousY = event.y
            const delta = startY - event.y
            if (root.pitched) {
                // Above 4 kHz, 1 px = 100 Hz (Shift: 1 Hz). Below, give the bass band more room.
                const origin = initial >= 4000 ? initial / 100 - 40 : 40 * Math.log(initial / 4000)
                const x = origin + delta
                root.moveTo(fine ? initial + delta : Math.round(x >= 0 ? 4000 + x * 100 : 4000 * Math.exp(x / 40)))
            } else {
                const t = root.fractionOf(initial) + delta / (fine ? 1800 : 180)
                root.moveTo(root.logarithmic ? root.spec.min * Math.pow(root.spec.max / root.spec.min, t)
                                             : root.spec.min + (root.spec.max - root.spec.min) * t)
            }
        }
        onReleased: root.finish(false)
        onCanceled: root.finish(true)
        ToolTip.visible: containsMouse && !pressed
        ToolTip.delay: 600
        ToolTip.text: root.caption + '   ·   上下拖动   Shift 微调   Esc 取消'
    }
    Entry {
        id: number
        objectName: 'dialValue:' + root.address
        width: parent.width - 4
        anchors.horizontalCenter: parent.horizontalCenter
        anchors.bottom: parent.bottom
        readonly property real factor: root.spec?.unit === '%' ? 100 : 1
        value: String(root.value * factor)
        display: root.displayNames[root.value] ?? S.fmt(root.value, root.spec?.unit === 'enum' ? '' : root.spec?.unit)
        numeric: true; singleClick: true; pixels: 12
        tint: root.selected || root.dragging ? root.accent : S.ink
        base: root.selected || root.activeFocus ? S.recess : 'transparent'
        enabled: root.writable
        hint: root.automationWrite ? '输入此播放位置的自动化值，回车录制' : '输入基础值，回车提交'
        onCommit: text => root.setValue(Number(text) / factor)
    }
}
