pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import "Style.js" as S

Rectangle {
    id: root
    required property url imageUrl
    required property var imageInfo
    required property real marker
    signal marked(real frame)
    signal matchRequested()
    property bool canMatch: false
    property real arrangementOrigin: 0
    property real arrangementStartX: 0
    property real arrangementEndX: 0
    property bool alignRulers: false
    readonly property real rulerLeft: scroll.x - scroll.contentX
    readonly property real rulerWidth: scroll.contentWidth
    readonly property bool aligned: graph && canMatch && Math.abs(rulerLeft - arrangementStartX) < 1
                                    && Math.abs(rulerLeft + rulerWidth - arrangementEndX) < 1
    objectName: "analysis.viewer"
    color: S.recess
    clip: true

    readonly property var axis: imageInfo?.coordinate_transform || ({})
    readonly property var plot: axis.plot
    readonly property bool timed: axis.x_role === "time" && axis.pixels_per_frame > 0 && !!plot
    // Only crop plots with known physical axes. Device labels and phase
    // geometry must retain their native aspect and all original annotations.
    property bool original: false
    readonly property bool graph: timed && !original && (axis.view === "waveform" || axis.view === "spectrum")
    readonly property bool tiny: height < 175
    readonly property real scaleY: chart.sourceSize.height ? chart.height / chart.sourceSize.height : 1
    readonly property var labels: {
        if (!graph || !loaded) return []
        const out = []
        function tick(text, value) {
            const y = chart.y + value * root.scaleY - scroll.contentY
            if (y >= 2 && y <= scroll.height - 2) out.push({label:text, y:y})
        }
        if (axis.view === "waveform") {
            for (const lane of axis.lanes || []) {
                tick(lane.channel, lane.y_origin)
                if (scroll.contentHeight >= 240) {
                    tick("+1", lane.y_origin + lane.pixels_per_fs)
                    tick("−1", lane.y_origin - lane.pixels_per_fs)
                }
            }
        } else {
            const f = axis.frequency
            const steps = scroll.contentHeight > 290 ? [20,50,100,200,500,1000,2000,5000,10000,20000]
                        : scroll.contentHeight > 140 ? [50,200,1000,5000,20000] : [100,5000]
            if (f) for (const hz of steps)
                tick(hz >= 1000 ? hz / 1000 + "k" : String(hz), f.y_origin + Math.log2(hz / f.min) * f.pixels_per_octave)
        }
        return out
    }
    readonly property bool loaded: chart.status === Image.Ready
    readonly property bool over: loaded && pointer.containsMouse
    readonly property real px: over ? pointer.mouseX / factor : -1
    readonly property real py: over ? pointer.mouseY / scaleY : -1
    readonly property bool inside: over && !!plot && px >= plot[0] && px < plot[0] + plot[2]
                                   && py >= plot[1] && py < plot[1] + plot[3]
    readonly property real frame: timed && inside ? frameAt(px) : -1
    readonly property real factor: chart.sourceSize.width ? chart.width / chart.sourceSize.width : 1
    readonly property real nativeScale: chart.sourceSize.width && chart.sourceSize.height
        ? Math.min(scroll.width / chart.sourceSize.width, scroll.height / chart.sourceSize.height) : 1
    readonly property real maxZoom: Math.max(4, 1 / Math.max(0.02, nativeScale))
    property real zoom: 1
    readonly property var hotspot: {
        if (!over) return null
        const spots = imageInfo?.hotspots || []
        // Later-painted objects obscure earlier ones, e.g. a device on a track row.
        for (let i = spots.length - 1; i >= 0; --i) {
            const h = spots[i]
            if (px >= h.x && py >= h.y && px < h.x + h.width && py < h.y + h.height) return h
        }
        return null
    }
    readonly property string cursorText: {
        let parts = []
        if (frame >= 0) {
            parts.push("帧 " + frame)
            if (axis.sample_rate > 0) parts.push((frame / axis.sample_rate).toFixed(5) + " s")
            const freq = axis.frequency
            if (freq?.scale === "log2")
                parts.push((freq.min * Math.pow(2, (py - freq.y_origin) / freq.pixels_per_octave)).toFixed(1) + " Hz")
            if (axis.view === "waveform") {
                const lane = axis.lanes?.[py < plot[1] + plot[3] / 2 ? 0 : 1]
                if (lane?.pixels_per_fs) parts.push(lane.channel + " 轴 " + ((py - lane.y_origin) / lane.pixels_per_fs).toFixed(3) + " FS")
            }
        }
        if (hotspot) {
            if (hotspot.pitch !== undefined) parts.push("MIDI " + hotspot.pitch)
            for (const key of ["note_id", "automation_id", "device_id", "track_id", "clip_id"])
                if (hotspot[key]) parts.push(hotspot[key])
        }
        if (!parts.length && marker >= 0) parts.push("标记帧 " + marker)
        if (!parts.length && graph && axis.stft)
            parts.push(axis.stft.window + "  " + axis.stft.fft_size + "  /  " + axis.stft.hop_size + " 帧  ·  "
                       + axis.stft.color_dbfs.join(" 至 ") + " dBFS" + (axis.stft.unmeasured_columns ? "  ·  灰色空隙未测量" : ""))
        if (!parts.length && loaded) parts.push(timed ? "单击标记 · Shift 再点选区 · Ctrl + 滚轮缩放" : "Ctrl + 滚轮缩放 · 拖动平移")
        if (axis.hotspots_truncated) parts.push("热点未全列")
        return parts.join("   ·   ")
    }
    signal spanSelected(real startFrame, real endFrame)
    function frameAt(x) {
        return S.clamp(axis.frame_start + Math.floor((x - axis.x_origin) / axis.pixels_per_frame),
                       axis.frame_start, axis.frame_end - 1)
    }
    function magnify(value, x, y) {
        const scale = S.clamp(value, 1, maxZoom)
        const fx = (scroll.contentX + x - chart.x) / Math.max(1, chart.width)
        const fy = (scroll.contentY + y - chart.y) / Math.max(1, chart.height)
        zoom = scale
        scroll.contentX = S.clamp(chart.x + fx * chart.width - x, 0, scroll.contentWidth - scroll.width)
        scroll.contentY = S.clamp(chart.y + fy * chart.height - y, 0, scroll.contentHeight - scroll.height)
    }
    function zoomCenter(value) { magnify(value, scroll.width / 2, scroll.height / 2) }
    function step(n) {
        if (!timed || !loaded) return
        marked(S.clamp(marker < 0 ? axis.frame_start : marker + n, axis.frame_start, axis.frame_end - 1))
    }
    Item {
        visible: root.graph && root.loaded
        anchors.fill: parent
        Ink {
            x: 4; width: scroll.x - 10; height: scroll.y
            text: root.axis.view === "spectrum" ? "Hz" : "FS"
            color: S.sub; horizontalAlignment: Text.AlignRight; font.pixelSize: 12
        }
        Repeater {
            model: root.labels
            Ink {
                required property var modelData
                x: 4; width: scroll.x - 11; height: 16
                y: scroll.y + modelData.y - 8
                text: modelData.label; horizontalAlignment: Text.AlignRight
                color: text === "L" ? S.mint : text === "R" ? S.lilac : S.sub
                numeric: true; font.pixelSize: 12
            }
        }
        Repeater {
            id: stamps
            model: root.graph && root.loaded ? Math.max(2, Math.floor(scroll.width / 155) + 1) : 0
            Item {
                required property int index
                readonly property real pos: index * scroll.width / (stamps.count - 1)
                readonly property real frame: Math.round(root.axis.frame_start
                    + (pos + scroll.contentX) / scroll.contentWidth * (root.axis.frame_end - root.axis.frame_start))
                x: scroll.x + pos
                Rectangle { y: scroll.y - 4; width: 1; height: 4; color: S.sub }
                Ink {
                    x: parent.index === 0 ? 0 : parent.index === stamps.count - 1 ? -width : -width / 2
                    height: scroll.y - 3; numeric: true; font.pixelSize: 12; color: S.ink
                    text: parent.frame + " 帧"
                }
                Ink {
                    visible: !root.tiny
                    x: parent.index === 0 ? 0 : parent.index === stamps.count - 1 ? -width : -width / 2
                    y: scroll.y + scroll.height; height: 23; numeric: true; font.pixelSize: 12; color: S.sub
                    text: (parent.frame / root.axis.sample_rate).toFixed(4) + " s"
                }
            }
        }
    }
    Flickable {
        id: scroll
        anchors.fill: parent
        anchors.topMargin: root.graph ? 24 : 0
        anchors.leftMargin: root.graph ? root.alignRulers && root.canMatch ? S.clamp(root.arrangementOrigin, 48, root.width - 250) : 48 : 0
        anchors.rightMargin: root.graph ? 13 : 0
        anchors.bottomMargin: root.graph && !root.tiny ? 57 : 34
        contentWidth: root.graph ? width * root.zoom : Math.max(width, chart.sourceSize.width * root.nativeScale * root.zoom)
        contentHeight: root.graph ? height * root.zoom : Math.max(height, chart.sourceSize.height * root.nativeScale * root.zoom)
        clip: true
        boundsBehavior: Flickable.StopAtBounds
        activeFocusOnTab: root.loaded
        Keys.onLeftPressed: root.step(-1)
        Keys.onRightPressed: root.step(1)
        ScrollBar.horizontal: ScrollBar { height: 7 }
        ScrollBar.vertical: ScrollBar { width: 7 }
        Image {
            id: chart
            objectName: "analysis.image"
            x: root.graph ? -root.plot[0] * root.factor : (scroll.contentWidth - width) / 2
            y: root.graph ? -root.plot[1] * root.scaleY : (scroll.contentHeight - height) / 2
            width: sourceSize.width * (root.graph ? scroll.width / root.plot[2] : root.nativeScale) * root.zoom
            height: sourceSize.height * (root.graph ? scroll.height / root.plot[3] : root.nativeScale) * root.zoom
            source: root.imageUrl
            asynchronous: true
            cache: false
            mipmap: true
            smooth: width < sourceSize.width * 1.5
            Rectangle {
                visible: root.loaded && root.timed && root.marker >= root.axis.frame_start && root.marker < root.axis.frame_end
                x: visible ? Math.floor((root.axis.x_origin + (root.marker - root.axis.frame_start) * root.axis.pixels_per_frame) * root.factor) : 0
                y: (root.plot?.[1] || 0) * root.scaleY
                width: 1; height: (root.plot?.[3] || 0) * root.scaleY
                color: S.amber; opacity: 0.75
            }
            Rectangle {
                visible: root.frame >= 0
                x: Math.floor(pointer.mouseX)
                y: (root.plot?.[1] || 0) * root.scaleY
                width: 1; height: (root.plot?.[3] || 0) * root.scaleY
                color: S.ink; opacity: 0.77
            }
            Rectangle {
                visible: root.frame >= 0 && !!root.axis.frequency
                x: (root.plot?.[0] || 0) * root.factor
                y: Math.floor(pointer.mouseY)
                width: (root.plot?.[2] || 0) * root.factor; height: 1
                color: S.ink; opacity: 0.77
            }
            MouseArea {
                id: pointer
                anchors.fill: parent
                hoverEnabled: true
                cursorShape: root.frame >= 0 ? Qt.CrossCursor : root.zoom > 1 ? Qt.OpenHandCursor : Qt.ArrowCursor
                onClicked: mouse => {
                    scroll.forceActiveFocus(Qt.MouseFocusReason)
                    if (root.frame < 0) return
                    if ((mouse.modifiers & Qt.ShiftModifier) && root.marker >= 0)
                        root.spanSelected(Math.min(root.marker, root.frame), Math.max(root.marker, root.frame) + 1)
                    else root.marked(root.frame)
                }
                onWheel: wheel => {
                    if (!(wheel.modifiers & Qt.ControlModifier)) { wheel.accepted = false; return }
                    const pos = chart.mapToItem(scroll, wheel.x, wheel.y)
                    root.magnify(root.zoom * (wheel.angleDelta.y > 0 ? 1.25 : 0.8), pos.x, pos.y)
                }
            }
        }
        Rectangle {
            parent: scroll
            anchors.fill: parent
            color: "transparent"; border.color: S.amber; visible: scroll.activeFocus
        }
    }
    Ink {
        anchors.centerIn: parent
        visible: !root.loaded
        text: chart.status === Image.Loading ? "读取图像…" : chart.status === Image.Error ? "图像不可用，请重新分析" : "此观测未提供图像"
        color: chart.status === Image.Error ? S.red : S.sub
    }
    Rectangle {
        anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
        height: 34; color: S.panel
        Ink {
            objectName: "analysis.coordinates"
            x: 8; width: zoomRow.x - 14; height: parent.height
            text: root.cursorText
            color: root.frame >= 0 ? S.amber : S.sub
            font.pixelSize: 12
            ToolTip.text: text
            ToolTip.visible: truncated && cue.hovered
            HoverHandler { id: cue }
        }
        Row {
            id: zoomRow
            anchors.right: parent.right; anchors.rightMargin: 5; y: 3
            enabled: root.loaded
            Pad {
                objectName: "analysis.align"
                visible: root.graph && root.canMatch
                checked: root.aligned; pixels: 12; flat: true; icon: "link"
                label: root.width < 635 ? "" : root.aligned ? "已对齐" : "对齐编曲"
                hint: "将编曲视口对齐到分析帧标尺，不移动播放头。亮起表示实际坐标一致。"
                onClicked: root.matchRequested()
            }
            Pad {
                objectName: "analysis.original"
                visible: root.timed && (root.axis.view === "waveform" || root.axis.view === "spectrum")
                label: root.original ? "标尺" : "原图"; pixels: 12; flat: true
                hint: "切换分析图原始标注或可读帧标尺"
                onClicked: { root.original = !root.original; root.zoomCenter(1) }
            }
            Pad { objectName: "analysis.zoomOut"; icon: "minus"; flat: true; hint: "缩小"; enabled: root.zoom > 1; onClicked: root.zoomCenter(root.zoom / 1.5) }
            Pad {
                objectName: "analysis.zoom"
                pixels: 12; flat: true; tint: S.ink
                label: root.zoom === 1 ? "放大" : "全图"
                hint: root.zoom === 1 ? "放大局部" : "适应整个窗口"
                onClicked: root.zoomCenter(root.zoom === 1 ? Math.max(1.5, 1 / root.nativeScale) : 1)
            }
            Pad { objectName: "analysis.zoomIn"; icon: "plus"; flat: true; hint: "放大"; enabled: root.zoom < root.maxZoom; onClicked: root.zoomCenter(root.zoom * 1.5) }
        }
    }
}
