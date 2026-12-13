pragma ComponentBehavior: Bound
import QtQuick
import "Style.js" as S

Item {
    id: root
    required property var studio
    property real densityScale: 1
    property var peaks: []
    property string sourceKey: ""
    property string peaksSourceKey: ""
    property real peaksFirstFrame: 0
    property real peaksFrameCount: 0
    property real peaksSourceFrameCount: 0
    property real peaksSourceSampleRate: 0
    property real sourceFrames: 0
    property real sourceSampleRate: 48000
    property real viewStartFrame: 0
    property real framesPerPixel: 1
    property real selectionStartFrame: 0
    property real selectionEndFrame: 0
    property real downbeatFrame: -1
    property bool markDownbeat: false
    property color accent: S.amber
    readonly property bool hasPeaks: sourceKey !== "" && peaksSourceKey === sourceKey
                                      && Array.isArray(peaks) && peaks.length > 0
                                      && peaksFirstFrame === 0 && peaksFrameCount === sourceFrames
                                      && peaksSourceFrameCount === sourceFrames
                                      && peaksSourceSampleRate === sourceSampleRate
    property string gesture: ""
    property real gestureStart: 0
    property real savedStart: 0
    property real savedEnd: 0

    signal selectionEdited(real startFrame, real endFrame)
    signal downbeatRequested(real frame)
    signal viewportChanged(real startFrame, real framesPerPixel)
    signal selectionGestureBegan()

    objectName: "audio.sourceWaveform"
    implicitHeight: Math.round(170 * densityScale)
    clip: true

    function frameAt(x) {
        return Math.max(0, Math.min(sourceFrames, viewStartFrame + Math.max(0, x) * framesPerPixel))
    }
    function frameX(frame) { return (frame - viewStartFrame) / Math.max(0.000001, framesPerPixel) }
    function redraw() { waveCanvas.requestPaint() }
    function zoomAt(factor, anchorX) {
        if (sourceFrames <= 0 || width <= 0) return
        const oldScale = Math.max(1, framesPerPixel)
        const anchor = viewStartFrame + Math.max(0, Math.min(width, anchorX)) * oldScale
        const nextScale = Math.max(1, Math.min(sourceFrames, oldScale * factor))
        const nextStart = Math.max(0, Math.min(Math.max(0, sourceFrames - width * nextScale),
                                               anchor - Math.max(0, Math.min(width, anchorX)) * nextScale))
        framesPerPixel = nextScale
        viewStartFrame = nextStart
        viewportChanged(viewStartFrame, framesPerPixel)
    }
    function fitSource() {
        if (sourceFrames <= 0 || width <= 0) return
        viewStartFrame = 0
        framesPerPixel = Math.max(1, sourceFrames / Math.max(1, width))
        viewportChanged(viewStartFrame, framesPerPixel)
    }
    function clampFrame(frame) { return Math.max(0, Math.min(Math.max(0, sourceFrames), Math.round(frame))) }
    function commitSelection(start, end) {
        let a = clampFrame(start), b = clampFrame(end)
        if (b < a) { const swap = a; a = b; b = swap }
        if (sourceFrames > 0 && b === a) b = Math.min(sourceFrames, a + 1)
        selectionStartFrame = a
        selectionEndFrame = b
        selectionEdited(a, b)
    }
    function updateDrag(frame) {
        const f = clampFrame(frame)
        if (gesture === "start") selectionStartFrame = Math.min(f, selectionEndFrame - 1)
        else if (gesture === "end") selectionEndFrame = Math.max(f, selectionStartFrame + 1)
        else if (gesture === "select") {
            selectionStartFrame = Math.min(gestureStart, f)
            selectionEndFrame = Math.max(gestureStart, f)
            if (selectionEndFrame === selectionStartFrame)
                selectionEndFrame = Math.min(sourceFrames, selectionStartFrame + 1)
        }
        redraw()
    }

    Canvas {
        id: waveCanvas
        anchors.fill: parent
        renderTarget: Canvas.FramebufferObject
        onPaint: {
            const ctx = getContext("2d")
            ctx.clearRect(0, 0, width, height)
            ctx.fillStyle = "#171a1f"
            ctx.fillRect(0, 0, width, height)
            const mid = height * 0.57
            const amp = Math.max(1, height * 0.36)
            ctx.strokeStyle = "#343a43"
            ctx.lineWidth = 1
            ctx.beginPath(); ctx.moveTo(0, mid); ctx.lineTo(width, mid); ctx.stroke()
            ctx.fillStyle = "#8d949f"
            ctx.font = "10px monospace"
            ctx.fillText("L", 4, height * 0.31)
            ctx.fillText("R", 4, height * 0.70)

            if (root.hasPeaks && root.sourceFrames > 0) {
                const count = root.peaks.length
                const leftMid = height * 0.37
                const rightMid = height * 0.76
                const channelAmp = Math.max(1, height * 0.18)
                for (let i = 0; i < count; ++i) {
                    const item = root.peaks[i]
                    if (!item || typeof item !== "object") continue
                    const loFrame = Number(item.start_frame)
                    const frames = Number(item.frames)
                    const hiFrame = loFrame + frames
                    const minLeft = Number(item.min_left), maxLeft = Number(item.max_left)
                    const minRight = Number(item.min_right), maxRight = Number(item.max_right)
                    if (![loFrame, frames, minLeft, maxLeft, minRight, maxRight].every(Number.isFinite) || frames <= 0) continue
                    if (hiFrame < root.viewStartFrame || loFrame > root.viewStartFrame + width * root.framesPerPixel) continue
                    const x1 = Math.max(0, (loFrame - root.viewStartFrame) / root.framesPerPixel)
                    const x2 = Math.min(width, (hiFrame - root.viewStartFrame) / root.framesPerPixel)
                    if (x2 <= x1) continue
                    const leftTop = leftMid - Math.max(-1, Math.min(1, maxLeft)) * channelAmp
                    const leftBottom = leftMid - Math.max(-1, Math.min(1, minLeft)) * channelAmp
                    const rightTop = rightMid - Math.max(-1, Math.min(1, maxRight)) * channelAmp
                    const rightBottom = rightMid - Math.max(-1, Math.min(1, minRight)) * channelAmp
                    ctx.fillStyle = "#83d9c1"
                    ctx.fillRect(x1, leftTop, Math.max(1, x2 - x1), Math.max(1, leftBottom - leftTop))
                    ctx.fillStyle = "#73bde1"
                    ctx.fillRect(x1, rightTop, Math.max(1, x2 - x1), Math.max(1, rightBottom - rightTop))
                }
            }

            if (root.sourceFrames > 0) {
                const left = Math.max(0, Math.min(width, root.frameX(root.selectionStartFrame)))
                const right = Math.max(0, Math.min(width, root.frameX(root.selectionEndFrame)))
                if (root.selectionEndFrame > root.selectionStartFrame) {
                    ctx.fillStyle = "rgba(255,189,99,0.10)"
                    ctx.fillRect(left, 0, Math.max(0, right - left), height)
                    ctx.strokeStyle = root.accent
                    ctx.lineWidth = 1.5
                    ctx.beginPath(); ctx.moveTo(left, 0); ctx.lineTo(left, height); ctx.moveTo(right, 0); ctx.lineTo(right, height); ctx.stroke()
                    ctx.fillStyle = root.accent
                    ctx.fillRect(left - 4, 4, 8, Math.max(10, height - 8))
                    ctx.fillRect(right - 4, 4, 8, Math.max(10, height - 8))
                }
                if (root.downbeatFrame >= 0) {
                    const marker = root.frameX(root.downbeatFrame)
                    if (marker >= 0 && marker <= width) {
                        ctx.strokeStyle = "#c2a2ff"
                        ctx.lineWidth = 2
                        ctx.beginPath(); ctx.moveTo(marker, 0); ctx.lineTo(marker, height); ctx.stroke()
                        ctx.fillStyle = "#c2a2ff"
                        ctx.font = "11px sans-serif"
                        ctx.fillText("強拍", Math.min(width - 36, marker + 5), 15)
                    }
                }
                const visibleSeconds = width * root.framesPerPixel / Math.max(1, root.sourceSampleRate)
                const tickSeconds = visibleSeconds > 80 ? 10 : visibleSeconds > 35 ? 5 : visibleSeconds > 14 ? 2 : visibleSeconds > 6 ? 1 : visibleSeconds > 2 ? 0.5 : 0.1
                const firstSeconds = Math.max(0, root.viewStartFrame / root.sourceSampleRate)
                const lastSeconds = (root.viewStartFrame + width * root.framesPerPixel) / root.sourceSampleRate
                const firstTick = Math.ceil(firstSeconds / tickSeconds) * tickSeconds
                ctx.font = "10px monospace"
                ctx.fillStyle = "#abb1bb"
                ctx.strokeStyle = "rgba(171,177,187,0.23)"
                ctx.lineWidth = 1
                for (let sec = firstTick; sec <= lastSeconds && sec < root.sourceFrames / root.sourceSampleRate; sec += tickSeconds) {
                    const x = (sec * root.sourceSampleRate - root.viewStartFrame) / root.framesPerPixel
                    ctx.beginPath(); ctx.moveTo(x, 0); ctx.lineTo(x, 7); ctx.stroke()
                    ctx.fillText(sec.toFixed(tickSeconds < 1 ? 1 : 0) + "s", x + 3, 15)
                }
            }
        }
    }

    MouseArea {
        id: pointer
        anchors.fill: parent
        enabled: root.sourceFrames > 0
        acceptedButtons: Qt.LeftButton | Qt.RightButton
        preventStealing: true
        cursorShape: root.markDownbeat ? Qt.CrossCursor : Qt.SizeHorCursor
        onPressed: mouse => {
            if (mouse.button === Qt.RightButton || root.markDownbeat) {
                root.gesture = "marker"
                return
            }
            root.savedStart = root.selectionStartFrame
            root.savedEnd = root.selectionEndFrame
            root.gestureStart = root.frameAt(mouse.x)
            const sx = root.frameX(root.selectionStartFrame), ex = root.frameX(root.selectionEndFrame)
            if (root.selectionEndFrame > root.selectionStartFrame && Math.abs(mouse.x - sx) <= 10) root.gesture = "start"
            else if (root.selectionEndFrame > root.selectionStartFrame && Math.abs(mouse.x - ex) <= 10) root.gesture = "end"
            else root.gesture = "select"
            root.selectionGestureBegan()
            if (root.gesture === "select") root.updateDrag(root.gestureStart)
        }
        onPositionChanged: mouse => {
            if (pressed && root.gesture !== "marker") root.updateDrag(root.frameAt(mouse.x))
        }
        onReleased: mouse => {
            if (root.gesture === "marker") root.downbeatRequested(root.frameAt(mouse.x))
            else root.commitSelection(root.selectionStartFrame, root.selectionEndFrame)
            root.gesture = ""
        }
        onCanceled: {
            if (root.gesture !== "marker") { root.selectionStartFrame = root.savedStart; root.selectionEndFrame = root.savedEnd }
            root.gesture = ""
            root.redraw()
        }
        onWheel: wheel => {
            root.zoomAt(wheel.angleDelta.y > 0 ? 0.8 : 1.25, wheel.x)
            wheel.accepted = true
        }
    }

    onWidthChanged: redraw()
    onHeightChanged: redraw()
    onPeaksChanged: redraw()
    onSourceKeyChanged: redraw()
    onPeaksSourceKeyChanged: redraw()
    onSourceFramesChanged: { redraw(); if (sourceFrames > 0 && framesPerPixel <= 1) fitSource() }
    onSourceSampleRateChanged: redraw()
    onViewStartFrameChanged: redraw()
    onFramesPerPixelChanged: redraw()
    onSelectionStartFrameChanged: redraw()
    onSelectionEndFrameChanged: redraw()
    onDownbeatFrameChanged: redraw()
    onAccentChanged: redraw()
}
