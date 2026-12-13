pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import "Style.js" as S

Flickable {
    id: root
    required property var desk
    readonly property var studio: desk.studio
    readonly property var project: studio.project || ({})
    readonly property real rate: project.sample_rate || 0
    readonly property real bpm: project.tempo_map?.[0]?.bpm || 0
    readonly property bool fixedTempo: bpm > 0 && project.tempo_map?.length === 1
    readonly property real framesPerBeat: fixedTempo ? rate * 60 / bpm : 0
    readonly property var tracks: (project.tracks || []).slice().sort((a,b) => a.order - b.order)
    readonly property var revisions: [{value: "", label: "当前 · " + studio.branchName, detail: studio.revisionId}].concat(
        (studio.history || []).filter(item => item.revision !== studio.revisionId)
        .map(item => ({value: item.revision, label: item.label || item.revision, detail: item.revision})))
    property string pinnedRevision: ""
    readonly property string revision: pinnedRevision || studio.revisionId || ""
    readonly property bool current: revision === studio.revisionId
    property string source: "master"
    property string trackId: ""
    property string referenceId: ""
    property string deviceId: ""
    property string point: ""
    property string voice: "0"
    property string lane: "0"
    property string channel: "stereo"
    property string context: "solo"
    property int fft: 2048
    property int hop: 512
    readonly property bool reference: source === "reference"
    readonly property bool isDevice: source === "device"
    readonly property bool isTrack: source === "track"
    readonly property var availableTracks: tracks.filter(t => reference ? t.kind === "reference"
        : t.kind !== "reference" && (isDevice ? t.device_ids?.length : t.kind !== "master"))
    readonly property var track: S.byId(availableTracks, reference ? referenceId : trackId)
        || ((reference ? referenceId : trackId) ? null : (S.byId(availableTracks, desk.track?.id) || availableTracks[0]))
    readonly property var devices: (track?.device_ids || []).map(id => S.byId(project.devices, id)).filter(d => !!d)
    readonly property var device: deviceId ? S.byId(devices, deviceId) : S.byId(devices, desk.device?.id) || devices[0]
    // Names are canonical Graph probe suffixes. The selected immutable graph
    // resolves the IDs; a failed request must never produce an inactive zero.
    readonly property var voiceReadings: [
        ["midi-note", "MIDI 键"], ["frequency-hz", "当前音高 · Hz"], ["target-frequency-hz", "目标音高 · Hz"],
        ["osc1/phase", "振荡器 1 相位"], ["osc2/phase", "振荡器 2 相位"], ["sub/phase", "低音相位"],
        ["voice-lfo1/phase", "LFO 1 相位"], ["voice-lfo2/phase", "LFO 2 相位"],
        ["envelope", "包络 1"], ["envelope2", "包络 2"], ["output-peak", "声部峰值"],
        ["modulation/pitch_semitones", "音高调制 · 半音"],
        ["modulation/filter_cutoff_octaves", "截止调制 · 八度"],
        ["modulation/oscillator1_level", "振荡器 1 电平调制"],
        ["modulation/oscillator2_level", "振荡器 2 电平调制"],
        ["modulation/stereo_width", "宽度调制"]
    ]
    function suffix(field) { return field === "osc1/phase" || field === "osc2/phase" ? field + "/" + lane : field }
    function probeLabel(id) {
        const field = id.split("/voice/").pop().split("/").slice(1).join("/")
        const key = field.startsWith("osc1/phase/") || field.startsWith("osc2/phase/") ? field.slice(0, 10) : field
        const label = voiceReadings.find(r => r[0] === key)?.[1] || key
        return key === field ? label : label + " · " + field.slice(key.length + 1)
    }
    readonly property string slotPrefix: (device?.id || "") + "/voice/" + voice + "/"
    readonly property real freezeFrame: desk.marker >= 0 && desk.result.revision === revision ? desk.marker : start
    readonly property var points: {
        if (isTrack) return [{value:"",label:"推子后 · 湿声"},{value:"pre",label:"推子前 · 效果后"},{value:"dry",label:"效果前 · 干声"}]
        const items = [{value:"",label:"设备输出"}, {value:"in",label:"设备输入"}]
        if (device?.kind === "synth") {
            for (const option of [["osc1","振荡器 1"],["osc2","振荡器 2"],["sub","低音振荡器"],
                                  ["filter-in","滤波器前"],["filter-out","滤波器后"],["out","声部输出"]])
                items.push({value: option[0], label: option[1], voice: true})
            for (const field of voiceReadings)
                items.push({value:field[0], label:field[1], voice:true, scalar:true})
        }
        if (device?.kind === "envelope") items.push({value:"out",label:"跟随包络"})
        if (device?.kind === "compressor" || device?.kind === "gain") items.push({value:"gain_reduction_db",label:"增益衰减 · dB"})
        return items
    }
    readonly property var pointInfo: points.find(p => p.value === point)
    readonly property bool internalVoice: isDevice && !!pointInfo?.voice
    readonly property bool scalar: isDevice && (!!pointInfo?.scalar || point === "gain_reduction_db"
                                                || (point === "out" && device?.kind === "envelope"))
    readonly property bool probeSignal: (internalVoice && !scalar) || (isTrack && point !== "")
    readonly property string tap: {
        if (source === "master") return "master"
        if (!track) return ""
        if (reference) return track.id
        if (!pointInfo || (isDevice && !device)) return ""
        if (internalVoice) return slotPrefix + suffix(point)
        return (isDevice ? device.id : track.id) + (point ? "/" + point : "")
    }
    readonly property var referenceClips: (project.clips || []).filter(c => c.track_id === track?.id)
    property string referenceClipId: ""
    readonly property var refClip: S.byId(referenceClips, referenceClipId || desk.selectedClip?.id) || referenceClips[0]
    property real workBeat: 0
    property real refBeat: 0
    readonly property real offset: reference ? refBeat - workBeat : 0
    property bool frameUnits: !fixedTempo
    property var manualRange: null
    readonly property var loopRange: studio.loopEndQuarterNotes > studio.loopStartQuarterNotes && fixedTempo
        ? {startFrame: frameAt(studio.loopStartQuarterNotes), endFrame: frameAt(studio.loopEndQuarterNotes)} : null
    readonly property var clipRange: clipWindow(desk.selectedClip)
    readonly property var suggested: desk.reviewRange || (studio.loopEnabled && loopRange) || clipRange
                                      || {startFrame: 0, endFrame: fixedTempo ? frameAt(4) : rate}
    readonly property real start: (manualRange || suggested).startFrame
    readonly property real end: (manualRange || suggested).endFrame
    readonly property real effectiveStart: start + offset
    readonly property real effectiveEnd: end + offset
    readonly property bool frames: frameUnits || !fixedTempo
    readonly property string rangeIssue: {
        if (!rate || !revision) return "工程未就绪"
        if (!Number.isSafeInteger(effectiveStart) || !Number.isSafeInteger(effectiveEnd)) return "请输入有效的采样帧"
        if (effectiveStart < 0 || start < 0) return "对齐后起点早于曲首"
        if (end <= start) return "终点必须晚于起点"
        if (end - start > rate * 30) return "超过 30 秒，请缩短选区"
        return ""
    }
    readonly property string issue: !tap ? "请选择可用的轨道和信号点" : desk.live ? "" : rangeIssue
    readonly property string rangeText: "[" + effectiveStart + ", " + effectiveEnd + ")  ·  "
        + (rate ? ((end - start) / rate).toFixed(3) + " s" : "—")
    readonly property int gap: Math.round(6 * desk.densityScale)
    readonly property int rowHeight: Math.max(26, Math.round(28 * desk.densityScale))
    property bool editing: false

    clip: true
    contentWidth: width
    contentHeight: form.height + 20
    boundsBehavior: Flickable.StopAtBounds
    ScrollBar.vertical: ScrollBar { width: 7 }
    Connections {
        target: root.Window.window
        function onActiveFocusItemChanged() {
            const item = root.Window.window?.activeFocusItem
            if (!item || !root.visible) return
            let owner = item
            while (owner && owner !== form) owner = owner.parent
            if (!owner) return
            const pos = item.mapToItem(root.contentItem, 0, 0)
            const next = Math.min(pos.y - 6, Math.max(root.contentY, pos.y + item.height + 6 - root.height))
            root.contentY = S.clamp(next, 0, Math.max(0, root.contentHeight - root.height))
        }
    }
    function frameAt(qn) { return Math.round(qn * framesPerBeat) }
    function clipWindow(c) {
        if (!c) return null
        if (c.timebase === "absolute") {
            const start = c.absolute_frame_anchor
            if (c.absolute_duration_frames > 0) return {startFrame:start, endFrame:start + c.absolute_duration_frames}
            const asset = S.byId(project.assets, c.asset_id)
            if (!asset?.sample_rate) return null
            const length = (c.source_end_frame || asset.frames) - c.source_start_frame
            return {startFrame:start, endFrame:start + Math.round(length * rate / asset.sample_rate)}
        }
        if (!fixedTempo) return null
        const qn = S.time(c.start)
        return {startFrame:frameAt(qn), endFrame:frameAt(qn + S.time(c.length))}
    }
    function display(frame) { return frames ? String(frame) : String(Number((frame / framesPerBeat / 4 + 1).toFixed(7))) }
    function parse(text) { return frames ? Math.round(Number(text)) : frameAt((Number(text) - 1) * 4) }
    function useRange(first, last) {
        if (Number.isSafeInteger(first) && Number.isSafeInteger(last)) manualRange = {startFrame:first, endFrame:last}
    }
    function takeRange(window, shift) {
        if (!window) return
        useRange(window.startFrame - shift, window.endFrame - shift)
    }
    function reset() {
        pinnedRevision = ""; manualRange = null; workBeat = 0; refBeat = 0
        source = "master"; trackId = ""; referenceId = ""; referenceClipId = ""; deviceId = ""; point = ""
        voice = "0"; lane = "0"; channel = "stereo"; context = "solo"
        contentY = 0
    }
    component Caption: Ink {
        width: form.width; height: 20; font.pixelSize: 12; color: S.sub
    }
    component Field: Entry {
        height: root.rowHeight; base: S.recess; numeric: true; singleClick: true
        hint: "输入后按回车确认"
        onEditingChanged: root.editing = editing
    }
    component Select: AnalysisPicker {
        width: form.width; height: root.rowHeight
    }
    Column {
        id: form
        x: 11; y: 8; width: root.width - 24
        spacing: root.gap
        Caption { text: "信号来源"; color: S.ink; font.weight: Font.DemiBold }
        Select {
            objectName: "analysis.source"
            options: [{value:"master",label:"主总线 · 完整混音"}, {value:"track",label:"轨道 / 总线"},
                      {value:"device",label:"设备 / 内部信号"}, {value:"reference",label:"参考曲 · 独立输出"}]
            value: root.source
            onChosen: next => { root.source = next; root.point = ""; root.trackId = ""; root.deviceId = "" }
        }
        Select {
            objectName: "analysis.track"
            visible: root.source !== "master"
            menuWidth: 322
            placeholder: root.reference ? "无参考轨" : "请选择轨道"
            options: root.availableTracks.map(t => ({value:t.id, label:(S.kinds[t.kind] || t.kind) + " · " + t.name, detail:t.id}))
            value: root.track?.id || ""
            onChosen: next => {
                if (root.reference) { root.referenceId = next; root.referenceClipId = ""; root.refBeat = 0; root.workBeat = 0 }
                else root.trackId = next
                root.deviceId = ""; root.point = ""
            }
        }
        Select {
            objectName: "analysis.device"
            visible: root.isDevice
            menuWidth: 316
            options: root.devices.map((d,i) => ({value:d.id, label:(i + 1) + " · " + S.deviceName(d.kind), detail:d.id}))
            value: root.device?.id || ""
            onChosen: next => { root.deviceId = next; root.point = "" }
        }
        Row {
            visible: root.isDevice || root.isTrack
            spacing: root.gap
            Select {
                objectName: "analysis.point"
                width: form.width - (root.internalVoice ? slot.width + root.gap : 0)
                options: root.points; value: root.point
                onChosen: next => root.point = next
            }
            Select {
                id: slot
                objectName: "analysis.voice"
                visible: root.internalVoice
                width: 81; menuWidth: 108
                // Engine::compile instantiates 16 polyphonic slots, indexed from zero.
                options: Array.from({length:16}, (_,i) => ({value:String(i), label:"声部 " + i}))
                value: root.voice
                onChosen: next => root.voice = next
            }
        }
        Row {
            visible: root.internalVoice && (!root.desk.live || root.suffix(root.point) !== root.point)
            spacing: root.gap
            Select {
                objectName: "analysis.lane"
                width: 88; menuWidth: 136
                options: Array.from({length:16}, (_,i) => ({value:String(i), label:"子声部 " + i}))
                value: root.lane
                onChosen: next => root.lane = next
            }
            Pad {
                objectName: "analysis.freeze"
                width: form.width - 88 - root.gap; height: root.rowHeight; pixels: 12
                visible: !root.desk.live
                enabled: root.freezeFrame >= 0 && root.rate > 0 && !!root.revision && !root.desk.busy && !root.editing
                label: "冻结 " + root.freezeFrame
                hint: "单帧观测所选声部和子声部的音高、相位、包络与调制；用同版本标记或选区起点"
                onClicked: root.desk.freezeVoice()
            }
        }
        Select {
            // A Graph tap observes one point in context, not a re-soloed track.
            objectName: "analysis.context"
            visible: !root.desk.live && !root.probeSignal && (root.isDevice || root.isTrack)
            options: [{value:"solo",label:"独听 · 保留侧链"},{value:"mix",label:"混音上下文"}]
            value: root.context
            onChosen: next => root.context = next
        }
        Caption {
            visible: !root.desk.live && (root.probeSignal || root.scalar)
            text: root.scalar ? "音频取设备输出，探针单列" : "混音上下文 · 只取该信号"
        }
        Row {
            visible: !root.desk.live
            spacing: root.gap
            Select {
                objectName: "analysis.channel"
                width: 92; menuWidth: 138
                hint: root.scalar ? "声道只应用于设备输出；标量探针独立列出" : selected >= 0 ? option.label : placeholder
                options: [{value:"stereo",label:"立体声"},{value:"left",label:"左 L"},{value:"right",label:"右 R"},
                          {value:"mid",label:"中 M"},{value:"side",label:"侧 S"}]
                value: root.channel
                onChosen: next => root.channel = next
            }
            Select {
                objectName: "analysis.revision"
                width: form.width - 92 - root.gap; menuWidth: 327
                placeholder: "版本不在列表"
                options: root.revisions; value: root.pinnedRevision
                onChosen: next => root.pinnedRevision = next
            }
        }
        Caption {
            visible: !root.current && !root.desk.live
            text: "沿用现工程的对象 ID 和帧坐标"; color: S.amber
        }
        Column {
            visible: !root.desk.live
            spacing: root.gap
            Rectangle { width: form.width; height: 1; color: S.line }
            Row {
                width: form.width; height: root.rowHeight
                Ink { width: parent.width - units.width; height: parent.height; text: "作品选区 · 不含终点"; font.pixelSize: 12; color: S.sub }
                Pad {
                    id: units; objectName: "analysis.units"
                    label: root.frames ? "帧" : "小节"; hint: "切换小节或绝对采样帧"
                    icon: "grid"; pixels: 12; flat: true; height: parent.height
                    enabled: root.fixedTempo
                    onClicked: root.frameUnits = !root.frameUnits
                }
            }
            Row {
                Field {
                    objectName: "analysis.start"; width: (form.width - 18) / 2
                    value: root.display(root.start)
                    onCommit: next => root.useRange(root.parse(next), root.end)
                }
                Ink { width: 18; height: root.rowHeight; text: "→"; color: S.dim; horizontalAlignment: Text.AlignHCenter }
                Field {
                    objectName: "analysis.end"; width: (form.width - 18) / 2
                    value: root.display(root.end)
                    onCommit: next => root.useRange(root.start, root.parse(next))
                }
            }
            Row {
                spacing: 3
                Pad {
                    objectName: "analysis.loop"; icon: "loop"; label: "循环"; pixels: 12
                    enabled: !!root.loopRange; height: root.rowHeight
                    onClicked: root.takeRange(root.loopRange, 0)
                }
                Pad {
                    objectName: "analysis.clip"; label: "片段"; pixels: 12
                    enabled: !!root.clipRange; height: root.rowHeight
                    onClicked: root.takeRange(root.clipRange, 0)
                }
                Pad {
                    objectName: "analysis.locate"; label: "定位编曲"; pixels: 12; flat: true; height: root.rowHeight
                    enabled: root.fixedTempo && !root.rangeIssue && root.current
                    onClicked: root.desk.locate(root.start, root.end)
                }
            }
            Caption { text: root.rangeText; color: root.rangeIssue ? S.red : S.mint; numeric: true }
            Pad {
                objectName: "analysis.shorten"
                visible: root.rate > 0 && root.end - root.start > root.rate * 30
                width: form.width; height: root.rowHeight; pixels: 12; tint: S.amber
                label: root.fixedTempo && root.frameAt(16) <= root.rate * 30 ? "从起点取 4 小节" : "从起点取 8 秒"
                onClicked: root.useRange(root.start, root.start + (root.fixedTempo && root.frameAt(16) <= root.rate * 30
                                         ? root.frameAt(16) : root.rate * 8))
            }
            Column {
                visible: root.reference
                spacing: root.gap
                Caption { text: "强拍对齐 · 工程帧，不改原曲"; color: S.ink }
                Row {
                    spacing: root.gap
                    Column {
                        Ink { text: "作品"; font.pixelSize: 12; color: S.sub }
                        Field {
                            objectName: "analysis.workBeat"; width: (form.width - root.gap) / 2
                            value: String(root.workBeat)
                            onCommit: next => root.workBeat = Math.max(0, Math.round(Number(next)))
                        }
                    }
                    Column {
                        Ink { text: "参考曲"; font.pixelSize: 12; color: S.sub }
                        Field {
                            objectName: "analysis.referenceBeat"; width: (form.width - root.gap) / 2
                            value: String(root.refBeat)
                            onCommit: next => root.refBeat = Math.max(0, Math.round(Number(next)))
                        }
                    }
                }
                Row {
                    spacing: 4
                    Pad {
                        objectName: "analysis.beatFromMarker"; label: "用标记"; pixels: 12
                        enabled: root.desk.marker >= 0 && root.desk.result.revision === root.revision
                        hint: "将图上标记设为对应作品或参考曲的强拍"
                        onClicked: {
                            if (root.desk.result.signal_point === root.tap) root.refBeat = root.desk.marker
                            else root.workBeat = root.desk.marker
                        }
                    }
                    Pad {
                        objectName: "analysis.resetBeats"; label: "复位"; pixels: 12; flat: true
                        onClicked: { root.refBeat = 0; root.workBeat = 0 }
                    }
                    Ink { text: (root.offset > 0 ? "+" : "") + root.offset + " 帧"; height: 28; width: form.width - 111; color: S.amber }
                }
                Select {
                    objectName: "analysis.referenceClip"; visible: root.referenceClips.length > 0
                    options: root.referenceClips.map(clip => ({value:clip.id, label:clip.id}))
                    value: root.refClip?.id || ""
                    onChosen: next => root.referenceClipId = next
                }
                Row {
                    visible: !!root.refClip
                    spacing: 5
                    Pad {
                        objectName: "analysis.useReference"; label: "取参考窗"; pixels: 12
                        enabled: !!root.clipWindow(root.refClip)
                        onClicked: root.takeRange(root.clipWindow(root.refClip), root.offset)
                    }
                    Pad {
                        objectName: "analysis.editReference"; label: "编辑参考片段"; pixels: 12
                        enabled: !!root.refClip?.asset_id && root.current
                        hint: "到音频编辑器调整源范围及强拍"
                        onClicked: root.desk.editReference(root.refClip.id)
                    }
                }
                Ink {
                    width: form.width; wrapMode: Text.Wrap; color: S.sub; font.pixelSize: 12
                    text: "偏移仅作用于参考窗。对照整曲时，鼓和人声也会影响频谱。"
                }
            }
            Rectangle { width: form.width; height: 1; color: S.line }
            Caption { text: "STFT · Hann 窗 / 步长（帧）" }
            Row {
                spacing: root.gap
                Select {
                    objectName: "analysis.fft"; width: (form.width - root.gap) / 2; menuWidth: 120
                    options: [512,1024,2048,4096,8192].map(n => ({value:String(n), label:String(n)}))
                    value: String(root.fft)
                    onChosen: next => { root.fft = Number(next); root.hop = root.fft / 4 }
                }
                Select {
                    objectName: "analysis.hop"; width: (form.width - root.gap) / 2; menuWidth: 120
                    options: [8,4,2,1].map(n => ({value:String(root.fft / n), label:String(root.fft / n)}))
                    value: String(root.hop)
                    onChosen: next => root.hop = Number(next)
                }
            }
            Caption { text: root.rate ? (root.rate / root.fft).toFixed(2) + " Hz / 格   ·   步进 " + (1000 * root.hop / root.rate).toFixed(2) + " ms" : "" }
        }
        Ink {
            visible: root.desk.live; width: form.width
            wrapMode: Text.Wrap; color: S.sub
            text: "仅读取实际发声图。不会启动播放，也不会采集历史版本。"
        }
    }
}
