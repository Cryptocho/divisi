pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import "Style.js" as S

Item {
    id: root
    required property var studio
    required property var device
    required property var track
    required property color accent
    property real densityScale: 1
    // 0 = standalone LFO. Synth's two LFOs have a different enum and no user curve.
    property int oscillator: 0
    signal inspect(string key)
    signal route(string source)
    readonly property bool globalLfo: oscillator === 0
    readonly property string prefix: globalLfo ? '' : 'lfo' + oscillator + '_'
    readonly property string shapeKey: globalLfo ? 'shape' : prefix + 'waveform'
    readonly property string syncKey: globalLfo ? 'sync' : prefix + 'tempo_sync'
    readonly property string switchKey: globalLfo ? 'enabled' : prefix + 'voice_sync'
    readonly property var catalog: studio?.deviceCatalog?.[globalLfo ? 'lfo' : 'synth'] || []
    readonly property string deviceId: device?.id || ''
    readonly property bool available: device?.kind === (globalLfo ? 'lfo' : 'synth') && !!spec(shapeKey)
    readonly property int shape: base(shapeKey)
    readonly property bool synced: base(syncKey) === 1
    readonly property bool switched: base(switchKey) === 1
    readonly property var shapes: globalLfo ? ['正弦','三角','方波','上升','下降','手绘'] : ['正弦','三角','锯齿','方波']
    readonly property int gap: height < 160 ? 4 : Math.round(7 * densityScale)
    readonly property int bar: height < 160 ? 23 : Math.max(24, Math.round(28 * densityScale))
    readonly property bool stacked: width < 960 && height >= 310
    readonly property var knots: {
        const a = []
        if (available && globalLfo) {
            for (let i = 0; i < 32; ++i) a.push(shape === 5 ? base(pointKey(i)) : sample(i / 32))
        }
        return a
    }
    readonly property var values: drawing ? draft : knots
    property var draft: []
    property int point: 0
    property bool drawing: false
    property string originHead
    property string originBranch
    property string selectedKey
    objectName: globalLfo ? 'lfo.editor' : 'synth.lfo.' + oscillator
    enabled: available
    onDeviceIdChanged: cancel()
    onVisibleChanged: if (!visible) cancel()
    onEnabledChanged: if (!enabled) cancel()

    function spec(key) { return catalog.find(p => p.key === key) }
    function base(key) { return device?.parameters?.[key] ?? spec(key)?.defaultValue ?? 0 }
    function pointKey(i) { return 'curve_' + S.pad(i) }
    function focusKey(key) { selectedKey = key; inspect(key) }
    function set(key, value) {
        if (!available || !spec(key)) return
        focusKey(key)
        if (base(key) !== value)
            studio.dispatchOperation('parameter.set', {target:deviceId + '/' + key, value:value, unit:spec(key).unit})
    }
    function sample(t) {
        // Synth: sine, triangle, saw, square. Effect: sine, triangle, square, saw up, saw down.
        const wave = globalLfo ? shape : [0, 1, 3, 2][shape]
        if (wave === 0) return 0.5 + 0.5 * Math.sin(2 * Math.PI * t)
        if (wave === 1) return t < 0.5 ? 2 * t : 2 - 2 * t
        if (wave === 2) return t < 0.5 ? 1 : 0
        return wave === 3 ? t : 1 - t
    }
    function cancel() { drawing = false; draft = [] }
    function start() {
        if (!globalLfo || !available || knots.length !== 32) return
        originHead = studio.revisionId
        originBranch = studio.branchName
        draft = knots.slice()
        drawing = true
    }
    function stroke(index, value, interpolate) {
        if (!drawing) return
        const a = draft.slice()
        // Mouse move events can skip any number of bins in either direction.
        if (interpolate && index !== point) {
            const step = index > point ? 1 : -1
            for (let i = point + step; i !== index; i += step)
                a[i] = a[point] + (value - a[point]) * (i - point) / (index - point)
        }
        a[index] = value
        point = index
        draft = a
        focusKey(pointKey(point))
    }
    function finish() {
        if (!drawing) return
        const operations = []
        // Only the shape and control points belong to a stroke. Phase, rate,
        // enable and clock source remain untouched even on preset conversion.
        if (shape !== 5) operations.push({op:'parameter.set', target:deviceId + '/shape', value:5, unit:'enum'})
        for (let i = 0; i < 32; ++i) {
            const key = pointKey(i)
            if (draft[i] !== base(key))
                operations.push({op:'parameter.set', target:deviceId + '/' + key, value:draft[i], unit:'normalized'})
        }
        cancel()
        if (operations.length) studio.dispatchBatch(operations, '绘制 LFO 曲线', originHead, originBranch)
    }
    function enter(value) {
        if (!Number.isFinite(value)) return
        start(); stroke(point, S.clamp(value, 0, 1), false); finish()
    }

    Row {
        id: toolbar
        x: root.gap; y: root.gap; spacing: 3
        Pad {
            objectName: 'lfo.' + root.switchKey
            height: root.bar; pixels: 12; accent: root.accent
            label: root.globalLfo ? (checked ? '已启用' : '已停用') : '逐音相位'
            hint: root.globalLfo ? '停用时输出为 0' : '启用后，矩阵中的逐音 LFO 为每个音符独立分配起始相位'
            checked: root.switched
            onClicked: root.set(root.switchKey, checked ? 0 : 1)
        }
        Pad {
            objectName: 'lfo.' + root.syncKey
            height: root.bar; pixels: 12; accent: root.accent
            label: '拍速同步'; checked: root.synced
            hint: '开启使用周期（四分音符拍数），关闭使用频率（Hz）'
            onClicked: root.set(root.syncKey, checked ? 0 : 1)
        }
        Item { width: root.gap; height: 1 }
        Repeater {
            model: root.shapes
            delegate: Pad {
                required property int index
                required property string modelData
                objectName: 'lfo.' + root.shapeKey + '.' + index
                height: root.bar; pixels: 12; accent: root.accent
                label: modelData; checked: root.shape === index
                hint: index === 5 ? '切回已保存的 32 点曲线' : '选择' + label + '波形'
                onClicked: root.set(root.shapeKey, index)
            }
        }
        Pad {
            visible: !root.globalLfo
            objectName: 'synth.lfo.toMatrix'
            height: root.bar; pixels: 12; label: '调制矩阵'; icon: 'right'; flat: true
            onClicked: root.route((root.switched ? 'voice_lfo' : 'lfo') + root.oscillator)
        }
    }
    Ink {
        anchors.right: parent.right; anchors.rightMargin: root.gap
        y: toolbar.y; height: root.bar
        visible: root.globalLfo && width + toolbar.width + 32 < root.width
        text: root.drawing ? '松开提交   ·   Esc 取消' : '拖动画曲线   ·   32 点循环'
        color: root.drawing ? S.amber : S.sub; font.pixelSize: 12
    }
    Item {
        id: body
        x: root.gap; y: toolbar.y + root.bar + root.gap
        width: parent.width - x * 2; height: parent.height - y - root.gap
        Rectangle {
            id: graph
            width: root.stacked ? body.width : body.width - controls.width - root.gap
            height: root.stacked ? body.height - controls.height - root.gap : body.height
            radius: 4; color: '#14181c'; border.color: activeFocus ? root.accent : S.edge
            activeFocusOnTab: root.globalLfo
            Accessible.role: Accessible.Slider
            Accessible.name: root.globalLfo ? 'LFO 曲线，左右选点，上下调整' : 'LFO 形状示意'
            objectName: root.objectName + '.curve'
            onActiveFocusChanged: if (!activeFocus) root.cancel()
            Keys.onEscapePressed: root.cancel()
            Keys.onPressed: event => {
                if (!root.globalLfo || root.drawing) return
                if (event.key === Qt.Key_Right || event.key === Qt.Key_Left) {
                    root.point = (root.point + (event.key === Qt.Key_Right ? 1 : 31)) % 32
                    root.focusKey(root.pointKey(root.point))
                } else if (event.key === Qt.Key_Up || event.key === Qt.Key_Down) {
                    root.enter(root.knots[root.point] + (event.key === Qt.Key_Up ? 1 : -1) * (event.modifiers & Qt.ShiftModifier ? 0.001 : 0.01))
                } else return
                event.accepted = true
            }
            Ink {
                x: 10; height: 25; width: parent.width - (root.globalLfo ? 114 : 20)
                font.pixelSize: 11; color: S.sub
                text: root.globalLfo ? '点 ' + S.pad(root.point + 1) + ' / 32  ·  ' + (root.drawing ? '编辑中' : '拖动绘制')
                                     : '周期示意  ·  ' + (root.synced ? '四分音符同步' : '自由频率')
            }
            Entry {
                objectName: 'lfo.pointValue'
                visible: root.globalLfo; numeric: true; singleClick: true
                anchors.right: parent.right; anchors.rightMargin: 5; y: 2
                width: 94; height: 21; pixels: 12; tint: root.accent
                value: String(root.values[root.point] ?? '')
                display: S.fmt(root.values[root.point], '')
                hint: '所选点的归一化数值 0–1'
                onCommit: value => root.enter(Number(value))
            }
            Canvas {
                id: curve
                x: 12; y: 30; width: parent.width - 2*x; height: Math.max(1, parent.height - y - 12)
                readonly property var pts: root.values
                readonly property int wave: root.shape
                readonly property int cursor: root.point
                readonly property bool custom: root.drawing || wave === 5
                readonly property color tint: root.accent
                readonly property real phase: root.globalLfo ? ((dials.itemAt(2) as Knob)?.value ?? root.base('phase_degrees')) : 0
                onPtsChanged: requestPaint()
                onWaveChanged: requestPaint()
                onCursorChanged: requestPaint()
                onCustomChanged: requestPaint()
                onPhaseChanged: requestPaint()
                onTintChanged: requestPaint()
                onPaint: {
                    const c = getContext('2d')
                    c.reset()
                    if (width < 10 || height < 10 || !root.available || (custom && pts.length !== 32)) return
                    for (let x = 0; x <= 32; ++x) {
                        c.fillStyle = x % 4 ? '#1e242b' : S.line
                        c.fillRect(Math.round(width * x / 32), 0, 1, height)
                    }
                    for (let y = 0; y <= 4; ++y) {
                        c.fillStyle = y === 2 ? '#4b535e' : S.line
                        c.fillRect(0, Math.round(y * height / 4), width, 1)
                    }
                    const n = custom ? 32 : 256
                    function yAt(v) { return 4 + (1 - v) * (height - 8) }
                    c.beginPath()
                    for (let i = 0; i <= n; ++i) {
                        const y = yAt(custom ? pts[i % 32] : root.sample(i / n))
                        if (i) c.lineTo(i * width / n, y)
                        else c.moveTo(0, y)
                    }
                    c.lineWidth = 2; c.strokeStyle = tint; c.stroke()
                    c.lineTo(width, height); c.lineTo(0, height); c.closePath()
                    const fill = c.createLinearGradient(0, 0, 0, height)
                    fill.addColorStop(0, Qt.alpha(tint, 0.32)); fill.addColorStop(1, Qt.alpha(tint, 0.04))
                    c.fillStyle = fill; c.fill()
                    if (!root.globalLfo) return
                    // The grid stays in table coordinates. The amber line marks initial read phase.
                    c.fillStyle = S.amber; c.fillRect(Math.min(width - 2, width * phase / 360), 0, 2, height)
                    for (let j = 0; j < 32; ++j) {
                        if (!custom && j !== cursor) continue
                        c.fillStyle = j === cursor ? S.ink : tint
                        c.beginPath(); c.arc(j * width / 32, yAt(pts[j]), j === cursor ? 4 : 2, 0, 2 * Math.PI); c.fill()
                    }
                }
            }
            MouseArea {
                objectName: 'lfo.draw'
                x: 0; y: curve.y - 5; width: graph.width; height: graph.height - y
                enabled: root.globalLfo; hoverEnabled: true; preventStealing: true
                cursorShape: Qt.CrossCursor
                function draw(mouse, interpolate) {
                    const index = S.clamp(Math.round((mouse.x - curve.x) * 32 / curve.width), 0, 31)
                    const value = S.clamp(1 - (mouse.y + y - curve.y - 4) / Math.max(1, curve.height - 8), 0, 1)
                    root.stroke(index, value, interpolate)
                }
                onPressed: mouse => { graph.forceActiveFocus(); root.start(); draw(mouse, false) }
                onPositionChanged: mouse => { if (pressed) draw(mouse, true) }
                onReleased: mouse => { draw(mouse, true); root.finish() }
                onCanceled: root.cancel()
                ToolTip.visible: containsMouse && !pressed
                ToolTip.delay: 700
                ToolTip.text: '拖动画 32 点循环曲线，末点接回起点。琥珀线为起始相位。左右选点，上下调整，Shift 微调。'
            }
        }
        Item {
            id: controls
            width: root.stacked ? body.width : Math.min(body.width * 0.52, dials.count * Math.round(130 * root.densityScale))
            height: root.stacked ? Math.round(114 * root.densityScale) : body.height
            anchors.right: parent.right; anchors.bottom: parent.bottom
            Row {
                anchors.centerIn: parent
                Repeater {
                    id: dials
                    model: !root.available ? [] : root.globalLfo ? ['rate_hz','division_beats','phase_degrees']
                                                              : [root.prefix + 'rate_hz',root.prefix + 'period_beats']
                    delegate: Knob {
                        required property int index
                        required property string modelData
                        studio: root.studio; device: root.device; accent: root.accent
                        readonly property var descriptor: root.spec(modelData)
                        // Display translations only; Knob sends the unscaled physical value.
                        spec: descriptor ? Object.assign({}, descriptor, {name:['频率','周期','起始相位'][index],unit:['Hz','拍','°'][index]}) : null
                        selected: root.selectedKey === modelData
                        width: Math.floor(controls.width / Math.max(1, dials.count))
                        height: S.clamp(controls.height, 86, 132)
                        opacity: (index === 0 && root.synced) || (index === 1 && !root.synced) ? 0.55 : 1
                        onInspected: root.focusKey(modelData)
                    }
                }
            }
            Ink {
                visible: controls.height > 185
                width: parent.width; y: parent.height / 2 + 70
                color: S.sub; font.pixelSize: 12; horizontalAlignment: Text.AlignHCenter
                text: root.synced ? '周期以四分音符为一拍' : '当前使用自由频率'
            }
        }
    }
}
