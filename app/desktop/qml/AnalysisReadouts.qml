pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import "Style.js" as S

Item {
    id: root
    required property var result
    required property real marker
    required property string requestedContext
    signal marked(real frame)
    property bool provenance: false
    readonly property var metrics: result.metrics
    readonly property var levels: metrics?.levels || []
    readonly property var waveform: result.views?.find(a => a.view === "waveform")?.coordinate_transform
    readonly property var spectrum: result.views?.find(a => a.view === "spectrum")?.coordinate_transform
    readonly property real cursor: hover.hovered && result.frame_count
        ? result.frame_start + Math.floor(hover.point.position.x * result.frame_count / envelope.width) : marker
    readonly property var level: levels.find(p => p.start_frame <= cursor && cursor < p.end_frame)
    readonly property bool unreliable: !Number.isFinite(metrics?.integrated_lufs)
    readonly property bool dualMono: !!result.channel && result.channel !== "stereo"
    readonly property int measureWidth: Math.floor((column.width - 5) / 2)
    function fmt(n, places) { return Number.isFinite(n) ? n.toFixed(places) : "—" }
    function unit(n, suffix) { return Number.isFinite(n) ? n + " " + suffix : "未提供" }
    function hz(n) { return n >= 1000 ? String(n / 1000) + "k" : String(n) }
    function percent(db) { return Number.isFinite(db) ? S.clamp((db + 72) / 72, 0, 1) : 0 }
    function revealSource() { provenance = true; scroll.contentY = 0 }
    readonly property string observationId: result.observation_id || ""
    onObservationIdChanged: { scroll.contentY = 0; envelope.requestPaint() }
    component Section: Ink {
        width: column.width; height: 24; font.pixelSize: 12; color: S.sub
    }
    component Measurement: Rectangle {
        required property string title
        required property string reading
        property color accent: S.ink
        width: root.measureWidth; height: 58
        color: S.recess; radius: 3
        Ink { x: 8; y: 3; width: parent.width - 12; height: 20; text: parent.title; font.pixelSize: 12; color: S.sub }
        Ink {
            x: 8; y: 21; width: parent.width - 12; height: 32
            numeric: true; text: parent.reading; color: parent.accent
            font.pixelSize: 20; font.weight: Font.DemiBold
        }
    }
    component Detail: Column {
        required property string title
        required property string reading
        width: column.width; spacing: 2
        Ink { width: parent.width; text: parent.title; font.pixelSize: 12; color: S.sub }
        Ink { width: parent.width; text: parent.reading; wrapMode: Text.WrapAnywhere; elide: Text.ElideNone }
        Item { width: 1; height: 3 }
    }
    Row {
        x: 10; y: 5; spacing: 3
        Pad {
            objectName: "analysis.measurements"; label: "测量"; icon: "scope"; flat: true
            checked: !root.provenance
            onClicked: { root.provenance = false; scroll.contentY = 0 }
        }
        Pad {
            objectName: "analysis.provenance"; label: "观测记录"; icon: "history"; flat: true
            checked: root.provenance
            onClicked: root.revealSource()
        }
    }
    Flickable {
        id: scroll
        anchors.fill: parent; anchors.topMargin: 38
        contentWidth: width; contentHeight: column.height + 12
        boundsBehavior: Flickable.StopAtBounds; clip: true
        ScrollBar.vertical: ScrollBar { width: 7 }
        Column {
            id: column
            x: 10; width: scroll.width - 23
            spacing: 5
            Ink {
                width: column.width; wrapMode: Text.Wrap; color: S.sub
                visible: !root.provenance && !root.metrics
                text: "该观测未提供离线测量。"
            }
            Column {
                visible: !root.provenance && !!root.metrics
                spacing: 5
                Grid {
                    columns: 2; spacing: 5
                    Measurement {
                        objectName: "analysis.loudness"; title: "综合 · LUFS"
                        reading: root.fmt(root.metrics?.integrated_lufs, 2); accent: S.mint
                    }
                    Measurement {
                        objectName: "analysis.truePeak"; title: "真峰 · dBTP"
                        reading: root.fmt(root.metrics?.true_peak_dbtp, 2)
                        accent: root.metrics?.true_peak_dbtp > 0 ? S.red : S.ink
                    }
                    Measurement { title: "峰值 · dBFS"; reading: root.fmt(root.metrics?.peak_dbfs, 2) }
                    Measurement { title: "RMS · dBFS"; reading: root.fmt(root.metrics?.rms_dbfs, 2) }
                }
                Ink {
                    visible: root.unreliable || root.dualMono
                    width: column.width; wrapMode: Text.Wrap; color: S.amber; font.pixelSize: 12
                    text: [root.unreliable ? "综合响度不可用：时长不足或低于门限。" : "",
                           root.dualMono ? "单声道复制为双声道，非原始声像。" : ""].join("")
                }
                Row {
                    width: column.width
                    Ink { width: parent.width / 2; text: "相关  " + root.fmt(root.metrics?.left_right_correlation, 3); font.pixelSize: 12 }
                    Ink { width: parent.width / 2; text: "S/M  " + root.fmt(root.metrics?.side_to_mid_db, 1) + " dB"; font.pixelSize: 12 }
                }
                Section { text: "M / S  RMS · FS    " + root.fmt(root.metrics?.mid_rms, 4) + "  /  " + root.fmt(root.metrics?.side_rms, 4) }
                Column {
                    visible: root.levels.length > 0
                    Section { text: "电平包络 · dBFS     峰值 / RMS"; color: S.ink }
                    Row {
                        Column {
                            width: 31
                            Repeater {
                                model: ["0", "−36", "−72"]
                                Ink {
                                    required property string modelData
                                    width: 31; height: 24; text: modelData
                                    font.pixelSize: 11; color: S.sub; numeric: true
                                    verticalAlignment: modelData === "0" ? Text.AlignTop : modelData === "−72" ? Text.AlignBottom : Text.AlignVCenter
                                }
                            }
                        }
                        Canvas {
                            id: envelope
                            objectName: "analysis.envelope"
                            width: column.width - 31; height: 72
                            onVisibleChanged: if (visible) requestPaint()
                            onPaint: {
                                const ctx = getContext("2d")
                                ctx.reset()
                                ctx.fillStyle = S.recess; ctx.fillRect(0, 0, width, height)
                                if (!root.result.frame_count) return
                                ctx.fillStyle = S.line; ctx.fillRect(0, Math.floor(height / 2), width, 1)
                                const scale = width / root.result.frame_count
                                for (const field of ["peak_dbfs", "rms_dbfs"]) {
                                    ctx.fillStyle = field === "peak_dbfs" ? S.lilac : S.mint
                                    for (const point of root.levels) {
                                        const x = (point.start_frame - root.result.frame_start) * scale
                                        const span = (point.end_frame - point.start_frame) * scale
                                        const y = height * (1 - root.percent(point[field]))
                                        ctx.fillRect(x, y, Math.max(1, span), height - y)
                                    }
                                }
                            }
                            Rectangle {
                                visible: !!root.level
                                width: 1; height: parent.height; color: S.amber
                                x: visible ? (root.cursor - root.result.frame_start) * parent.width / root.result.frame_count : 0
                            }
                            HoverHandler { id: hover; cursorShape: Qt.CrossCursor }
                            TapHandler { onTapped: if (root.level) root.marked(root.cursor) }
                        }
                    }
                    Section {
                        objectName: "analysis.envelopeReading"
                        text: root.level ? "[" + root.level.start_frame + ", " + root.level.end_frame + ")  帧" : "悬停查看包络 · 单击标记帧"
                        color: root.level ? S.amber : S.sub
                    }
                    Section {
                        visible: !!root.level
                        text: root.level ? "峰值 " + root.fmt(root.level.peak_dbfs, 2) + "  RMS " + root.fmt(root.level.rms_dbfs, 2) : ""
                    }
                }
                Row {
                    spacing: 5
                    Repeater {
                        model: root.waveform?.lanes || []
                        Pad {
                            required property var modelData
                            objectName: "analysis.peak." + modelData.channel
                            width: root.measureWidth; pixels: 12
                            hint: "标记该声道的最大样本峰值所在帧"
                            enabled: Number.isFinite(modelData.peak_frame)
                            label: modelData.channel + "  " + (modelData.peak_frame ?? "无峰值")
                            checked: root.marker === modelData.peak_frame
                            onClicked: root.marked(modelData.peak_frame)
                        }
                    }
                }
                Section { visible: !!root.metrics?.bands?.length; text: "频带 · Hz                      L / R · dBFS"; color: S.ink }
                Repeater {
                    model: root.metrics?.bands || []
                    delegate: Item {
                        id: band
                        required property var modelData
                        height: 23; width: column.width
                        Ink { width: 75; height: parent.height; font.pixelSize: 12; text: root.hz(band.modelData.low_hz) + "–" + root.hz(band.modelData.high_hz) }
                        Column {
                            x: 75; y: 5; width: parent.width - 172; spacing: 3
                            Rectangle { height: 5; width: parent.width * root.percent(band.modelData.left_dbfs); color: S.mint }
                            Rectangle { height: 5; width: parent.width * root.percent(band.modelData.right_dbfs); color: S.lilac }
                        }
                        Ink {
                            anchors.right: parent.right; height: parent.height
                            width: 96; horizontalAlignment: Text.AlignRight; numeric: true; font.pixelSize: 12
                            text: root.fmt(band.modelData.left_dbfs, 1) + " / " + root.fmt(band.modelData.right_dbfs, 1)
                        }
                    }
                }
                Section {
                    visible: !!root.spectrum?.stft
                    text: "Hann  " + root.spectrum?.stft?.fft_size + "  ·  步长 " + root.spectrum?.stft?.hop_size + " 帧"
                }
                Ink {
                    visible: !!root.spectrum?.stft?.unmeasured_columns
                    width: column.width; wrapMode: Text.Wrap; color: S.amber; font.pixelSize: 12
                    text: "灰色空隙未测量：" + root.spectrum?.stft?.unmeasured_columns + " 列"
                }
            }
            Column {
                visible: root.provenance; spacing: 6
                Detail { title: "观测 ID"; reading: root.result.observation_id || "—"; objectName: "analysis.observationId" }
                Detail { title: "分支 / 版本"; reading: (root.result.branch || "—") + "  /  " + (root.result.revision || "—") }
                Detail { title: "信号点"; reading: root.result.signal_point || "—" }
                Detail { title: "声道"; reading: root.result.channel || "—" }
                Detail {
                    title: "请求上下文"
                    reading: ({solo:"独听 · 保留侧链", mix:"混音上下文", reference:"参考曲 · 独立输出"})[root.requestedContext] || "未提供"
                }
                Detail {
                    title: "工程帧区间 · 不含终点"
                    reading: "[" + root.result.frame_start + ", " + root.result.frame_end + ")  ·  " + root.unit(root.result.frame_count, "帧")
                }
                Detail { title: "采样率 / 预滚"; reading: root.unit(root.result.sample_rate, "Hz") + "  /  " + root.unit(root.result.pre_roll_frames, "帧") }
                Detail {
                    title: "模式 / 随机种子"
                    reading: (root.result.render_mode === "offline" ? "精确离线" : root.result.render_mode || "—") + "  /  " + (root.result.seed ?? "未提供")
                }
                Detail {
                    title: "延迟补偿 / 增益"
                    reading: root.unit(root.result.delay_compensation_frames, "帧") + "  /  " + root.unit(root.result.gain_db, "dB")
                }
                Detail {
                    visible: !!root.spectrum?.stft; title: "STFT · 频率 / 色阶"
                    reading: root.spectrum?.stft ? root.spectrum.stft.window + "  " + root.spectrum.stft.fft_size + " / " + root.spectrum.stft.hop_size
                        + " 帧 · " + root.spectrum.stft.retained + " 窗\n" + root.spectrum.frequency.min + "–" + root.spectrum.frequency.max + " Hz · "
                        + root.spectrum.stft.color_dbfs.join("–") + " dBFS" : "—"
                }
                Detail { title: "工程 ID"; reading: root.result.project_id || "—" }
            }
        }
    }
}
