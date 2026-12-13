import QtQuick
import "Style.js" as S

Rectangle {
    id: root
    required property real cutoff
    required property real resonance
    required property int mode
    required property int sampleRate
    property real effective: 0
    color: '#14181c'
    radius: 4
    border.color: S.edge
    Canvas {
        anchors.fill: parent
        anchors.margins: 8
        property real cutoff: root.cutoff
        property real resonance: root.resonance
        property int mode: root.mode
        property int sampleRate: root.sampleRate
        property real effective: root.effective
        readonly property string labelFont: {
            const installed = Qt.fontFamilies()
            const family = ['Liberation Mono', 'DejaVu Sans Mono', 'Noto Sans', S.mono].find(f => installed.includes(f))
            return family ? '10px "' + family + '"' : ''
        }
        onCutoffChanged: requestPaint()
        onResonanceChanged: requestPaint()
        onModeChanged: requestPaint()
        onSampleRateChanged: requestPaint()
        onEffectiveChanged: requestPaint()
        onPaint: {
            const c = getContext('2d')
            c.reset()
            if (width < 40 || height < 40 || !cutoff || !sampleRate) return
            const w = width - 24, h = height - 20
            const right = Math.min(20000, sampleRate * 0.49)
            const scale = Math.log(right / 10)
            function xHz(hz) { return w * Math.log(hz / 10) / scale }
            function yDb(db) { return S.clamp((18 - db) / 60, 0, 1) * h }
            if (labelFont) c.font = labelFont
            c.textAlign = 'center'
            c.fillStyle = S.dim
            for (const hz of [20, 50, 100, 200, 500, 1000, 2000, 5000, 10000]) {
                const x = Math.floor(xHz(hz))
                c.fillStyle = '#2a3037'
                c.fillRect(x, 0, 1, h)
                c.fillStyle = S.dim
                if ([20, 100, 500, 2000, 10000].includes(hz))
                    c.fillText(hz >= 1000 ? (hz / 1000) + 'k' : String(hz), x, height - 4)
            }
            for (let db = -36; db <= 12; db += 12) {
                const y = Math.floor(yDb(db))
                c.fillStyle = db ? '#2a3037' : '#4d545d'
                c.fillRect(0, y, w, 1)
                c.fillStyle = S.dim
                c.fillText(String(db), w + 13, y + 3)
            }
            function response(corner, color, fill) {
                const g = Math.tan(Math.PI * Math.min(right, corner) / sampleRate)
                function gainAt(f) {
                    const x = Math.tan(Math.PI * f / sampleRate) / g
                    const a = 1 - x * x, b = x / resonance
                    const denom = Math.sqrt(a * a + b * b)
                    const num = [1, x * x, x, Math.abs(a), 1 / denom][mode]
                    return 20 * Math.log10(Math.max(1e-6, num / denom))
                }
                c.beginPath()
                for (let x = 0; x <= w; ++x) {
                    const y = yDb(gainAt(10 * Math.exp(scale * x / w)))
                    if (x === 0) c.moveTo(x, y)
                    else c.lineTo(x, y)
                }
                c.lineWidth = 2
                c.strokeStyle = color
                c.stroke()
                if (fill) {
                    c.lineTo(w, h); c.lineTo(0, h); c.closePath()
                    const grad = c.createLinearGradient(0, 0, 0, h)
                    grad.addColorStop(0, Qt.alpha(color, 0.33))
                    grad.addColorStop(1, Qt.alpha(color, 0.025))
                    c.fillStyle = grad
                    c.fill()
                }
                const x = xHz(corner), y = yDb(gainAt(corner))
                c.fillStyle = Qt.alpha(color, 0.55)
                c.fillRect(Math.floor(x), 0, 1, h)
                c.fillStyle = color
                c.beginPath(); c.arc(x, y, 3.5, 0, 2 * Math.PI); c.fill()
            }
            response(cutoff, S.amber, true)
            if (effective > 0 && Math.abs(cutoff - effective) > 1) response(effective, S.mint, false)
        }
    }
}
