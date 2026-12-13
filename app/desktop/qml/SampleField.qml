import QtQuick
import QtQuick.Controls
import "Style.js" as S

// Pads are structural edits, not automatable parameters. Keep the drag local
// and publish just the final value. Source frames deliberately aren't QML ints.
Rectangle {
    id: field
    required property string caption
    required property string fieldKey
    required property string contextKey
    required property real value
    required property real minimum
    required property real maximum
    property string unit: ''
    property string help: ''
    property real factor: 1
    property int decimals: 0
    property real step: 1
    property color accent: S.amber
    readonly property bool stacked: height >= 43
    readonly property real shown: dragging ? draft : value * factor
    readonly property real smallest: minimum * factor
    readonly property real largest: maximum * factor
    property bool dragging: false
    property real draft: 0
    property real origin: 0
    property string editContext: ''
    signal edited(real physical)
    signal invalid(string message)
    objectName: 'sample.' + fieldKey
    color: dragging || header.containsMouse ? S.light : S.recess
    opacity: enabled ? 1 : 0.48
    radius: 3
    border.width: activeFocus ? 1 : 0
    border.color: accent
    activeFocusOnTab: enabled
    Accessible.role: Accessible.SpinBox
    Accessible.name: caption + ' ' + shown + ' ' + unit
    function rounded(v) { return Number(v.toFixed(decimals)) }
    function submit(v) {
        if (!Number.isFinite(v) || v < smallest || v > largest || (!decimals && !Number.isSafeInteger(v))) {
            invalid(caption + '：' + smallest + ' – ' + largest + ' ' + unit)
            return
        }
        if (v !== value * factor) edited(v / factor)
    }
    function nudge(direction) {
        submit(rounded(S.clamp(value * factor + direction * step, smallest, largest)))
    }
    onContextKeyChanged: {
        dragging = false
        if (entry?.editing) forceActiveFocus()
    }
    onActiveFocusChanged: if (!activeFocus) dragging = false
    onVisibleChanged: if (!visible) dragging = false
    Keys.onEscapePressed: dragging = false
    Keys.onUpPressed: event => { if (!event.isAutoRepeat) nudge(1) }
    Keys.onDownPressed: event => { if (!event.isAutoRepeat) nudge(-1) }
    Keys.onReturnPressed: entry.edit()
    Keys.onEnterPressed: entry.edit()
    Ink {
        id: label
        x: 6
        width: field.stacked ? field.width - 12 : implicitWidth
        height: field.stacked ? Math.round(field.height * 0.44) : field.height
        text: field.caption + (field.stacked && field.unit ? '  ·  ' + field.unit : '')
        font.pixelSize: 12
        color: field.dragging ? field.accent : S.sub
    }
    MouseArea {
        id: header
        width: field.stacked ? field.width : label.width + 8
        height: label.height
        hoverEnabled: true
        cursorShape: Qt.SizeVerCursor
        preventStealing: true
        property real initialY
        property real previousY
        property bool fine
        onPressed: event => {
            field.forceActiveFocus()
            initialY = event.y
            previousY = initialY
            fine = !!(event.modifiers & Qt.ShiftModifier)
            field.origin = field.value * field.factor
            field.draft = field.origin
            field.dragging = true
        }
        onPositionChanged: event => {
            if (!field.dragging) return
            const precise = !!(event.modifiers & Qt.ShiftModifier)
            if (fine !== precise) {
                initialY = previousY
                field.origin = field.draft
                fine = precise
            }
            previousY = event.y
            const delta = initialY - event.y
            const speed = fine ? field.step : Math.max(field.step, (field.largest - field.smallest) / 240)
            const next = field.unit === 'ms' && !fine
                 ? (field.origin + 10) * Math.exp(delta * 0.045) - 10 : field.origin + delta * speed
            if (delta !== 0) field.draft = field.rounded(S.clamp(next, field.smallest, field.largest))
            else field.draft = field.origin
        }
        onReleased: {
            if (!field.dragging) return
            field.dragging = false
            field.submit(field.draft)
        }
        onCanceled: field.dragging = false
        ToolTip.visible: containsMouse && !pressed
        ToolTip.delay: 450
        ToolTip.text: (field.help || field.caption) + '   ·   上下拖动，Shift 微调'
    }
    Entry {
        id: entry
        objectName: field.objectName + '.value'
        x: field.stacked || editing ? 3 : header.width
        y: field.stacked ? label.height : 0
        width: Math.max(0, field.width - x - 3)
        height: field.height - y
        activeFocusOnTab: false
        singleClick: true
        numeric: true
        pixels: !field.stacked && display.length * 7.3 > width - 6 ? 11 : 12
        alignment: Text.AlignRight
        value: String(field.shown)
        display: {
            if (field.stacked) return String(field.rounded(field.shown))
            // In the shortest dock reserve the unit. Only shorten display
            // precision; the editor still gets the full original value.
            const room = Math.floor((width - 6) / 6.7) - field.unit.length
            let accuracy = field.decimals
            let s = String(field.rounded(field.shown))
            while (accuracy > 0 && s.length > room)
                s = String(Number(field.shown.toFixed(--accuracy)))
            return s + field.unit
        }
        hint: (field.help || field.caption) + '   ' + value + ' ' + field.unit + '   ·   回车提交'
        base: editing ? S.edge : 'transparent'
        tint: field.dragging ? field.accent : S.ink
        onEditingChanged: if (editing) field.editContext = field.contextKey
        onCommit: text => {
            if (field.contextKey === field.editContext) field.submit(Number(text))
        }
    }
    Rectangle {
        x: 2; y: field.height - 2; height: 1
        width: Math.max(0, field.width - 4) * S.clamp((field.shown - field.smallest)
                    / Math.max(0.000001, field.largest - field.smallest), 0, 1)
        color: Qt.alpha(field.accent, field.dragging ? 1 : 0.48)
    }
}
