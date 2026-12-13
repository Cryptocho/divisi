pragma ComponentBehavior: Bound
import QtQuick
import "Style.js" as S

Item {
    id: root
    required property var studio
    property real densityScale: 1
    property var lane: null
    property var spec: null
    property var project: ({})
    property color accent: S.mint
    property real timeOrigin: 240
    property real visibleStartQuarterNotes: 0
    property real pixelsPerQuarter: 48
    property real snapQuarterNotes: 0.25
    property real laneTop: 0
    property real laneHeight: height
    property real baseValue: spec?.defaultValue ?? 0
    property bool logarithmic: spec?.unit === "Hz" && (spec?.min || 0) > 0

    function time(value) { return typeof value === "number" ? value : S.time(value) }
    function points() {
        return (lane?.points || []).slice().sort((a, b) => time(a.at) - time(b.at))
    }
    function meterAt(qn) {
        const map = (project.time_signature_map || []).slice().sort((a, b) => time(a.at) - time(b.at))
        let meter = {at: 0, numerator: 4, denominator: 4}
        for (const point of map) {
            if (time(point.at) <= qn + 1e-9) meter = point
            else break
        }
        return meter
    }
    function toY(value) {
        const min = Number(spec?.min ?? 0), max = Number(spec?.max ?? 1)
        if (logarithmic && min > 0 && max > min)
            return laneTop + laneHeight * (1 - Math.log(Math.max(min, value) / min) / Math.log(max / min))
        return laneTop + laneHeight * (1 - (value - min) / Math.max(1e-9, max - min))
    }
    function fromY(y) {
        const f = Math.max(0, Math.min(1, 1 - (y - laneTop) / Math.max(1, laneHeight)))
        const min = Number(spec?.min ?? 0), max = Number(spec?.max ?? 1)
        return logarithmic && min > 0 ? min * Math.pow(max / min, f) : min + (max - min) * f
    }
    function valueAt(qn) {
        const pts = points()
        if (!pts.length) return baseValue
        const t = time(qn)
        const firstAt = time(pts[0].at), lastAt = time(pts[pts.length - 1].at)
        if (t < firstAt || t > lastAt) return baseValue
        if (t === lastAt) return Number(pts[pts.length - 1].value)
        for (let i = 0; i + 1 < pts.length; ++i) {
            const left = pts[i], right = pts[i + 1]
            const leftAt = time(left.at), rightAt = time(right.at)
            if (t < leftAt || t >= rightAt) continue
            const fraction = Math.max(0, Math.min(1, (t - leftAt) / Math.max(1e-12, rightAt - leftAt)))
            if (lane.interpolation === "step") return Number(left.value)
            if (lane.interpolation === "cubic") {
                const smooth = fraction * fraction * (3 - 2 * fraction)
                return Number(left.value) + (Number(right.value) - Number(left.value)) * smooth
            }
            return Number(left.value) + (Number(right.value) - Number(left.value)) * fraction
        }
        return Number(pts[0].value)
    }
    function paint() { if (plot.available) plot.requestPaint() }

    onLaneChanged: paint()
    onSpecChanged: paint()
    onProjectChanged: paint()
    onTimeOriginChanged: paint()
    onVisibleStartQuarterNotesChanged: paint()
    onPixelsPerQuarterChanged: paint()
    onSnapQuarterNotesChanged: paint()
    onLaneTopChanged: paint()
    onLaneHeightChanged: paint()
    onBaseValueChanged: paint()
    onAccentChanged: paint()
    Connections {
        target: root.studio
        function onProjectChanged() { root.paint() }
        function onTransportChanged() { root.paint() }
    }

    Canvas {
        id: plot
        anchors.fill: parent
        renderStrategy: Canvas.Threaded
        onPaint: {
            const ctx = getContext("2d")
            ctx.reset()
            const left = Math.max(0, Math.min(width, root.timeOrigin))
            const right = width
            const top = root.laneTop
            const bottom = Math.min(height, root.laneTop + root.laneHeight)
            const graphWidth = right - left
            if (graphWidth <= 1 || bottom <= top) return
            ctx.fillStyle = "#191d22"
            ctx.fillRect(left, top, graphWidth, bottom - top)

            const start = root.visibleStartQuarterNotes
            const end = start + graphWidth / Math.max(0.000001, root.pixelsPerQuarter)
            let q = start
            for (let i = 0; i < 5000 && q <= end + 1e-8; ++i) {
                const meter = root.meterAt(q)
                const beatLength = 4 / Math.max(1, Number(meter.denominator || 4))
                const gridStep = root.snapQuarterNotes > 0 ? root.snapQuarterNotes : beatLength / 4
                const meterStart = root.time(meter.at)
                const aligned = root.snapQuarterNotes > 0
                    ? Math.ceil((q - 1e-8) / Math.max(0.000001, gridStep)) * gridStep
                    : meterStart + Math.ceil((q - meterStart - 1e-8) / Math.max(0.000001, gridStep)) * gridStep
                if (aligned > q + 1e-8) q = aligned
                const barLength = Math.max(1e-9, Number(meter.numerator || 4) * beatLength)
                const fromMeter = q - meterStart
                const barPosition = fromMeter / barLength
                const beatPosition = fromMeter / beatLength
                const isBar = Math.abs(barPosition - Math.round(barPosition)) < 1e-6
                const isBeat = Math.abs(beatPosition - Math.round(beatPosition)) < 1e-6
                const x = root.timeOrigin + (q - start) * root.pixelsPerQuarter
                if (x >= left - 1 && x <= right + 1) {
                    ctx.strokeStyle = isBar ? "#626b78" : isBeat ? "#454c56" : "#2a3038"
                    ctx.lineWidth = isBar ? 1.4 : isBeat ? 1 : 0.65
                    ctx.beginPath(); ctx.moveTo(x, top); ctx.lineTo(x, bottom); ctx.stroke()
                    if (isBar && x < right - 30) {
                        ctx.fillStyle = "#9ca5b1"; ctx.font = "10px monospace"; ctx.textBaseline = "top"
                        ctx.fillText(String(Math.max(1, Math.floor(barPosition) + 1)).padStart(2, "0"), x + 4, top + 3)
                    }
                }
                const next = q + Math.max(0.000001, gridStep)
                if (next <= q + 1e-8) break
                q = next
            }
            for (const meter of (root.project.time_signature_map || [])) {
                const meterAt = root.time(meter.at)
                const x = root.timeOrigin + (meterAt - start) * root.pixelsPerQuarter
                if (x < left || x > right) continue
                ctx.strokeStyle = "#d5a86b"; ctx.lineWidth = 1.3
                ctx.beginPath(); ctx.moveTo(x, top); ctx.lineTo(x, bottom); ctx.stroke()
            }
            for (let i = 0; i <= 4; ++i) {
                const y = top + (bottom - top) * i / 4
                ctx.strokeStyle = i === 0 || i === 4 ? "#424a54" : "#30363f"
                ctx.lineWidth = 0.7
                ctx.beginPath(); ctx.moveTo(left, y); ctx.lineTo(right, y); ctx.stroke()
            }

            const pts = root.points()
            const xFor = at => root.timeOrigin + (root.time(at) - start) * root.pixelsPerQuarter
            const yFor = value => root.toY(Number(value))
            const baseY = yFor(root.baseValue)
            ctx.strokeStyle = "#ffbd63"; ctx.lineWidth = 1.5
            ctx.beginPath()
            let firstX = left
            let lastX = left
            if (!pts.length) {
                ctx.moveTo(left, baseY); ctx.lineTo(right, baseY)
            } else {
                firstX = Math.max(left, Math.min(right, xFor(pts[0].at)))
                ctx.moveTo(left, baseY)
                if (firstX > left) ctx.lineTo(firstX, baseY)
                ctx.lineTo(firstX, yFor(pts[0].value))
                for (let i = 0; i + 1 < pts.length; ++i) {
                    const a = pts[i], b = pts[i + 1]
                    const ax = xFor(a.at), bx = xFor(b.at)
                    if (bx < left || ax > right) continue
                    if (root.lane.interpolation === "step") {
                        ctx.lineTo(bx, yFor(a.value)); ctx.lineTo(bx, yFor(b.value))
                    } else if (root.lane.interpolation === "cubic") {
                        const samples = Math.max(4, Math.min(80, Math.ceil(Math.abs(bx - ax) / 8)))
                        for (let j = 1; j <= samples; ++j) {
                            const f = j / samples
                            const smooth = f * f * (3 - 2 * f)
                            ctx.lineTo(ax + (bx - ax) * f,
                                yFor(Number(a.value) + (Number(b.value) - Number(a.value)) * smooth))
                        }
                    } else ctx.lineTo(bx, yFor(b.value))
                }
                lastX = Math.max(left, Math.min(right, xFor(pts[pts.length - 1].at)))
                ctx.lineTo(lastX, yFor(pts[pts.length - 1].value))
                // Engine returns the parameter base before the first key and immediately after the last.
                ctx.lineTo(lastX, baseY)
                if (lastX < right) ctx.lineTo(right, baseY)
            }
            ctx.stroke()
            ctx.fillStyle = "#9aa3af"; ctx.font = "9px monospace"; ctx.textBaseline = "top"
            if (!pts.length) ctx.fillText("BASE", left + 4, Math.max(top + 4, baseY - 11))
            else {
                if (firstX > left + 22) ctx.fillText("BASE", left + 4, Math.max(top + 4, baseY - 11))
                if (lastX < right - 28) ctx.fillText("BASE", lastX + 4, Math.max(top + 4, baseY - 11))
            }

            const playX = root.timeOrigin + (root.studio.playheadQuarterNotes - start) * root.pixelsPerQuarter
            if (playX >= left && playX <= right) {
                ctx.strokeStyle = "#f2eee5"; ctx.lineWidth = 1.2
                ctx.beginPath(); ctx.moveTo(playX, top); ctx.lineTo(playX, bottom); ctx.stroke()
                ctx.fillStyle = "#f2eee5"
                ctx.beginPath(); ctx.moveTo(playX - 4, top); ctx.lineTo(playX + 4, top); ctx.lineTo(playX, top + 6); ctx.closePath(); ctx.fill()
            }
        }
    }
}
