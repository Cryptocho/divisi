pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import "Style.js" as S

Rectangle {
    id: root
    required property color accent
    required property var studio
    required property string mode
    // In envelope modes the handles drive the visible Knobs, including their
    // preview, focus, Esc and cancellation paths. This is not a Voice tap.
    property var knobs: []
    property var bank: ({})
    readonly property bool envelope: mode === 'adsr' || mode === 'pitch'
    readonly property bool pitch: mode === 'pitch'
    readonly property var points: envelope ? handles() : []
    readonly property var positions: envelope ? [] : unisonPositions()
    objectName: 'synth.plot.' + mode
    color: '#14181c'; radius: 4; border.color: S.edge

    // A source preview is a bounded, verified read of the asset, never
    // presented as an oscillator output. No request per phase/knob change.
    readonly property string tableId: bank.wave === 5 ? bank.assetId || '' : ''
    readonly property var asset: tableId ? S.byId(studio?.project?.assets, tableId) : null
    readonly property string sourceKey: visible && asset ? JSON.stringify([tableId, asset.content_hash]) : ''
    property string requestId: ''
    property var peaks: []
    property bool failed: false
    onSourceKeyChanged: {
        requestId = ''
        peaks = []
        failed = false
        if (sourceKey) Qt.callLater(loadSource)
    }
    function loadSource() {
        if (!sourceKey || !studio) return
        requestId = 'synth-table:' + Date.now() + ':' + Math.random()
        studio.requestAssetWaveformPeaks(tableId, requestId, 0, asset.frames, Math.min(asset.frames, 384))
    }
    Connections {
        target: root.studio
        enabled: !!root.requestId
        function onWaveformPeaksReady(sourceId, requestId, peaks, firstFrame, frameCount, sourceSampleRate, sourceFrameCount) {
            if (requestId !== root.requestId || sourceId !== root.tableId) return
            root.peaks = peaks
            root.failed = !peaks.length
            root.requestId = ''
        }
        function onWaveformPeaksFailed(sourceId, requestId, error) {
            if (requestId !== root.requestId || sourceId !== root.tableId) return
            root.failed = true
            root.requestId = ''
        }
    }

    function unisonPositions() {
        // Fixed bank/lane hash in refreshOscillatorRatios, rounded to plot precision.
        const random = bank.second
            ? [0.14334,0.74068,0.43093,-0.86629,0.786,-0.65876,-0.80256,0.71586,0.15889,0.99319,-0.24472,0.8394,0.69977,-0.69292,0.7872,-0.50226]
            : [-0.47362,0.40099,0.20319,-0.32871,0.27548,-0.51852,-0.58708,-0.59782,-0.06009,0.49869,-0.28037,0.23823,0.66811,0.74727,0.5546,-0.1173]
        const p = []
        for (let i = 0; i < bank.unison; ++i) {
            const t = bank.unison > 1 ? 2 * i / (bank.unison - 1) - 1 : 0
            p.push(bank.distribution === 2 ? random[i] : bank.distribution === 1 ? t * Math.abs(t) : t)
        }
        return p
    }
    // The A, D and R stage lengths use a log time scale, with a small
    // minimum span so zero-duration stages can still be selected separately.
    function lengthOf(dial) {
        return Math.log(1 + dial.value / 10) / Math.log(1 + dial.spec.max / 10)
    }
    function handles() {
        if (knobs.length !== (pitch ? 2 : 4) || knobs.some(k => !k?.spec)) return []
        const w = field.width, h = field.height
        if (pitch) return [
            {x:0, y:h * (1 - knobs[0].fraction), vertical:true, name:'音高', span:h},
            {x:16 + (w - 16) * lengthOf(knobs[1]), y:h / 2, name:'衰减', span:w - 16}
        ]
        const span = w * 0.255 - 15
        const attack = 15 + span * lengthOf(knobs[0])
        const decay = attack + 15 + span * lengthOf(knobs[1])
        const sustain = (1 - knobs[2].value) * h
        const off = w * 0.70
        return [
            {x:attack, y:0, name:'起音', span:span},
            {x:decay, y:sustain, name:'衰减', span:span},
            {x:off, y:sustain, vertical:true, name:'保持', span:h},
            {x:off + 15 + (w - off - 15) * lengthOf(knobs[3]), y:h, name:'释放', span:w - off - 15}
        ]
    }
    Ink {
        x: 10; width: parent.width - 20; height: 24; color: S.sub; font.pixelSize: 11
        text: root.envelope ? (root.pitch ? '音高包络' : 'ADSR') + ' 示意  ·  拖动节点  ·  对数时间'
              : root.bank.wave !== 5 ? '波形与声像示意  ·  每音 ' + root.bank.unison + ' 声部'
              : (root.failed || !root.asset ? '波表不可用' : root.peaks.length ? '波表源峰值' : '读取波表中') + '  ·  声像示意'
    }
    Item {
        id: field
        x: 14; y: 31; width: Math.max(1, parent.width - 28); height: Math.max(1, parent.height - y - 13)
        Canvas {
            anchors.fill: parent
            readonly property var nodes: root.points
            readonly property var positions: root.positions
            readonly property color ink: root.accent
            readonly property var bank: root.bank
            readonly property var peaks: root.peaks
            onPeaksChanged: requestPaint()
            onNodesChanged: requestPaint()
            onPositionsChanged: requestPaint()
            onInkChanged: requestPaint()
            onBankChanged: requestPaint()
            function waveform(t) {
                const p = t - Math.floor(t)
                switch (bank.wave) {
                case 0: return Math.sin(p * 2 * Math.PI)
                case 1: return 4 * Math.abs(p - 0.5) - 1
                case 2: return 2 * p - 1
                case 3: return p < 0.5 ? 1 : -1
                default: return 0
                }
            }
            function drawBank(c) {
                const w = width, h = height
                const baseline = h * 0.37
                if (bank.wave < 5) {
                    c.fillStyle = S.line; c.fillRect(0, baseline, w, 1)
                    const n = Math.max(160, Math.min(960, Math.round(w)))
                    function trace(ratio, color, weight) {
                        c.beginPath()
                        let seed = 731
                        for (let j = 0; j <= n; ++j) {
                            const x = j * w / n
                            seed = (seed * 16807) % 2147483647
                            const v = bank.wave === 4 ? 2 * seed / 2147483647 - 1 : waveform(bank.phase + j * 2 * ratio / n)
                            const y = baseline - v * h * 0.33
                            if (j) c.lineTo(x, y)
                            else c.moveTo(x, y)
                        }
                        c.strokeStyle = color; c.lineWidth = weight; c.stroke()
                    }
                    if (bank.wave !== 4 && bank.detune > 0 && positions.length > 1) {
                        for (const p of positions)
                            trace(Math.pow(2, bank.detune * p / 1200), Qt.alpha(ink, 0.18), 1)
                    }
                    trace(1, ink, bank.wave === 4 ? 1 : 2)
                } else if (peaks.length) {
                    c.fillStyle = S.line; c.fillRect(0, baseline, w, 1)
                    c.fillStyle = ink
                    const step = w / peaks.length
                    for (let i = 0; i < peaks.length; ++i) {
                        const bin = peaks[i]
                        const low = S.clamp(Math.min(bin.min_left, bin.min_right), -1, 1)
                        const high = S.clamp(Math.max(bin.max_left, bin.max_right), -1, 1)
                        c.fillRect(i * step, baseline - high * h * 0.33, Math.max(1, step), Math.max(1, (high - low) * h * 0.33))
                    }
                }
                const pane = bank.wave === 5 && !peaks.length ? h * 0.9 : h * 0.22
                c.fillStyle = '#424b55'; c.fillRect(0, h - pane, w, 1)
                c.fillStyle = S.sub; c.fillRect(w / 2, h - pane, 1, pane)
                for (const p of positions) {
                    const x = 2 + (w - 4) * (1 + S.clamp(bank.pan + bank.width * p, -1, 1)) / 2
                    const gain = 1 - Math.abs(p) * bank.spread
                    c.fillStyle = ink; c.fillRect(Math.round(x) - 1, h - gain * pane * 0.85, 3, gain * pane * 0.85)
                }
            }
            onPaint: {
                const c = getContext('2d')
                c.reset()
                if (width < 10 || height < 10) return
                c.fillStyle = '#242a32'
                for (let i = 0; i <= 8; ++i) c.fillRect(Math.round(i * width / 8), 0, 1, height)
                for (let j = 0; j <= 4; ++j) c.fillRect(0, Math.round(j * height / 4), width, 1)
                if (!root.envelope) { drawBank(c); return }
                if (!nodes.length) return
                const base = root.pitch ? height / 2 : height
                c.fillStyle = S.line; c.fillRect(0, base, width, 1)
                for (const n of nodes) c.fillRect(Math.round(n.x), 0, 1, height)
                c.beginPath(); c.moveTo(0, base)
                for (const point of nodes) c.lineTo(point.x, point.y)
                c.strokeStyle = ink; c.lineWidth = 2; c.stroke()
                c.closePath()
                const fill = c.createLinearGradient(0, 0, 0, height)
                fill.addColorStop(0, Qt.alpha(ink, 0.32)); fill.addColorStop(1, Qt.alpha(ink, 0.06))
                c.fillStyle = fill; c.fill()
            }
        }
        Repeater {
            // Keep handle and mouse-grab identity while preview values change.
            model: root.points.length
            delegate: MouseArea {
                id: handle
                required property int index
                readonly property var point: root.points[index]
                readonly property var dial: root.knobs[index]
                property real start
                property real origin
                objectName: 'synth.handle.' + (dial?.spec?.key || '')
                x: (point?.x || 0) - width / 2; y: (point?.y || 0) - height / 2
                width: 18; height: 18; preventStealing: true; hoverEnabled: true
                cursorShape: point?.vertical ? Qt.SizeVerCursor : Qt.SizeHorCursor
                function coordinate(mouse) {
                    const p = mapToItem(field, mouse.x, mouse.y)
                    return point.vertical ? -p.y : p.x
                }
                onPressed: mouse => {
                    start = coordinate(mouse)
                    origin = point.vertical ? dial.fraction : root.lengthOf(dial)
                    dial.begin()
                }
                onPositionChanged: mouse => {
                    if (!pressed || !dial?.dragging || !point) return
                    const t = S.clamp(origin + (coordinate(mouse) - start) / Math.max(1, point.span), 0, 1)
                    dial.moveTo(point.vertical ? dial.spec.min + t * (dial.spec.max - dial.spec.min)
                                              : 10 * (Math.pow(1 + dial.spec.max / 10, t) - 1))
                }
                onReleased: dial?.finish(false)
                onCanceled: dial?.finish(true)
                Rectangle {
                    anchors.centerIn: parent; width: handle.containsMouse || handle.pressed ? 12 : 9
                    height: width; radius: width / 2
                    color: handle.pressed ? root.accent : S.edge
                    border.color: handle.containsMouse ? S.ink : root.accent; border.width: 2
                }
                ToolTip.visible: containsMouse || pressed
                ToolTip.delay: pressed ? 0 : 250
                ToolTip.text: (point?.name || '') + '  ' + S.fmt(dial?.value, dial?.spec?.unit)
                              + (point?.vertical ? '  ·  上下拖动' : '  ·  左右拖动')
            }
        }
    }
}
