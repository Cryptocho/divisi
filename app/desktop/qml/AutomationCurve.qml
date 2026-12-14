pragma ComponentBehavior: Bound
import QtQuick
import "Style.js" as S

Item {
    id: root
    required property var studio
    property real densityScale: 1
    property var lane: null
    property var previewLane: null
    property bool previewEnabled: false
    property bool previewDeleted: false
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
    property var clockCache: ({ valid: true, rate: 0, tempos: [], meters: [], lane: null, preview: null })

    function time(value) { return typeof value === "number" ? value : S.time(value) }
    function parseFrame(value) {
        if (typeof value === "number") return Number.isSafeInteger(value) ? value : NaN
        const text = String(value ?? "")
        if (!/^\d+$/.test(text)) return NaN
        const frame = Number(text)
        return Number.isSafeInteger(frame) ? frame : NaN
    }
    function canonicalFrameAt(qn, rate) {
        const clock = studio?.musicTime
        if (!clock || typeof clock.frameAtQuarterNotes !== "function") return NaN
        try { return parseFrame(clock.frameAtQuarterNotes(qn, rate || 0)) }
        catch (error) { return NaN }
    }
    function canonicalQnAt(frame, rate) {
        const clock = studio?.musicTime
        if (!clock || typeof clock.quarterNotesAtFrame !== "function" ||
                !Number.isSafeInteger(frame) || frame < 0) return NaN
        try {
            const qn = Number(clock.quarterNotesAtFrame(String(frame), rate || 0))
            return Number.isFinite(qn) && qn >= 0 ? qn : NaN
        } catch (error) { return NaN }
    }
    function buildTempoSegments(rate) {
        let points = (project.tempo_map || []).map(point => ({
            qn: time(point.at), bpm: Number(point.bpm)
        })).filter(point => Number.isFinite(point.qn) && point.qn >= 0 &&
                            Number.isFinite(point.bpm) && point.bpm > 0)
            .sort((a, b) => a.qn - b.qn)
        if (!points.length) points = [{qn: 0, bpm: 120}]
        if (points[0].qn > 0) points.unshift({qn: 0, bpm: points[0].bpm})
        const segments = []
        let seconds = 0
        const canonicalKnotLimit = Math.min(points.length, 256)
        for (let i = 0; i < points.length; ++i) {
            const point = points[i]
            const next = points[i + 1]
            const frame = i < canonicalKnotLimit ? canonicalFrameAt(point.qn, 0) : NaN
            segments.push({
                qn: point.qn, endQn: next ? next.qn : Infinity,
                bpm: point.bpm, seconds: seconds,
                frame: Number.isFinite(frame) ? frame : NaN
            })
            if (next) seconds += (next.qn - point.qn) * 60 / point.bpm
        }
        return segments
    }
    function frameAtQn(qn, cache) {
        const context = cache || clockCache
        if (!Number.isFinite(qn) || qn < 0) return NaN
        const segments = context.tempos || []
        if (!segments.length) return qn
        let low = 0, high = segments.length
        while (low + 1 < high) {
            const mid = (low + high) >> 1
            if (segments[mid].qn <= qn) low = mid
            else high = mid
        }
        const segment = segments[low]
        if (Math.abs(qn - segment.qn) < 1e-12 && Number.isFinite(segment.frame))
            return segment.frame
        if (!(context.rate > 0)) return qn
        const seconds = segment.seconds + (qn - segment.qn) * 60 / segment.bpm
        const frame = Math.floor(seconds * context.rate + 0.5)
        return Number.isSafeInteger(frame) && frame >= 0 ? frame : NaN
    }
    function makeCurveCache(curve, context) {
        if (!curve) return null
        const points = (curve.points || []).map(point => ({
            qn: time(point.at), value: Number(point.value)
        })).filter(point => Number.isFinite(point.qn) && point.qn >= 0 &&
                            Number.isFinite(point.value))
            .sort((a, b) => a.qn - b.qn)
        for (let i = 0; i < points.length; ++i)
            points[i].frame = frameAtQn(points[i].qn, context)
        const last = points.length ? points[points.length - 1] : null
        const endFrame = last && Number.isSafeInteger(last.frame) && last.frame < Number.MAX_SAFE_INTEGER
            ? last.frame + 1 : NaN
        const endQn = Number.isFinite(endFrame)
            ? canonicalQnAt(endFrame, 0) : NaN
        return {
            interpolation: curve.interpolation || "linear",
            points: points,
            handoffFrame: endFrame,
            handoffQn: Number.isFinite(endQn) ? endQn :
                (last && context.rate > 0
                    ? (() => {
                        const segment = context.tempos.reduce((chosen, candidate) => {
                            const boundaryFrame = Number.isFinite(candidate.frame) ? candidate.frame
                                : Math.floor(candidate.seconds * context.rate + 0.5)
                            return boundaryFrame <= endFrame ? candidate : chosen
                        }, context.tempos[0])
                        return segment.qn + ((endFrame / context.rate - segment.seconds) *
                            segment.bpm / 60)
                    })()
                    : NaN)
        }
    }
    function rebuildClockCache() {
        const rate = Number(project.sample_rate || 0)
        const context = {rate: Number.isFinite(rate) && rate > 0 ? rate : 0}
        context.tempos = buildTempoSegments(context.rate)
        const clock = studio?.musicTime
        context.valid = !clock || typeof clock.positionAt !== "function"
        if (clock && typeof clock.positionAt === "function") {
            try {
                const origin = clock.positionAt(0)
                context.valid = !!origin?.valid && context.rate > 0 &&
                    context.tempos.length > 0 && Number.isFinite(context.tempos[0].frame)
            } catch (error) { context.valid = false }
        }
        const meterPoints = (project.time_signature_map || []).map(point => ({
            qn: time(point.at), numerator: Number(point.numerator),
            denominator: Number(point.denominator)
        })).filter(point => Number.isFinite(point.qn) && point.qn >= 0 &&
                            Number.isInteger(point.numerator) && point.numerator > 0 &&
                            Number.isInteger(point.denominator) && point.denominator > 0)
            .sort((a, b) => a.qn - b.qn)
        if (!meterPoints.length) meterPoints.push({qn: 0, numerator: 4, denominator: 4})
        if (meterPoints[0].qn > 0) meterPoints.unshift({qn: 0, numerator: 4, denominator: 4})
        context.meters = []
        for (let i = 0; i < meterPoints.length; ++i) {
            const point = meterPoints[i]
            const previous = context.meters[i - 1]
            const firstBar = !previous ? 1 : previous.firstBar +
                Math.ceil((point.qn - previous.qn) / previous.barLength - 1e-12)
            const beatLength = 4 / point.denominator
            context.meters.push({
                qn: point.qn, endQn: meterPoints[i + 1]?.qn ?? Infinity,
                numerator: point.numerator, denominator: point.denominator,
                beatLength: beatLength, barLength: beatLength * point.numerator,
                firstBar: firstBar
            })
        }
        context.lane = makeCurveCache(lane, context)
        const previewCurve = previewLane || lane
        context.preview = previewEnabled ? makeCurveCache(previewCurve, context) : null
        if (clock && context.valid) {
            context.valid = [context.lane, context.preview].every(curve =>
                !curve || (curve.points.every(point => Number.isSafeInteger(point.frame)) &&
                    (!curve.points.length || Number.isSafeInteger(curve.handoffFrame))))
        }
        clockCache = context
    }
    function points() { return clockCache.lane?.points || [] }
    function meterAt(qn) {
        const meters = clockCache.meters || []
        if (!meters.length) return null
        let low = 0, high = meters.length
        while (low + 1 < high) {
            const mid = (low + high) >> 1
            if (meters[mid].qn <= qn) low = mid
            else high = mid
        }
        return meters[low]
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
    function valueAtFrame(frame, curve, fallback) {
        const pts = curve?.points || []
        if (!pts.length || !Number.isFinite(frame) || frame < pts[0].frame) return fallback
        let low = 0, high = pts.length
        while (low < high) {
            const mid = (low + high) >> 1
            if (pts[mid].frame <= frame) low = mid + 1
            else high = mid
        }
        if (low === pts.length)
            return frame === pts[pts.length - 1].frame ? pts[pts.length - 1].value : fallback
        if (low === 0) return fallback
        const left = pts[low - 1], right = pts[low]
        if (curve.interpolation !== "linear" && curve.interpolation !== "cubic" ||
                right.frame === left.frame) return left.value
        let fraction = (frame - left.frame) / Math.max(1, right.frame - left.frame)
        fraction = Math.max(0, Math.min(1, fraction))
        if (curve.interpolation === "cubic") fraction = fraction * fraction * (3 - 2 * fraction)
        return left.value + (right.value - left.value) * fraction
    }
    function valueAt(qn) {
        return valueAtFrame(frameAtQn(qn), clockCache.lane, baseValue)
    }
    function paint() { if (plot.available) plot.requestPaint() }

    onLaneChanged: { rebuildClockCache(); paint() }
    onSpecChanged: paint()
    onProjectChanged: { rebuildClockCache(); paint() }
    onTimeOriginChanged: paint()
    onVisibleStartQuarterNotesChanged: paint()
    onPixelsPerQuarterChanged: paint()
    onSnapQuarterNotesChanged: paint()
    onPreviewLaneChanged: { rebuildClockCache(); paint() }
    onPreviewEnabledChanged: { rebuildClockCache(); paint() }
    onPreviewDeletedChanged: paint()
    onLaneTopChanged: paint()
    onLaneHeightChanged: paint()
    onBaseValueChanged: paint()
    onAccentChanged: paint()
    Component.onCompleted: { rebuildClockCache(); paint() }
    Connections {
        target: root.studio
        function onProjectChanged() { root.rebuildClockCache(); root.paint() }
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
            if (!root.clockCache.valid) {
                ctx.fillStyle = "#b8c0cb"; ctx.font = "12px sans-serif"; ctx.textBaseline = "top"
                ctx.fillText("时间映射不可用", left + 8, top + 8)
                return
            }

            const start = root.visibleStartQuarterNotes
            const end = start + graphWidth / Math.max(0.000001, root.pixelsPerQuarter)
            const ppq = Math.max(0.000001, root.pixelsPerQuarter)
            const allMeters = root.clockCache.meters || []
            let firstMeter = 0, lastMeter = allMeters.length
            while (firstMeter < lastMeter) {
                const mid = (firstMeter + lastMeter) >> 1
                if (allMeters[mid].endQn <= Math.max(0, start)) firstMeter = mid + 1
                else lastMeter = mid
            }
            const meters = []
            for (let i = firstMeter; i < allMeters.length &&
                    allMeters[i].qn <= end + 1e-9 && meters.length < 4096; ++i)
                meters.push(allMeters[i])
            const drawGridLine = (qn, color, lineWidth) => {
                if (qn < 0 || qn < start - 1e-9 || qn > end + 1e-9) return
                const x = root.timeOrigin + (qn - start) * ppq
                ctx.strokeStyle = color; ctx.lineWidth = lineWidth
                ctx.beginPath(); ctx.moveTo(x, top); ctx.lineTo(x, bottom); ctx.stroke()
            }
            let minorCount = 0
            if (root.snapQuarterNotes > 0) {
                const requested = root.snapQuarterNotes
                const stride = Math.max(1, Math.ceil(5 / (requested * ppq)))
                const firstTick = Math.ceil((Math.max(0, start) - 1e-10) / requested)
                for (let tick = firstTick; tick * requested <= end + 1e-9 && minorCount < 4096;
                     tick += stride) {
                    const qn = Math.round(tick * requested * 960) / 960
                    drawGridLine(qn, "#2a3038", 0.65)
                    ++minorCount
                }
            } else {
                for (const meter of meters) {
                    const segmentStart = Math.max(0, start, meter.qn)
                    const segmentEnd = Math.min(end, meter.endQn)
                    const requested = meter.beatLength / 4
                    const stride = Math.max(1, Math.ceil(5 / (requested * ppq)))
                    const step = requested * stride
                    const first = meter.qn + Math.ceil((segmentStart - meter.qn - 1e-10) / step) * step
                    for (let qn = first; qn < segmentEnd - 1e-9 && minorCount < 4096; qn += step) {
                        drawGridLine(qn, "#2a3038", 0.65)
                        ++minorCount
                    }
                }
            }
            let beatCount = 0
            for (const meter of meters) {
                const segmentStart = Math.max(0, start, meter.qn)
                const segmentEnd = Math.min(end, meter.endQn)
                if (segmentEnd < segmentStart) continue
                const barStride = Math.max(1, Math.ceil(5 / (meter.barLength * ppq)))
                let barIndex = Math.max(0, Math.ceil((segmentStart - meter.qn - 1e-10) /
                    meter.barLength))
                barIndex = Math.ceil(barIndex / barStride) * barStride
                for (let i = barIndex; i < 1000000000 && beatCount < 4096; i += barStride) {
                    const qn = meter.qn + i * meter.barLength
                    if (qn >= segmentEnd - 1e-9) break
                    drawGridLine(qn, "#626b78", 1.4)
                    const x = root.timeOrigin + (qn - start) * ppq
                    if (x < right - 30) {
                        ctx.fillStyle = "#b8c0cb"; ctx.font = "11px monospace"; ctx.textBaseline = "top"
                        ctx.fillText(String(meter.firstBar + i).padStart(2, "0"), x + 4, top + 3)
                    }
                    ++beatCount
                }
                let beatIndex = Math.max(0, Math.ceil((segmentStart - meter.qn - 1e-10) /
                    meter.beatLength))
                const visibleBeatStep = Math.max(1, Math.ceil(2.5 /
                    (meter.beatLength * ppq)))
                beatIndex = Math.ceil(beatIndex / visibleBeatStep) * visibleBeatStep
                for (let i = beatIndex; i < 1000000000 && beatCount < 4096; i += visibleBeatStep) {
                    const qn = meter.qn + i * meter.beatLength
                    if (qn >= segmentEnd - 1e-9) break
                    ++beatCount
                    if (i % meter.numerator === 0) continue
                    drawGridLine(qn, "#454c56", 1)
                }
            }
            for (let i = 1; i < meters.length; ++i)
                drawGridLine(meters[i].qn, "#d5a86b", 1.3)
            for (let i = 0; i <= 4; ++i) {
                const y = top + (bottom - top) * i / 4
                ctx.strokeStyle = i === 0 || i === 4 ? "#424a54" : "#30363f"
                ctx.lineWidth = 0.7
                ctx.beginPath(); ctx.moveTo(left, y); ctx.lineTo(right, y); ctx.stroke()
            }

            const xFor = qn => root.timeOrigin + (qn - start) * ppq
            const yFor = value => root.toY(Number(value))
            const baseY = yFor(root.baseValue)
            const drawCurve = (curve, color, lineWidth, dashed) => {
                const pts = curve?.points || []
                ctx.strokeStyle = color; ctx.lineWidth = lineWidth
                if (dashed && ctx.setLineDash) ctx.setLineDash([6, 4])
                else if (ctx.setLineDash) ctx.setLineDash([])
                ctx.beginPath()
                if (!pts.length) {
                    ctx.moveTo(left, baseY); ctx.lineTo(right, baseY)
                } else {
                    const samples = Math.max(1, Math.min(2048, Math.ceil(graphWidth / 4)))
                    const positions = []
                    for (let i = 0; i <= samples; ++i)
                        positions.push(start + (end - start) * i / samples)
                    const tempos = root.clockCache.tempos || []
                    let tempoIndex = 0, tempoHigh = tempos.length
                    while (tempoIndex < tempoHigh) {
                        const mid = (tempoIndex + tempoHigh) >> 1
                        if (tempos[mid].qn <= start) tempoIndex = mid + 1
                        else tempoHigh = mid
                    }
                    let tempoCount = 0
                    for (let i = tempoIndex; i < tempos.length && tempos[i].qn < end &&
                            tempoCount < 4096; ++i, ++tempoCount)
                        positions.push(tempos[i].qn)
                    let low = 0, high = pts.length
                    while (low < high) {
                        const mid = (low + high) >> 1
                        if (pts[mid].qn < start) low = mid + 1
                        else high = mid
                    }
                    const firstVisible = Math.max(0, low - 1)
                    let endLow = firstVisible, endHigh = pts.length
                    while (endLow < endHigh) {
                        const mid = (endLow + endHigh) >> 1
                        if (pts[mid].qn <= end) endLow = mid + 1
                        else endHigh = mid
                    }
                    const lastVisible = endLow
                    const visibleCount = lastVisible - firstVisible
                    const stride = Math.max(1, Math.ceil(visibleCount / 4096))
                    for (let i = firstVisible; i < lastVisible; i += stride)
                        if (pts[i].qn >= start && pts[i].qn <= end) positions.push(pts[i].qn)
                    if (lastVisible > firstVisible && pts[lastVisible - 1].qn <= end)
                        positions.push(pts[lastVisible - 1].qn)
                    if (Number.isFinite(curve.handoffQn) &&
                            curve.handoffQn > start && curve.handoffQn < end)
                        positions.push(curve.handoffQn)
                    positions.sort((a, b) => a - b)
                    const unique = []
                    for (const qn of positions)
                        if (!unique.length || Math.abs(qn - unique[unique.length - 1]) > 1e-12)
                            unique.push(qn)
                    const at = qn => root.valueAtFrame(root.frameAtQn(qn), curve, root.baseValue)
                    const eventAt = qn => {
                        let lo = 0, hi = pts.length
                        while (lo < hi) {
                            const mid = (lo + hi) >> 1
                            if (pts[mid].qn < qn) lo = mid + 1
                            else hi = mid
                        }
                        return lo < pts.length && Math.abs(pts[lo].qn - qn) < 1e-12
                            ? pts[lo] : null
                    }
                    const firstEvent = eventAt(unique[0])
                    if (firstEvent && firstEvent.frame > 0 &&
                            (curve.interpolation === "step" || firstEvent === pts[0])) {
                        const before = root.valueAtFrame(firstEvent.frame - 1, curve, root.baseValue)
                        ctx.moveTo(xFor(unique[0]), yFor(before))
                        ctx.lineTo(xFor(unique[0]), yFor(at(unique[0])))
                    } else ctx.moveTo(xFor(unique[0]), yFor(at(unique[0])))
                    for (let i = 1; i < unique.length; ++i) {
                        const qn = unique[i]
                        const event = eventAt(qn)
                        if (event && event.frame > 0 &&
                                (curve.interpolation === "step" || event === pts[0])) {
                            const before = root.valueAtFrame(event.frame - 1, curve, root.baseValue)
                            ctx.lineTo(xFor(qn), yFor(before))
                        }
                        if (Number.isFinite(curve.handoffQn) &&
                                Math.abs(curve.handoffQn - qn) < 1e-12 && pts.length) {
                            ctx.lineTo(xFor(qn), yFor(pts[pts.length - 1].value))
                            ctx.lineTo(xFor(qn), baseY)
                        } else {
                            ctx.lineTo(xFor(qn), yFor(at(qn)))
                        }
                    }
                }
                ctx.stroke()
                if (ctx.setLineDash) ctx.setLineDash([])
            }
            const current = root.clockCache.lane
            drawCurve(current, "#ffbd63", 1.5, false)

            if (root.previewEnabled) {
                const preview = root.clockCache.preview || current
                const previewColor = root.previewDeleted ? "#e8b69f" : "#d7c3f2"
                drawCurve(preview, previewColor, 2, true)
                const markPoint = (point, color, removed) => {
                    const x = xFor(point.qn), y = yFor(point.value)
                    if (x < left - 5 || x > right + 5 || y < top - 5 || y > bottom + 5) return
                    ctx.strokeStyle = color; ctx.lineWidth = 1.6
                    if (ctx.setLineDash) ctx.setLineDash([3, 2])
                    ctx.strokeRect(x - 4, y - 4, 8, 8)
                    if (removed) {
                        ctx.beginPath()
                        ctx.moveTo(x - 3, y - 3); ctx.lineTo(x + 3, y + 3)
                        ctx.moveTo(x + 3, y - 3); ctx.lineTo(x - 3, y + 3)
                        ctx.stroke()
                    }
                    if (ctx.setLineDash) ctx.setLineDash([])
                }
                const basePts = current?.points || []
                const previewPts = preview?.points || []
                const firstPointIndex = points => {
                    let low = 0, high = points.length
                    while (low < high) {
                        const mid = (low + high) >> 1
                        if (points[mid].qn < start) low = mid + 1
                        else high = mid
                    }
                    return low
                }
                let baseIndex = firstPointIndex(basePts)
                let previewIndex = firstPointIndex(previewPts)
                let marked = 0
                while (marked < 8192) {
                    const basePoint = baseIndex < basePts.length && basePts[baseIndex].qn <= end
                        ? basePts[baseIndex] : null
                    const previewPoint = previewIndex < previewPts.length &&
                        previewPts[previewIndex].qn <= end ? previewPts[previewIndex] : null
                    if (!basePoint && !previewPoint) break
                    ++marked
                    if (!basePoint) {
                        markPoint(previewPoint, previewColor, false)
                        ++previewIndex
                        continue
                    }
                    if (!previewPoint) {
                        markPoint(basePoint, "#e8b69f", true)
                        ++baseIndex
                        continue
                    }
                    if (Math.abs(basePoint.qn - previewPoint.qn) <= 1e-8) {
                        if (root.previewDeleted ||
                                Math.abs(basePoint.value - previewPoint.value) > 1e-9) {
                            markPoint(basePoint, "#e8b69f", true)
                            if (!root.previewDeleted) markPoint(previewPoint, previewColor, false)
                        }
                        ++baseIndex; ++previewIndex
                    } else if (basePoint.qn < previewPoint.qn) {
                        markPoint(basePoint, "#e8b69f", true)
                        ++baseIndex
                    } else {
                        markPoint(previewPoint, previewColor, false)
                        ++previewIndex
                    }
                }
            }
            ctx.fillStyle = "#c2c9d2"; ctx.font = "10px monospace"; ctx.textBaseline = "top"
            const baseLabel = "BASE  " + S.fmt(root.baseValue, root.spec?.unit)
            if (!current?.points?.length) ctx.fillText(baseLabel, left + 5, Math.max(top + 4, baseY - 13))
            else {
                const firstX = xFor(current.points[0].qn)
                const last = current.points[current.points.length - 1]
                const lastX = xFor(last.qn)
                if (firstX > left + 80) ctx.fillText(baseLabel, left + 5, Math.max(top + 4, baseY - 13))
                if (Number.isFinite(current.handoffQn) &&
                        xFor(current.handoffQn) < right - 80)
                    ctx.fillText(baseLabel, xFor(current.handoffQn) + 4, Math.max(top + 4, baseY - 13))
                else if (lastX < right - 80)
                    ctx.fillText(baseLabel, lastX + 4, Math.max(top + 4, baseY - 13))
            }

            const playX = root.timeOrigin +
                (root.studio.playheadQuarterNotes - start) * root.pixelsPerQuarter
            if (playX >= left && playX <= right) {
                ctx.strokeStyle = "#f2eee5"; ctx.lineWidth = 1.2
                ctx.beginPath(); ctx.moveTo(playX, top); ctx.lineTo(playX, bottom); ctx.stroke()
                ctx.fillStyle = "#f2eee5"
                ctx.beginPath(); ctx.moveTo(playX - 4, top); ctx.lineTo(playX + 4, top)
                ctx.lineTo(playX, top + 6); ctx.closePath(); ctx.fill()
            }
        }
    }
}
