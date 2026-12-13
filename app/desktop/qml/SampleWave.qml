pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import "Style.js" as S

Item {
    id: wave
    required property var pad
    required property var asset
    required property color accent
    required property string contextKey
    required property var studio
    required property var neighbors
    property string status: ''
    required property int freeKey
    property var peaks: []
    property string requestId: ''
    readonly property string viewport: visible && frames && plot.width > 0
        ? JSON.stringify([studio.project?.id, asset.id, asset.content_hash || studio.revisionId, frames, first, last, bins]) : ''
    readonly property real frames: asset?.frames || 0
    readonly property string identity: JSON.stringify([pad?.id, asset?.id, asset?.content_hash, frames])
    readonly property real first: Math.min(leftFrame, Math.max(0, frames - span))
    readonly property real span: Math.max(1, Math.min(frames, frameCount || frames))
    readonly property real last: first + span
    readonly property int bins: Math.min(4096, Math.max(1, Math.ceil(plot.width)), span)
    readonly property real start: preview('start_frame')
    readonly property real end: preview('end_frame')
    readonly property real loopIn: S.clamp(preview('loop_start_frame'), start, end - 1)
    readonly property real loopOut: S.clamp(preview('loop_end_frame'), loopIn + 1, end)
    readonly property bool canCut: cursor > start && cursor < end && freeKey >= 0
    readonly property bool hasCursor: cursor >= 0 && cursor <= frames
    property real cursor: -1
    property real leftFrame: 0
    property real frameCount: 0
    property string handle: ''
    property real draft: 0
    property real initialCursor: -1
    property real initialLeft: 0
    property real initialX: 0
    property real initialValue: 0
    signal trimmed(string field, real frame, bool linked)
    signal sliced(real frame)
    signal invalid(string message)
    function preview(key) { return handle === key ? draft : (pad?.[key] || 0) }
    function position(frame) { return (frame - first) / span * plot.width }
    function clipped(frame) { return S.clamp(position(frame), 0, plot.width) }
    function stamp(frame) {
        const rate = asset?.sample_rate
        if (!rate || span < rate / 100) return frame + ' fr'
        return (frame / rate).toFixed(span >= rate * 20 ? 2 : 3) + ' s'
    }
    function source(x) { return Math.round(first + S.clamp(x / plot.width, 0, 1) * span) }
    function setView(at, length) {
        if (!frames || !Number.isFinite(at) || !Number.isFinite(length)) return
        const count = S.clamp(Math.round(length), 1, frames)
        frameCount = count
        leftFrame = S.clamp(Math.round(at), 0, frames - count)
    }
    function zoom(factor, ratio) {
        const next = S.clamp(Math.round(span * factor), Math.min(8, frames), frames)
        setView(first + ratio * (span - next), next)
    }
    function place(frame) {
        if (!Number.isSafeInteger(frame) || frame < 0 || frame > frames) {
            invalid('切点须为 0 – ' + frames + ' 的整数源帧')
            return
        }
        cursor = frame
        if (cursor < first || cursor > last) setView(cursor - span / 2, span)
    }
    function cancel() {
        if (handle === 'cursor') cursor = initialCursor
        if (handle === 'pan') leftFrame = initialLeft
        handle = ''
    }
    function drag(x, fine) {
        if (!handle) return
        const delta = Math.round((x - initialX) * (fine ? 1 : span / plot.width))
        if (handle === 'pan') {
            leftFrame = S.clamp(initialLeft - delta, 0, frames - span)
        } else if (handle === 'cursor') {
            cursor = S.clamp(initialValue + delta, 0, frames)
        } else {
            const low = handle === 'start_frame' ? 0 : handle === 'end_frame' ? start + 1
                      : handle === 'loop_start_frame' ? start : loopIn + 1
            const high = handle === 'start_frame' ? end - 1 : handle === 'end_frame' ? frames
                       : handle === 'loop_start_frame' ? loopOut - 1 : end
            draft = S.clamp(initialValue + delta, low, high)
        }
    }
    onIdentityChanged: {
        cancel()
        cursor = -1
        leftFrame = 0
        frameCount = 0
    }
    onContextKeyChanged: {
        cancel()
        if (cutEntry?.editing) plot.forceActiveFocus()
    }
    onVisibleChanged: if (!visible) cancel()
    // The request token is invalidated before debouncing zoom/pan. Never
    // stretch an earlier wide view into invented detail at a higher zoom.
    function refresh() {
        requestId = ''
        peaks = []
        status = viewport ? '正在读取源波形…' : '没有可用的源音频'
        if (viewport) request.restart()
        else request.stop()
    }
    onViewportChanged: if (request) refresh()
    Component.onCompleted: refresh()
    Timer {
        id: request
        interval: 55
        onTriggered: {
            if (!wave.viewport) return
            wave.requestId = wave.studio.newEntityId('sampler-wave')
            wave.studio.requestAssetWaveformPeaks(wave.asset.id, wave.requestId, wave.first, wave.last, wave.bins)
        }
    }
    Connections {
        target: wave.studio
        function onWaveformPeaksReady(sourceId, requestId, peaks, firstFrame, frameCount, sourceSampleRate, sourceFrameCount) {
            if (!requestId || requestId !== wave.requestId || sourceId !== wave.asset?.id) return
            wave.requestId = ''
            if (!peaks?.length || firstFrame !== wave.first || frameCount !== wave.span || sourceFrameCount !== wave.frames
                    || (wave.asset.sample_rate && sourceSampleRate !== wave.asset.sample_rate)) {
                wave.status = '波形与源音频不符，点「全貌」重试'
                return
            }
            wave.peaks = peaks
            wave.status = ''
        }
        function onWaveformPeaksFailed(sourceId, requestId, error) {
            if (!requestId || requestId !== wave.requestId || sourceId !== wave.asset?.id) return
            wave.requestId = ''
            wave.status = '点「全貌」重试：' + error
        }
    }

    Rectangle {
        id: plot
        objectName: 'sample.waveform'
        anchors { top: parent.top; left: parent.left; right: parent.right; bottom: strip.top; bottomMargin: 2 }
        color: S.edge
        clip: true
        activeFocusOnTab: true
        border.width: activeFocus ? 1 : 0
        border.color: S.sub
        Accessible.name: '源采样波形。左右键逐帧移动切点，滚轮缩放，中键平移'
        Keys.onEscapePressed: wave.cancel()
        Keys.onLeftPressed: wave.place(Math.max(0, (wave.hasCursor ? wave.cursor : wave.end) - 1))
        Keys.onRightPressed: wave.place(Math.min(wave.frames, (wave.hasCursor ? wave.cursor : wave.start) + 1))
        onActiveFocusChanged: if (!activeFocus) wave.cancel()
        Rectangle {
            x: wave.clipped(wave.start)
            width: Math.max(0, wave.clipped(wave.end) - x)
            height: parent.height
            color: Qt.alpha(wave.accent, 0.09)
        }
        Repeater {
            model: 7
            delegate: Rectangle {
                required property int index
                x: Math.round((index + 1) * plot.width / 8); width: 1; height: plot.height
                color: index === 3 ? S.line : Qt.alpha(S.line, 0.45)
            }
        }
        Rectangle { width: parent.width; height: 1; y: Math.floor(parent.height / 2); color: S.line }
        Canvas {
            id: trace
            anchors.fill: parent
            readonly property var binsData: wave.peaks
            readonly property bool stereo: (wave.asset?.channels || 0) >= 2
            readonly property real viewStart: wave.first
            readonly property real viewLength: wave.span
            readonly property bool dual: stereo && height >= 142
            readonly property color tint: wave.accent
            onBinsDataChanged: requestPaint()
            onDualChanged: requestPaint()
            onViewStartChanged: requestPaint()
            onViewLengthChanged: requestPaint()
            onTintChanged: requestPaint()
            onPaint: {
                const c = getContext('2d')
                c.reset()
                if (!binsData.length) return
                const h = height * (dual ? 0.205 : 0.43)
                c.fillStyle = tint
                function bar(x, w, middle, low, high) {
                    const lo = S.clamp(low, -1, 1)
                    const hi = S.clamp(high, -1, 1)
                    c.fillRect(x, middle - h * hi, Math.max(1, w), Math.max(1, h * (hi - lo)))
                }
                for (let i = 0; i < binsData.length; ++i) {
                    const b = binsData[i]
                    const x = (b.start_frame - viewStart) * width / viewLength
                    const w = b.frames * width / viewLength
                    if (dual) {
                        bar(x, w, height * 0.25, b.min_left, b.max_left)
                        bar(x, w, height * 0.75, b.min_right, b.max_right)
                    } else if (stereo) {
                        bar(x, w, height * 0.5, Math.min(b.min_left, b.min_right), Math.max(b.max_left, b.max_right))
                    } else bar(x, w, height * 0.5, b.min_left, b.max_left)
                }
            }
        }
        Canvas {
            anchors.fill: parent
            readonly property real begin: wave.position(wave.start)
            readonly property real finish: wave.position(wave.end)
            readonly property real attackEnd: Math.min(finish, wave.position(wave.start + (wave.pad?.fade_in_frames || 0)))
            readonly property real releaseStart: Math.max(begin, wave.position(wave.end - (wave.pad?.fade_out_frames || 0)))
            readonly property var cuts: wave.neighbors
            onCutsChanged: requestPaint()
            onBeginChanged: requestPaint()
            onFinishChanged: requestPaint()
            onAttackEndChanged: requestPaint()
            onReleaseStartChanged: requestPaint()
            onPaint: {
                const c = getContext('2d')
                c.reset()
                c.fillStyle = Qt.alpha(S.edge, 0.71)
                c.fillRect(0, 0, Math.max(0, begin), height)
                c.fillRect(finish, 0, Math.max(0, width - finish), height)
                c.strokeStyle = S.ink
                c.lineWidth = 1.5
                function fade(a, b) {
                    if (a === b) return
                    c.beginPath()
                    c.moveTo(a, height - 3); c.lineTo(b, 3); c.stroke()
                    c.lineTo(a, 3); c.closePath(); c.fill()
                }
                fade(begin, attackEnd)
                fade(finish, releaseStart)
                c.fillStyle = Qt.alpha(S.sub, 0.48)
                for (const p of cuts) {
                    for (const f of [p.start_frame, p.end_frame]) {
                        if (f < wave.first || f > wave.last) continue
                        const x = Math.round(wave.position(f))
                        for (let y = 0; y < height; y += 8) c.fillRect(x, y, 1, 4)
                    }
                }
            }
        }
        Rectangle {
            visible: !!wave.pad?.loop
            x: wave.clipped(wave.loopIn)
            width: Math.max(0, wave.clipped(wave.loopOut) - x)
            height: 3; y: parent.height - height; color: S.mint
        }
        Repeater {
            model: 4
            delegate: Rectangle {
                id: marker
                required property int index
                readonly property bool loop: index > 1
                readonly property bool isEnd: index % 2 === 1
                readonly property real frame: loop ? isEnd ? wave.loopOut : wave.loopIn : isEnd ? wave.end : wave.start
                visible: (!loop || !!wave.pad?.loop) && frame >= wave.first && frame <= wave.last
                width: 2; height: plot.height * (loop ? 0.55 : 0.78)
                x: Math.round(wave.position(frame)) - (isEnd ? 2 : 0)
                y: loop ? plot.height - height : 0
                color: loop ? S.mint : S.amber
                Rectangle {
                    width: 10; height: 8; color: parent.color
                    x: marker.isEnd ? -8 : 0; y: marker.loop ? marker.height - height : 0
                }
            }
        }
        Rectangle {
            visible: wave.hasCursor && wave.cursor >= wave.first && wave.cursor <= wave.last
            x: Math.round(wave.position(wave.cursor)); width: 1; height: parent.height
            color: S.ink
            Rectangle { width: 7; height: 7; x: -3; y: 2; rotation: 45; color: S.ink }
        }
        Ink {
            visible: !wave.peaks.length && !!wave.status
            anchors.centerIn: parent
            width: parent.width - 32; horizontalAlignment: Text.AlignHCenter
            color: S.sub; text: wave.status
        }
        Repeater {
            model: plot.height >= 115 && wave.peaks.length ? (plot.width >= 760 ? 7 : 3) : 0
            delegate: Ink {
                required property int index
                readonly property real at: (index + 1) / (plot.width >= 760 ? 8 : 4)
                readonly property string label: wave.stamp(Math.round(wave.first + wave.span * at))
                x: Math.round(plot.width * at - width / 2)
                y: 3; height: 17; width: Math.min(implicitWidth, plot.width / 4 - 6)
                text: label; numeric: true; font.pixelSize: 11; color: S.sub
                style: Text.Outline; styleColor: S.edge
                horizontalAlignment: Text.AlignHCenter
            }
        }
        MouseArea {
            id: hit
            anchors.fill: parent
            enabled: wave.frames > 0
            hoverEnabled: true
            acceptedButtons: Qt.LeftButton | Qt.MiddleButton
            preventStealing: true
            cursorShape: wave.handle === 'pan' ? Qt.ClosedHandCursor
                        : nearest(mouseX, mouseY) === 'cursor' ? Qt.CrossCursor : Qt.SizeHorCursor
            function nearest(x, y) {
                const loop = !!wave.pad?.loop && y > height * 0.55
                const a = Math.abs(x - wave.position(loop ? wave.loopIn : wave.start))
                const b = Math.abs(x - wave.position(loop ? wave.loopOut : wave.end))
                if (Math.min(a, b) > 10) return 'cursor'
                if (loop) return a <= b ? 'loop_start_frame' : 'loop_end_frame'
                return a <= b ? 'start_frame' : 'end_frame'
            }
            onWheel: event => {
                if (wave.handle) return
                const d = event.angleDelta.y || event.pixelDelta.y
                if (d) wave.zoom(d > 0 ? 0.5 : 2, event.x / width)
                else wave.setView(wave.first - (event.angleDelta.x || event.pixelDelta.x) * wave.span / width, wave.span)
                event.accepted = true
            }
            property bool linked
            onPressed: event => {
                plot.forceActiveFocus()
                linked = !!(event.modifiers & Qt.ControlModifier)
                const key = event.button === Qt.MiddleButton ? 'pan' : nearest(event.x, event.y)
                wave.initialX = event.x
                wave.initialCursor = wave.cursor
                wave.initialLeft = wave.first
                wave.initialValue = key === 'pan' || key === 'cursor' ? wave.source(event.x) : wave.pad[key]
                wave.draft = wave.initialValue
                wave.handle = key
                wave.drag(event.x, false)
            }
            onPositionChanged: event => wave.drag(event.x, !!(event.modifiers & Qt.ShiftModifier))
            onReleased: {
                const key = wave.handle
                wave.handle = ''
                if (key && key !== 'pan' && key !== 'cursor' && wave.draft !== wave.initialValue)
                    wave.trimmed(key, wave.draft, linked)
            }
            onCanceled: wave.cancel()
            ToolTip.visible: containsMouse && !pressed
            ToolTip.delay: 700
            ToolTip.text: '拖金色端点裁剪，按 Ctrl 联动相邻切片，拖绿色端点调循环。\n点击设切点，滚轮缩放，中键平移，Shift 微调'
        }
    }
    Row {
        id: strip
        anchors { left: parent.left; bottom: parent.bottom }
        spacing: 3
        height: 24
        Ink { height: parent.height; text: '切点'; color: S.sub; font.pixelSize: 12 }
        Entry {
            id: cutEntry
            objectName: 'sample.cursor'
            width: Math.max(101, 12 + String(wave.frames).length * 8); height: parent.height
            singleClick: true; numeric: true; pixels: 12
            base: S.recess
            value: wave.hasCursor ? String(wave.cursor) : ''
            display: value || '—'
            hint: '点击波形定位，或输入源帧编号'
            onCommit: text => wave.place(Number(text))
        }
        Pad {
            objectName: 'sample.split'
            label: '切开'; height: parent.height; pixels: 12
            enabled: wave.canCut; checked: enabled
            hint: wave.freeKey < 0 ? '没有可用的等音高映射键' : '原键保留左段，右段分配给 MIDI ' + wave.freeKey
            onClicked: wave.sliced(wave.cursor)
        }
    }
    Row {
        id: zoomTools
        anchors { right: parent.right; bottom: parent.bottom }
        spacing: 2; height: strip.height
        Pad {
            objectName: 'sample.zoomOut'; icon: 'minus'; flat: true; height: parent.height
            hint: '缩小波形'; enabled: wave.span < wave.frames
            onClicked: wave.zoom(2, 0.5)
        }
        Pad {
            objectName: 'sample.zoomIn'; icon: 'plus'; flat: true; height: parent.height
            hint: '以切点为中心放大'; enabled: wave.span > 8
            onClicked: wave.zoom(0.5, wave.hasCursor ? S.clamp((wave.cursor - wave.first) / wave.span, 0, 1) : 0.5)
        }
        Pad {
            objectName: 'sample.fitSlice'; label: '选区'; height: parent.height; pixels: 12
            hint: '放大当前切片'; onClicked: wave.setView(wave.start, wave.end - wave.start)
        }
        Pad {
            objectName: 'sample.fitAll'; label: '全貌'; height: parent.height; pixels: 12
            hint: '显示整个源文件'
            onClicked: {
                wave.setView(0, wave.frames)
                if (!wave.peaks.length && !wave.requestId) wave.refresh()
            }
        }
    }
    Ink {
        anchors { left: strip.right; right: zoomTools.left; leftMargin: 6; rightMargin: 6; bottom: parent.bottom }
        height: strip.height; visible: width >= 68
        numeric: true; font.pixelSize: 11; horizontalAlignment: Text.AlignHCenter
        color: wave.handle ? S.amber : S.sub
        text: wave.handle && wave.handle !== 'pan' && wave.handle !== 'cursor' ? String(wave.draft)
            : hit.containsMouse ? wave.source(hit.mouseX) + ' fr' : '[' + wave.first + ', ' + wave.last + ')'
    }
}
