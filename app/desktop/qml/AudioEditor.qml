pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import "Style.js" as S

Rectangle {
    id: root
    required property var studio
    required property var track
    required property var audioClip
    property real densityScale: 1
    property color accent: S.amber
    property real timeOrigin: 220
    property real visibleStartQuarterNotes: 0
    property real pixelsPerQuarter: 56
    property real snapQuarterNotes: 0

    signal viewportRequested(real start, real scale)
    signal alignmentChanged(var contract)

    color: S.panel
    clip: true
    activeFocusOnTab: true
    objectName: "editor.audio"

    readonly property var project: studio && studio.project ? studio.project : ({})
    readonly property string assetId: audioClip && audioClip.asset_id ? String(audioClip.asset_id) : ""
    readonly property var asset: (project.assets || []).find(item => item.id === root.assetId) || null
    readonly property string assetContentHash: asset ? String(asset.content_hash || "") : ""
    readonly property string waveformSourceKey: JSON.stringify([
        String(project.id || ""), assetId, assetContentHash, sourceRate, totalFrames
    ])
    readonly property string editContextKey: JSON.stringify([
        String(project.id || ""), Number(studio?.projectEpoch || 0),
        String(studio?.branchName || ""), String(track?.id || ""),
        String(audioClip?.id || ""), assetContentHash
    ])
    readonly property bool peaksForCurrentSource: peaksAssetKey !== "" && peaksAssetKey === waveformSourceKey
    readonly property bool isReference: !!track && track.kind === "reference"
    readonly property real sourceRate: asset ? Number(asset.sample_rate || 0) : 0
    readonly property real projectRate: Number(project.sample_rate || 0)
    readonly property real totalFrames: asset ? Number(asset.frames || 0) : 0
    readonly property real sourceStart: audioClip ? Number(audioClip.source_start_frame || 0) : 0
    readonly property real sourceEnd: audioClip && Number(audioClip.source_end_frame || 0) > 0
                                             ? Number(audioClip.source_end_frame) : totalFrames
    readonly property real absoluteDurationFrames: audioClip && Number(audioClip.absolute_duration_frames || 0) > 0
                                                        ? Number(audioClip.absolute_duration_frames)
                                                        : audioClip ? Math.max(0, Number(audioClip.source_end_frame || 0)
                                                                                   - Number(audioClip.source_start_frame || 0)) : 0
    readonly property real absoluteDurationSeconds: projectRate > 0 ? absoluteDurationFrames / projectRate : 0
    readonly property real clipStartQn: audioClip
                                                ? (audioClip.timebase === "absolute"
                                                   ? (projectRate > 0 ? qnAfterSeconds(0, Number(audioClip.absolute_frame_anchor || 0) / projectRate) : 0)
                                                   : (audioClip.start ? Number(audioClip.start.numerator) / Math.max(1, Number(audioClip.start.denominator)) : 0))
                                                : 0
    readonly property real clipLengthQn: audioClip
                                                 ? (audioClip.timebase === "absolute"
                                                    ? Math.max(0, qnAfterSeconds(clipStartQn, absoluteDurationSeconds) - clipStartQn)
                                                    : (audioClip.length ? Number(audioClip.length.numerator) / Math.max(1, Number(audioClip.length.denominator)) : 0))
                                                 : 0
    readonly property bool validAudioClip: !!audioClip && !!audioClip.asset_id
    readonly property bool validSource: validAudioClip && !!asset && sourceRate > 0 && totalFrames > 0
    readonly property bool validAudioTrack: !!track && (track.kind === "audio" || track.kind === "reference")
    readonly property bool pendingRange: validSource && (Math.round(regionStartFrame) !== Math.round(sourceStart) || Math.round(regionEndFrame) !== Math.round(sourceEnd))
    readonly property real regionDurationSeconds: sourceRate > 0 ? Math.max(0, regionEndFrame - regionStartFrame) / sourceRate : 0
    readonly property real gainDb: audioClip && Number(audioClip.gain) > 0 ? 20 * Math.log(Number(audioClip.gain)) / Math.LN10 : -96
    readonly property real targetDownbeatQn: songDownbeatQn
    readonly property var alignmentContract: ({
        contract_version: 1,
        project_id: project.id || "",
        project_revision: studio ? String(studio.revisionId || "") : "",
        branch: studio ? String(studio.branchName || "") : "",
        track_id: track ? String(track.id || "") : "",
        track_kind: track ? String(track.kind || "") : "",
        reference: root.isReference,
        included_in_master: !root.isReference,
        clip_id: audioClip ? String(audioClip.id || "") : "",
        asset_id: root.assetId,
        asset_content_hash: root.assetContentHash,
        source_sample_rate: root.sourceRate,
        project_sample_rate: root.projectRate,
        source_total_frames: root.totalFrames,
        section: { start_frame: Math.round(regionStartFrame), end_frame: Math.round(regionEndFrame) },
        source_downbeat_frame: sourceDownbeatFrame >= 0 ? Math.round(sourceDownbeatFrame) : null,
        song_downbeat: root.timeObject(root.songDownbeatQn),
        song_downbeat_qn: root.songDownbeatQn,
        source_anchor_offset_frames: sourceDownbeatFrame >= 0 ? Math.round(sourceDownbeatFrame - regionStartFrame) : null,
        timebase: audioClip ? String(audioClip.timebase || "musical") : "musical",
        preserves_source_timing: true
    })

    property real regionStartFrame: 0
    property real regionEndFrame: 0
    property real sourceDownbeatFrame: -1
    property real songDownbeatQn: 0
    property var waveformPeaks: []
    property bool peaksPending: false
    property string peakStatus: "等待音频素材"
    property string peakRequestId: ""
    property bool operationPending: false
    property string panelStatus: ""
    property bool initializedForClip: false
    property real peaksFirstFrame: 0
    property real peaksFrameCount: 0
    property real peaksSourceSampleRate: 0
    property real peaksSourceFrameCount: 0
    property string requestedPeaksAssetKey: ""
    property string peaksAssetKey: ""
    property string peakRequestAssetKey: ""
    property int peakRequestSerial: 0
    property string activeClipId: ""
    property real syncedSourceStartFrame: 0
    property real syncedSourceEndFrame: 0
    property string editBaseRevision: ""
    property string editBaseBranch: ""
    property string rangeBaseRevision: ""
    property string rangeBaseBranch: ""
    property bool pendingRangeCommit: false
    property string activeEditContextKey: ""
    property string operationContextKey: ""

    function qn(time) {
        return time && Number(time.denominator) !== 0 ? Number(time.numerator) / Number(time.denominator) : 0
    }
    function timeObject(value) {
        const scale = 1000000
        return { numerator: Math.round(Number(value) * scale), denominator: scale }
    }
    function tempoPoints() {
        const source = (project.tempo_map || []).slice().map(item => ({ at: root.qn(item.at), bpm: Number(item.bpm || 120) }))
        source.sort((a, b) => a.at - b.at)
        return source.length ? source : [{ at: 0, bpm: 120 }]
    }
    function bpmAt(position) {
        const points = tempoPoints()
        let bpm = points[0].bpm
        for (let i = 0; i < points.length; ++i) {
            if (points[i].at > position) break
            bpm = points[i].bpm
        }
        return bpm > 0 ? bpm : 120
    }
    function nextTempoAt(position) {
        const points = tempoPoints()
        for (let i = 0; i < points.length; ++i)
            if (points[i].at > position + 1e-10) return points[i].at
        return Infinity
    }
    function previousTempoAt(position) {
        const points = tempoPoints()
        let previous = -Infinity
        for (let i = 0; i < points.length; ++i) {
            if (points[i].at >= position - 1e-10) break
            previous = points[i].at
        }
        return previous
    }
    function secondsBetween(start, end) {
        if (end < start) return -secondsBetween(end, start)
        let cursor = start, seconds = 0, guard = 0
        while (cursor < end - 1e-10 && guard++ < 10000) {
            const bpm = bpmAt(cursor)
            const boundary = Math.min(end, nextTempoAt(cursor))
            const stepEnd = Number.isFinite(boundary) ? boundary : end
            seconds += (stepEnd - cursor) * 60 / bpm
            if (stepEnd <= cursor) break
            cursor = stepEnd
        }
        return seconds
    }
    function qnAfterSeconds(start, durationSeconds) {
        if (!Number.isFinite(start) || !Number.isFinite(durationSeconds) || durationSeconds < 0) return NaN
        let cursor = start, left = durationSeconds, guard = 0
        while (left > 1e-10 && guard++ < 10000) {
            const bpm = bpmAt(cursor)
            const boundary = nextTempoAt(cursor)
            if (!Number.isFinite(boundary)) return cursor + left * bpm / 60
            const available = Math.max(0, (boundary - cursor) * 60 / bpm)
            if (left <= available + 1e-10) return cursor + left * bpm / 60
            left -= available
            cursor = boundary
        }
        return cursor
    }
    function qnBeforeSeconds(end, durationSeconds) {
        if (!Number.isFinite(end) || !Number.isFinite(durationSeconds) || durationSeconds < 0) return NaN
        let cursor = end, left = durationSeconds, guard = 0
        while (left > 1e-10 && guard++ < 10000) {
            const segmentStart = previousTempoAt(cursor)
            if (!Number.isFinite(segmentStart)) return NaN
            const bpm = bpmAt(segmentStart)
            const available = Math.max(0, (cursor - segmentStart) * 60 / bpm)
            if (left <= available + 1e-10) return cursor - left * bpm / 60
            left -= available
            cursor = segmentStart
        }
        return cursor
    }
    function frameAtQn(position) { return Math.max(0, Math.round(root.secondsBetween(0, position) * root.projectRate)) }
    function signatureAt(position) {
        const values = (project.time_signature_map || []).slice().map(item => ({ at: root.qn(item.at), numerator: Number(item.numerator || 4), denominator: Number(item.denominator || 4) }))
        values.sort((a, b) => a.at - b.at)
        let result = values.length ? values[0] : { at: 0, numerator: 4, denominator: 4 }
        for (let i = 0; i < values.length; ++i) {
            if (values[i].at > position) break
            result = values[i]
        }
        return result
    }
    function nearestBarDownbeat(position) {
        const signature = signatureAt(position)
        const barLength = signature.numerator * 4 / signature.denominator
        if (!(barLength > 0)) return Math.max(0, position)
        const bar = Math.round((position - signature.at) / barLength)
        return Math.max(0, signature.at + bar * barLength)
    }
    function barBeatLabel(position) {
        const signature = signatureAt(position)
        const beatLength = 4 / signature.denominator
        const barLength = signature.numerator * beatLength
        if (!(beatLength > 0 && barLength > 0)) return "—"
        const local = Math.max(0, position - signature.at)
        const bar = Math.floor(local / barLength) + 1
        const beat = Math.floor((local % barLength) / beatLength + 1e-7) + 1
        return "小节 " + bar + " · 拍 " + beat
    }
    function sourceSeconds(frame) { return root.sourceRate > 0 ? Number(frame) / root.sourceRate : 0 }
    function updatePanelStatus(text) { panelStatus = text }
    function syncClipState(force) {
        const nextClipId = audioClip && audioClip.id ? String(audioClip.id) : ""
        const nextEditContextKey = editContextKey
        const editContextChanged = activeEditContextKey !== "" && nextEditContextKey !== activeEditContextKey
        activeEditContextKey = nextEditContextKey
        if (editContextChanged) panelStatus = ""
        if (!force && !editContextChanged && initializedForClip && nextClipId === activeClipId) {
            const sourceMatches = Math.round(sourceStart) === Math.round(regionStartFrame)
                                  && Math.round(sourceEnd) === Math.round(regionEndFrame)
            if (sourceMatches) {
                syncedSourceStartFrame = sourceStart; syncedSourceEndFrame = sourceEnd
                return
            }
            const modelUnchanged = Math.round(sourceStart) === Math.round(syncedSourceStartFrame)
                                  && Math.round(sourceEnd) === Math.round(syncedSourceEndFrame)
            const localUnchanged = Math.round(regionStartFrame) === Math.round(syncedSourceStartFrame)
                                  && Math.round(regionEndFrame) === Math.round(syncedSourceEndFrame)
            if (modelUnchanged) return
            if (!localUnchanged) {
                panelStatus = "工程源切点已被其他编辑更改；保留当前本地选择"
                return
            }
        }
        activeClipId = nextClipId
        captureEditHead()
        captureRangeHead(true)
        if (!validSource) {
            initializedForClip = false
            regionStartFrame = 0; regionEndFrame = 0; sourceDownbeatFrame = -1
            return
        }
        regionStartFrame = Math.max(0, Math.min(totalFrames - 1, sourceStart))
        regionEndFrame = Math.max(regionStartFrame + 1, Math.min(totalFrames, sourceEnd))
        sourceDownbeatFrame = -1
        songDownbeatQn = nearestBarDownbeat(clipStartQn)
        syncedSourceStartFrame = sourceStart; syncedSourceEndFrame = sourceEnd
        initializedForClip = true
    }
    function captureEditHead() {
        if (!studio) return
        editBaseRevision = String(studio.revisionId || "")
        editBaseBranch = String(studio.branchName || "")
    }
    function captureRangeHead(force) {
        if (!studio || (!force && pendingRange)) return
        rangeBaseRevision = String(studio.revisionId || "")
        rangeBaseBranch = String(studio.branchName || "")
    }
    function requestPeaks() {
        if (!visible) return
        peakTimeout.stop()
        if (!validSource) {
            waveformPeaks = []; peaksAssetKey = ""; peaksPending = false
            peakRequestId = ""; peakRequestAssetKey = ""; requestedPeaksAssetKey = ""
            peaksFirstFrame = 0; peaksFrameCount = 0
            peaksSourceSampleRate = 0; peaksSourceFrameCount = 0
            peakStatus = audioClip ? "素材元数据不可用" : "选择音频或参考片段"
            return
        }
        const key = waveformSourceKey
        if (requestedPeaksAssetKey === key &&
                ((peaksPending && peakRequestAssetKey === key) || peaksForCurrentSource)) return
        waveformPeaks = []; peaksAssetKey = ""
        peaksFirstFrame = 0; peaksFrameCount = 0
        peaksSourceSampleRate = 0; peaksSourceFrameCount = 0
        peaksPending = false; peakRequestId = ""; peakRequestAssetKey = ""
        if (!studio || typeof studio.requestWaveformPeaks !== "function") {
            peakStatus = "宿主未提供真实波形峰值请求"
            return
        }
        requestedPeaksAssetKey = key
        peakRequestAssetKey = key
        peakRequestSerial += 1
        peakRequestId = "audio." + key + "." + Date.now() + "." + peakRequestSerial
        peaksPending = true
        peakStatus = "正在读取素材峰值…"
        studio.requestWaveformPeaks(assetId, peakRequestId, 2048)
        peakTimeout.restart()
    }
    function receivePeaks(sourceId, requestId, samples, firstFrame, frameCount, sampleRate, sourceFrameCount) {
        if (!peaksPending || String(requestId) !== peakRequestId ||
                peakRequestAssetKey !== waveformSourceKey || String(sourceId) !== assetId) return
        const values = Array.isArray(samples) ? samples : []
        const first = Number(firstFrame), frames = Number(frameCount)
        const rate = Number(sampleRate), total = Number(sourceFrameCount)
        if (!values.length || first !== 0 || frames !== totalFrames || total !== totalFrames || rate !== sourceRate) {
            waveformPeaks = []; peaksAssetKey = ""
            peakStatus = "峰值元数据与原始素材不匹配；未显示波形"
        } else {
            waveformPeaks = values
            peaksFirstFrame = first; peaksFrameCount = frames
            peaksSourceSampleRate = rate; peaksSourceFrameCount = total
            peaksAssetKey = waveformSourceKey
            peakStatus = "真实源波形 · " + values.length + " 立体声峰值桶"
        }
        peaksPending = false
        peakRequestAssetKey = ""
        peakTimeout.stop()
    }
    function failPeaks(sourceId, requestId, error) {
        if (!peaksPending || String(requestId) !== peakRequestId ||
                peakRequestAssetKey !== waveformSourceKey || String(sourceId) !== assetId) return
        waveformPeaks = []; peaksAssetKey = ""
        peaksPending = false; peakRequestAssetKey = ""
        peakStatus = "无法读取真实波形：" + String(error || "未知素材错误")
        peakTimeout.stop()
    }
    function setRegion(start, end) {
        if (!validSource || totalFrames < 1) return
        const startValue = Number(start), endValue = Number(end)
        if (!Number.isFinite(startValue) || !Number.isFinite(endValue)) return
        let a = Math.max(0, Math.min(totalFrames, Math.round(startValue)))
        let b = Math.max(0, Math.min(totalFrames, Math.round(endValue)))
        if (b < a) { const swap = a; a = b; b = swap }
        if (b <= a) {
            if (a >= totalFrames) a = totalFrames - 1
            b = Math.min(totalFrames, a + 1)
        }
        regionStartFrame = a; regionEndFrame = b
    }
    function commitRegionStart(value) {
        const frame = Number(value)
        if (!Number.isSafeInteger(frame) || frame < 0 || frame >= regionEndFrame || frame >= totalFrames) {
            panelStatus = "源入点必须为不小于 0 且小于出点的整数帧"
            return
        }
        captureRangeHead(true)
        regionStartFrame = frame
    }
    function commitRegionEnd(value) {
        const frame = Number(value)
        if (!Number.isSafeInteger(frame) || frame <= regionStartFrame || frame > totalFrames) {
            panelStatus = "源出点是左闭右开区间的结束帧，必须大于入点且不超过素材帧数"
            return
        }
        captureRangeHead(true)
        regionEndFrame = frame
    }
    function dispatchOperations(operations, label, expectedHead, branch, rangeCommit) {
        if (!studio || typeof studio.dispatchBatch !== "function" || operationPending) {
            panelStatus = "宿主尚未提供版本锁定的批量编辑"
            return false
        }
        let head = String(expectedHead || editBaseRevision || "")
        let targetBranch = String(branch || editBaseBranch || "")
        if (!head || !targetBranch) {
            captureEditHead()
            head = editBaseRevision; targetBranch = editBaseBranch
        }
        if (!head || !targetBranch) {
            panelStatus = "无法取得当前工程版本；未提交编辑"
            return false
        }
        operationPending = true
        operationContextKey = editContextKey
        pendingRangeCommit = !!rangeCommit
        panelStatus = label
        studio.dispatchBatch(operations, label, head, targetBranch)
        return true
    }
    function dispatchClipFields(fields, label, expectedHead, branch, rangeCommit) {
        if (!validAudioTrack || !validAudioClip) return false
        return dispatchOperations([{ op: "clip.update", clip_id: audioClip.id, fields: fields }],
                                  label, expectedHead, branch, rangeCommit)
    }
    function applySourceRange() {
        if (!pendingRange || !validSource || operationPending) return
        if (!rangeBaseRevision || !rangeBaseBranch) captureRangeHead(true)
        const fields = {
            source_start_frame: Math.round(regionStartFrame),
            source_end_frame: Math.round(regionEndFrame)
        }
        if (!audioClip.loop) {
            const duration = (regionEndFrame - regionStartFrame) / sourceRate
            const endQn = qnAfterSeconds(clipStartQn, duration)
            if (!Number.isFinite(endQn) || endQn <= clipStartQn) { panelStatus = "无法按工程速度换算所选源区间"; return }
            fields.length = timeObject(endQn - clipStartQn)
            if (audioClip.timebase === "absolute") fields.absolute_duration_frames = Math.max(1, Math.round(duration * projectRate))
        }
        dispatchClipFields(fields, "正在应用源切点…", rangeBaseRevision, rangeBaseBranch, true)
    }
    function applyGainDb(value) {
        const db = Number(value)
        if (!Number.isFinite(db) || db < -96 || db > 24) { panelStatus = "片段增益范围为 −96 至 +24 dB"; return }
        captureEditHead()
        dispatchClipFields({ gain: db <= -96 ? 0 : Math.pow(10, db / 20) },
                           "正在更新片段增益…", editBaseRevision, editBaseBranch, false)
    }
    function setLoop(enabled) {
        if (!validAudioClip) return
        captureEditHead()
        dispatchClipFields({ loop: !!enabled }, enabled ? "正在启用源区间循环…" : "正在关闭源区间循环…",
                           editBaseRevision, editBaseBranch, false)
    }
    function applyTrackPan(value) {
        const percent = Number(value)
        if (!Number.isFinite(percent) || percent < -100 || percent > 100) { panelStatus = "轨道声像范围为 −100 至 +100%"; return }
        if (!validAudioTrack || !studio || operationPending) return
        captureEditHead()
        dispatchOperations([{ op: "mixer.set", track_id: track.id, fields: { pan: percent / 100 } }],
                           "正在更新轨道声像…", editBaseRevision, editBaseBranch, false)
    }
    function chooseSongDownbeat(value) {
        const numeric = Number(value)
        if (!Number.isFinite(numeric) || numeric < 0) { panelStatus = "目标位置必须是非负四分音符位置"; return }
        captureRangeHead(false)
        songDownbeatQn = nearestBarDownbeat(numeric)
        panelStatus = "目标已吸附到 " + barBeatLabel(songDownbeatQn)
    }
    function buildTimebaseFields(target) {
        if (!validAudioClip) return { ok: false, error: "未选择有效音频片段" }
        if (target !== "musical" && target !== "absolute") return { ok: false, error: "不支持的定位方式" }
        const current = audioClip.timebase === "absolute" ? "absolute" : "musical"
        if (target === current) return { ok: true, noOp: true, fields: {} }
        if (!(projectRate > 0)) return { ok: false, error: "工程采样率不可用；未更改定位方式" }
        const fields = { timebase: target }
        if (target === "absolute") {
            const startQn = clipStartQn, lengthQn = clipLengthQn
            if (!Number.isFinite(startQn) || !Number.isFinite(lengthQn) || startQn < 0 || lengthQn <= 0)
                return { ok: false, error: "片段的拍点区间无效；未锁定时间" }
            const startFrame = frameAtQn(startQn)
            const endFrame = frameAtQn(startQn + lengthQn)
            const durationFrames = endFrame - startFrame
            if (!Number.isSafeInteger(startFrame) || !Number.isSafeInteger(endFrame) ||
                    !Number.isSafeInteger(durationFrames) || durationFrames < 1)
                return { ok: false, error: "当前拍点区间无法表示为非零工程帧；未锁定时间" }
            fields.absolute_frame_anchor = startFrame
            fields.absolute_duration_frames = durationFrames
        } else {
            const startFrame = Number(audioClip.absolute_frame_anchor || 0)
            const durationFrames = Number(absoluteDurationFrames)
            if (!Number.isSafeInteger(startFrame) || startFrame < 0 ||
                    !Number.isSafeInteger(durationFrames) || durationFrames < 1)
                return { ok: false, error: "绝对帧起止无效；未切换到随拍定位" }
            const startQn = clipStartQn
            const endQn = qnAfterSeconds(startQn, durationFrames / projectRate)
            const lengthQn = endQn - startQn
            if (!Number.isFinite(startQn) || !Number.isFinite(lengthQn) || startQn < 0 || lengthQn <= 0)
                return { ok: false, error: "绝对帧区间无法换算成非零拍点时长；未切换" }
            const start = timeObject(startQn), length = timeObject(lengthQn)
            if (!Number.isSafeInteger(start.numerator) || !Number.isSafeInteger(length.numerator) ||
                    length.numerator <= 0 ||
                    frameAtQn(qn(start)) !== startFrame ||
                    frameAtQn(qn(start) + qn(length)) !== startFrame + durationFrames)
                return { ok: false, error: "当前速度下的拍点精度不能保留原工程帧起止；未切换" }
            fields.start = start
            fields.length = length
            fields.absolute_frame_anchor = 0
            fields.absolute_duration_frames = 0
        }
        return { ok: true, noOp: false, fields: fields }
    }
    function setClipTimebase(target) {
        if (!validAudioTrack || !validAudioClip || operationPending) return
        const plan = buildTimebaseFields(target)
        if (!plan.ok) { panelStatus = plan.error; return }
        if (plan.noOp) return
        captureEditHead()
        const label = target === "absolute" ? "锁定音频片段工程时间" : "将音频片段改为随拍定位"
        dispatchClipFields(plan.fields, label, editBaseRevision, editBaseBranch, false)
    }
    function alignToSongDownbeat() {
        if (!validSource || !validAudioClip || sourceDownbeatFrame < regionStartFrame || sourceDownbeatFrame >= regionEndFrame) {
            panelStatus = "请先在所选源区间内标记一个强拍"
            return
        }
        const sourceOffsetSeconds = (sourceDownbeatFrame - regionStartFrame) / sourceRate
        const nextStart = qnBeforeSeconds(songDownbeatQn, sourceOffsetSeconds)
        if (!Number.isFinite(nextStart) || nextStart < -1e-8) {
            panelStatus = "源强拍位于目标之前；无法在曲首前放置片段"
            return
        }
        const duration = (regionEndFrame - regionStartFrame) / sourceRate
        const nextEnd = qnAfterSeconds(Math.max(0, nextStart), duration)
        if (!Number.isFinite(nextEnd) || nextEnd <= nextStart) { panelStatus = "无法按原始采样率换算片段长度"; return }
        const fields = {
            start: timeObject(Math.max(0, nextStart)),
            length: timeObject(nextEnd - Math.max(0, nextStart)),
            source_start_frame: Math.round(regionStartFrame),
            source_end_frame: Math.round(regionEndFrame)
        }
        if (audioClip.timebase === "absolute") {
            const anchorFrame = frameAtQn(songDownbeatQn) - Math.round(sourceOffsetSeconds * projectRate)
            if (anchorFrame < 0) { panelStatus = "强拍对应位置会落在曲首之前，未更改片段"; return }
            fields.absolute_frame_anchor = anchorFrame
            fields.absolute_duration_frames = Math.max(1, Math.round(duration * projectRate))
        }
        dispatchClipFields(fields, "正在按源强拍对齐到 " + barBeatLabel(songDownbeatQn) + "…",
                           rangeBaseRevision, rangeBaseBranch, true)
    }
    function requestSharedZoom(factor, anchorX) {
        if (!(pixelsPerQuarter > 0) || !(factor > 0)) return
        const origin = Math.max(0, Math.min(width, timeOrigin))
        const x = Math.max(origin, Math.min(width, anchorX))
        const anchorQn = visibleStartQuarterNotes + (x - origin) / pixelsPerQuarter
        const nextScale = Math.max(4, Math.min(1024, pixelsPerQuarter * factor))
        viewportRequested(anchorQn - (x - origin) / nextScale, nextScale)
    }

    onEditContextKeyChanged: {
        syncClipState(false)
        songRuler.requestPaint()
    }
    onWaveformSourceKeyChanged: {
        requestedPeaksAssetKey = ""
        peakRequestId = ""; peakRequestAssetKey = ""; peaksPending = false
        peakTimeout.stop()
        syncClipState(true)
        if (visible) {
            requestPeaks()
            songRuler.requestPaint()
            Qt.callLater(function() {
                if (!root.visible || !root.validSource) return
                waveform.selectionStartFrame = root.regionStartFrame
                waveform.selectionEndFrame = root.regionEndFrame
                waveform.fitSource()
            })
        }
    }
    onVisibleChanged: {
        if (!visible) {
            peakTimeout.stop()
            if (peaksPending) {
                peaksPending = false
                peakRequestId = ""; peakRequestAssetKey = ""; requestedPeaksAssetKey = ""
            }
            if (waveform) {
                if (waveform.gesture && waveform.gesture !== "marker") {
                    waveform.selectionStartFrame = waveform.savedStart
                    waveform.selectionEndFrame = waveform.savedEnd
                }
                waveform.gesture = ""
                waveform.markDownbeat = false
            }
        } else {
            syncClipState(false)
            if (!peaksForCurrentSource && !peaksPending) requestPeaks()
            songRuler.requestPaint()
            Qt.callLater(function() {
                if (!root.visible || !root.validSource) return
                waveform.selectionStartFrame = root.regionStartFrame
                waveform.selectionEndFrame = root.regionEndFrame
                waveform.fitSource()
            })
        }
    }
    onAudioClipChanged: { syncClipState(false); songRuler.requestPaint() }
    onTrackChanged: { syncClipState(false); songRuler.requestPaint() }
    onProjectChanged: {
        syncClipState(false)
        if (visible && !peaksForCurrentSource && !peaksPending) requestPeaks()
        if (visible) songRuler.requestPaint()
    }
    onVisibleStartQuarterNotesChanged: songRuler.requestPaint()
    onPixelsPerQuarterChanged: songRuler.requestPaint()
    onTimeOriginChanged: songRuler.requestPaint()
    onRegionStartFrameChanged: { songRuler.requestPaint(); if (waveform) waveform.selectionStartFrame = regionStartFrame }
    onRegionEndFrameChanged: { songRuler.requestPaint(); if (waveform) waveform.selectionEndFrame = regionEndFrame }
    onSourceDownbeatFrameChanged: songRuler.requestPaint()
    onSongDownbeatQnChanged: songRuler.requestPaint()
    onAlignmentContractChanged: alignmentChanged(alignmentContract)
    Component.onCompleted: { syncClipState(true); if (visible) requestPeaks() }
    Keys.onEscapePressed: event => {
        if (operationPending) return
        syncClipState()
        event.accepted = true
    }

    Connections {
        target: root.studio
        ignoreUnknownSignals: true
        function onWaveformPeaksReady(sourceId, requestId, peaks, firstFrame, frameCount, sourceSampleRate, sourceFrameCount) {
            root.receivePeaks(sourceId, requestId, peaks, firstFrame, frameCount, sourceSampleRate, sourceFrameCount)
        }
        function onWaveformPeaksFailed(sourceId, requestId, error) {
            root.failPeaks(sourceId, requestId, error)
        }
        function onOperationFinished(ok, error) {
            if (!root.operationPending) return
            if (root.operationContextKey !== root.editContextKey) {
                root.operationPending = false
                root.pendingRangeCommit = false
                root.operationContextKey = ""
                return
            }
            const rangeCommit = root.pendingRangeCommit
            root.operationPending = false
            root.pendingRangeCommit = false
            root.operationContextKey = ""
            if (ok) {
                root.panelStatus = "已提交 · 可撤销"
                root.captureEditHead()
                if (rangeCommit) root.captureRangeHead(true)
                root.syncClipState(false)
            } else {
                const message = String(error || "编辑失败")
                const stale = message.toLowerCase().indexOf("stale") >= 0 || message.toLowerCase().indexOf("head") >= 0
                             || message.indexOf("版本") >= 0 || message.indexOf("过期") >= 0
                root.panelStatus = stale ? "工程版本已变化；本次未提交。请检查并重新确认切点后重试" : message
                if (stale) {
                    root.captureEditHead()
                    root.captureRangeHead(true)
                }
            }
        }
    }
    Timer {
        id: peakTimeout
        interval: 8000
        repeat: false
        onTriggered: {
            if (root.peaksPending) {
                root.peaksPending = false
                root.peakStatus = "波形峰值请求超时；未显示合成波形"
            }
        }
    }

    Flickable {
        id: scroll
        anchors.fill: parent
        contentWidth: width
        contentHeight: column.implicitHeight + 22 * root.densityScale
        clip: true
        boundsBehavior: Flickable.StopAtBounds
        ScrollBar.vertical: ScrollBar { policy: scroll.contentHeight > scroll.height ? ScrollBar.AsNeeded : ScrollBar.AlwaysOff }

        Column {
            id: column
            x: 12 * root.densityScale
            y: 9 * root.densityScale
            width: Math.max(0, scroll.width - 24 * root.densityScale)
            spacing: 7 * root.densityScale

            Row {
                width: parent.width
                height: 25 * root.densityScale
                spacing: 9 * root.densityScale
                Ink {
                    text: root.isReference ? "参考素材" : "音频素材"
                    color: root.isReference ? S.lilac : root.accent
                    font.pixelSize: 15
                    font.weight: Font.DemiBold
                }
                Ink {
                    width: Math.max(80, parent.width - 420 * root.densityScale)
                    text: root.asset ? String(root.asset.id) : root.audioClip ? "素材元数据缺失" : "未选择音频片段"
                    color: root.asset ? S.sub : S.red
                    font.pixelSize: 11
                    numeric: true
                }
                Ink {
                    visible: !!root.audioClip
                    text: root.validSource
                          ? (Math.round(root.sourceRate / 100) / 10) + " kHz · " + Number(root.asset.channels || 0) + " ch · " + Number(root.totalFrames).toLocaleString(Qt.locale(), "f", 0) + " 帧"
                          : ""
                    color: S.ink
                    font.pixelSize: 11
                    numeric: true
                }
                Ink {
                    visible: !!root.audioClip
                    text: root.validSource ? root.regionDurationSeconds.toFixed(3) + " s 源区间" : ""
                    color: S.sub
                    font.pixelSize: 11
                    numeric: true
                }
            }

            Row {
                width: parent.width
                height: 22 * root.densityScale
                spacing: 8 * root.densityScale
                Ink {
                    text: root.audioClip ? "当前定位" : ""
                    color: S.ink
                    font.pixelSize: 11
                }
                Ink {
                    visible: !!root.audioClip
                    text: root.validSource ? "源 " + (Math.round(root.sourceRate / 100) / 10) + " kHz → 工程 " + (Math.round(root.projectRate / 100) / 10) + " kHz · 原始速度，不做时间拉伸"
                                          : "原始素材速率 / 帧数不可用"
                    color: root.validSource ? S.sub : S.red
                    font.pixelSize: 11
                }
                Item { width: Math.max(0, parent.width - 650 * root.densityScale); height: 1 }
                Pad {
                    height: 22 * root.densityScale; label: "适合素材"; pixels: 11; enabled: root.validSource
                    hint: "适合整个原始素材；鼠标滚轮可在指针位置缩放"
                    onClicked: waveform.fitSource()
                }
                Pad {
                    objectName: "audio.markDownbeat"
                    height: 22 * root.densityScale; label: "标记强拍"; pixels: 11
                    checked: waveform.markDownbeat; enabled: root.validSource
                    hint: "开启后点击波形标记一个源帧强拍；右键波形也可直接标记"
                    onClicked: waveform.markDownbeat = !waveform.markDownbeat
                }
            }
            Row {
                objectName: "audio.timebase.row"
                width: parent.width
                height: 27 * root.densityScale
                spacing: 6 * root.densityScale
                Ink { text: "定位方式"; color: S.sub; width: 70 * root.densityScale; font.pixelSize: 11 }
                Pad {
                    objectName: "audio.timebase.musical"
                    label: "随拍定位"; width: 116 * root.densityScale; height: 25 * root.densityScale
                    pixels: 11; accent: root.accent
                    checked: !!root.audioClip && root.audioClip.timebase !== "absolute"
                    enabled: root.validAudioClip && !root.operationPending
                    hint: "保持小节/拍位置；BPM变化会改变实际秒数，素材按原始速率播放、不拉伸"
                    onClicked: root.setClipTimebase("musical")
                }
                Pad {
                    objectName: "audio.timebase.absolute"
                    label: "锁定时间"; width: 116 * root.densityScale; height: 25 * root.densityScale
                    pixels: 11; accent: root.accent
                    checked: !!root.audioClip && root.audioClip.timebase === "absolute"
                    enabled: root.validAudioClip && !root.operationPending
                    hint: "保持工程采样帧起止；BPM变化会改变小节位置，素材不拉伸"
                    onClicked: root.setClipTimebase("absolute")
                }
                Ink {
                    objectName: "audio.timebase.behavior"
                    width: Math.max(0, parent.width - 320 * root.densityScale)
                    text: !root.audioClip ? "选择音频片段后可设置定位方式"
                          : root.audioClip.timebase === "absolute"
                            ? "BPM变化不改工程帧起止；小节位置会变"
                            : "BPM变化改实际秒数；保持拍点位置"
                    color: S.sub
                    font.pixelSize: 10
                }
            }

            AudioWaveform {
                id: waveform
                width: column.width
                height: Math.max(74 * root.densityScale, Math.min(165 * root.densityScale, scroll.height * 0.40))
                studio: root.studio
                densityScale: root.densityScale
                accent: root.accent
                peaks: root.waveformPeaks
                sourceKey: root.waveformSourceKey
                peaksSourceKey: root.peaksForCurrentSource ? root.peaksAssetKey : ""
                sourceFrames: root.totalFrames
                sourceSampleRate: root.sourceRate
                selectionStartFrame: root.regionStartFrame
                peaksFirstFrame: root.peaksFirstFrame
                peaksFrameCount: root.peaksFrameCount
                peaksSourceSampleRate: root.peaksSourceSampleRate
                peaksSourceFrameCount: root.peaksSourceFrameCount
                selectionEndFrame: root.regionEndFrame
                downbeatFrame: root.sourceDownbeatFrame
                onSelectionGestureBegan: root.captureRangeHead(true)
                onSelectionEdited: (start, end) => root.setRegion(start, end)
                onDownbeatRequested: frame => {
                    root.captureRangeHead(false)
                    root.sourceDownbeatFrame = Math.max(root.regionStartFrame, Math.min(root.regionEndFrame - 1, Math.round(frame)))
                    root.panelStatus = "源强拍标记：第 " + root.sourceDownbeatFrame + " 帧"
                    waveform.markDownbeat = false
                }
            }

            Row {
                width: parent.width
                height: 27 * root.densityScale
                spacing: 7 * root.densityScale
                Ink { text: "源入点"; color: S.sub; width: 44 * root.densityScale; font.pixelSize: 11 }
                Entry {
                    objectName: "audio.sourceStartFrame"
                    width: 98 * root.densityScale; height: 25 * root.densityScale; numeric: true; pixels: 11
                    value: String(Math.round(root.regionStartFrame)); display: value + " 帧"
                    hint: "源采样帧入点（包含）；允许输入整数帧"
                    enabled: root.validSource && !root.operationPending
                    onCommit: next => root.commitRegionStart(next)
                }
                Ink { text: "源出点（不含）"; color: S.sub; width: 74 * root.densityScale; font.pixelSize: 11 }
                Entry {
                    objectName: "audio.sourceEndFrame"
                    width: 98 * root.densityScale; height: 25 * root.densityScale; numeric: true; pixels: 11
                    value: String(Math.round(root.regionEndFrame)); display: value + " 帧"
                    hint: "源采样帧出点（左闭右开，不包含该帧）"
                    enabled: root.validSource && !root.operationPending
                    onCommit: next => root.commitRegionEnd(next)
                }
                Ink {
                    text: root.validSource ? "区间 [" + Math.round(root.regionStartFrame) + ", " + Math.round(root.regionEndFrame) + ") · " + root.regionDurationSeconds.toFixed(4) + " s"
                                        : ""
                    color: S.ink
                    numeric: true
                    font.pixelSize: 11
                    width: Math.max(50, parent.width - 461 * root.densityScale)
                }
                Pad {
                    objectName: "audio.applySourceRange"; width: 112 * root.densityScale
                    label: "应用源切点"; pixels: 11; solid: true; accent: root.accent
                    enabled: root.pendingRange && root.validSource && !root.operationPending
                    hint: "将半开源帧区间写入选中片段，并按源采样率保留原始时长"
                    onClicked: root.applySourceRange()
                }
            }

            Row {
                width: parent.width
                height: 25 * root.densityScale
                spacing: 6 * root.densityScale
                Ink { text: "片段增益"; color: S.sub; width: 48 * root.densityScale; font.pixelSize: 11 }
                Entry {
                    objectName: "audio.clipGainDb"
                    width: 74 * root.densityScale; height: 23 * root.densityScale; numeric: true; pixels: 11
                    value: root.gainDb.toFixed(2); display: value + " dB"
                    hint: "片段线性增益的 dB 表示；范围 −96 至 +24 dB"
                    enabled: root.validAudioClip && !root.operationPending
                    onCommit: next => root.applyGainDb(next)
                }
                Pad {
                    objectName: "audio.loop"
                    width: 96 * root.densityScale
                    height: 23 * root.densityScale; pixels: 11
                    icon: "loop"; label: "循环"
                    checked: !!(root.audioClip && root.audioClip.loop)
                    enabled: root.validAudioClip && !root.operationPending
                    hint: "真实 clip.loop 字段；循环当前半开源区间"
                    onClicked: root.setLoop(!(root.audioClip && root.audioClip.loop))
                }
                Ink { text: "轨道声像"; color: S.sub; width: 51 * root.densityScale; font.pixelSize: 11 }
                Entry {
                    objectName: "audio.trackPan"
                    width: 68 * root.densityScale; height: 23 * root.densityScale; numeric: true; pixels: 11
                    value: String(Math.round(Number(root.track && root.track.pan || 0) * 100))
                    display: value + "%"
                    hint: "编辑所属音频/参考轨道声像（模型没有单片段 pan）；范围 −100 至 +100%"
                    enabled: root.validAudioTrack && !root.operationPending
                    onCommit: next => root.applyTrackPan(next)
                }
                Ink {
                    width: Math.max(40, parent.width - 407 * root.densityScale)
                    text: root.isReference ? "参考轨不进主混音；到「分析」选择「参考曲」试听。" : ""
                    color: S.lilac
                    font.pixelSize: 11
                }
            }

            Row {
                width: parent.width
                height: 26 * root.densityScale
                spacing: 7 * root.densityScale
                Ink { text: "作品小节起点"; color: S.sub; width: 92 * root.densityScale; font.pixelSize: 11 }
                Entry {
                    objectName: "audio.songDownbeatQn"
                    width: 110 * root.densityScale; height: 24 * root.densityScale; numeric: true; pixels: 11
                    value: Number(root.songDownbeatQn).toFixed(3)
                    display: value + " QN"
                    hint: "四分音符位置；提交时吸附到最近小节强拍。也可点击下方共享时间标尺选取。"
                    onCommit: next => root.chooseSongDownbeat(next)
                }
                Ink {
                    text: root.barBeatLabel(root.songDownbeatQn)
                    width: 112 * root.densityScale
                    color: root.accent
                    font.pixelSize: 11
                }
                Item { width: Math.max(0, parent.width - 542 * root.densityScale); height: 1 }
                Pad {
                    objectName: "audio.alignDownbeat"
                    label: "对齐源强拍 → 作品强拍"; width: 200 * root.densityScale; pixels: 11; solid: true; accent: S.lilac
                    enabled: root.validSource && root.validAudioClip && root.sourceDownbeatFrame >= root.regionStartFrame && root.sourceDownbeatFrame < root.regionEndFrame && !root.operationPending
                    hint: "以源采样率和工程速度图计算片段起点；仅对齐位置，不做时间拉伸或试听"
                    onClicked: root.alignToSongDownbeat()
                }
            }

            Item {
                width: parent.width
                height: 42 * root.densityScale
                Rectangle {
                    anchors.fill: parent
                    color: "#191c21"
                    radius: 4
                    border.color: S.line
                }
                Ink {
                    x: 8 * root.densityScale
                    y: 0
                    width: Math.max(20, root.timeOrigin - 14 * root.densityScale)
                    height: parent.height
                    text: "作品节拍 · 点击选强拍"
                    color: S.sub
                    font.pixelSize: 10
                    elide: Text.ElideRight
                }
                Canvas {
                    id: songRuler
                    anchors.fill: parent
                    onPaint: {
                        const ctx = getContext("2d")
                        ctx.clearRect(0, 0, width, height)
                        const origin = Math.max(0, Math.min(width, root.timeOrigin))
                        const scale = root.pixelsPerQuarter
                        if (!(scale > 0) || origin >= width) return
                        const begin = root.visibleStartQuarterNotes
                        const end = begin + (width - origin) / scale
                        const meters = (root.project.time_signature_map || []).slice().map(item => ({
                            at: root.qn(item.at), numerator: Number(item.numerator || 4), denominator: Number(item.denominator || 4)
                        })).sort((a, b) => a.at - b.at)
                        if (!meters.length) meters.push({ at: 0, numerator: 4, denominator: 4 })
                        ctx.font = "10px monospace"
                        for (let m = 0; m < meters.length; ++m) {
                            const meter = meters[m]
                            const segStart = Math.max(begin, meter.at)
                            const segEnd = Math.min(end, m + 1 < meters.length ? meters[m + 1].at : end)
                            if (segEnd <= segStart) continue
                            const beat = 4 / meter.denominator
                            const bar = meter.numerator * beat
                            if (!(beat > 0 && bar > 0)) continue
                            let q = meter.at + Math.ceil((segStart - meter.at - 1e-8) / beat) * beat
                            for (let count = 0; q <= segEnd + 1e-8 && count < 2000; q += beat, ++count) {
                                const x = origin + (q - begin) * scale
                                const local = Math.max(0, q - meter.at)
                                const isBar = Math.abs((local % bar)) < 1e-7 || Math.abs((local % bar) - bar) < 1e-7
                                ctx.strokeStyle = isBar ? "#636a74" : "#3b4149"
                                ctx.lineWidth = isBar ? 1.4 : 1
                                ctx.beginPath(); ctx.moveTo(x, isBar ? 0 : 12); ctx.lineTo(x, 31); ctx.stroke()
                                if (isBar) {
                                    const barNumber = Math.floor(local / bar) + 1
                                    ctx.fillStyle = "#abb1bb"
                                    ctx.fillText(String(barNumber), x + 3, 11)
                                }
                            }
                        }
                        const targetX = origin + (root.songDownbeatQn - begin) * scale
                        if (targetX >= origin && targetX <= width) {
                            ctx.strokeStyle = "#ffbd63"
                            ctx.lineWidth = 2
                            ctx.beginPath(); ctx.moveTo(targetX, 0); ctx.lineTo(targetX, height); ctx.stroke()
                        }
                    }
                }
                MouseArea {
                    anchors.fill: parent
                    anchors.leftMargin: Math.max(0, Math.min(parent.width, root.timeOrigin))
                    acceptedButtons: Qt.LeftButton
                    cursorShape: Qt.PointingHandCursor
                    onClicked: mouse => {
                        if (!(root.pixelsPerQuarter > 0)) return
                        const origin = Math.max(0, Math.min(root.width, root.timeOrigin))
                        const qnAt = root.visibleStartQuarterNotes + (origin + mouse.x - origin) / root.pixelsPerQuarter
                        root.captureRangeHead(false)
                        root.songDownbeatQn = root.nearestBarDownbeat(qnAt)
                        root.panelStatus = "目标强拍：" + root.barBeatLabel(root.songDownbeatQn)
                    }
                    onWheel: wheel => {
                        root.requestSharedZoom(wheel.angleDelta.y > 0 ? 1.2 : 1 / 1.2, wheel.x + Math.max(0, Math.min(parent.width, root.timeOrigin)))
                        wheel.accepted = true
                    }
                }
            }

            Row {
                width: parent.width
                height: 22 * root.densityScale
                spacing: 8 * root.densityScale
                Ink { width: 195 * root.densityScale; text: root.peakStatus; color: root.peaksForCurrentSource ? S.mint : S.dim; font.pixelSize: 10 }
                Ink {
                    width: Math.max(90, parent.width - 379 * root.densityScale)
                    text: root.isReference
                          ? "参考段 [" + Math.round(root.regionStartFrame) + ", " + Math.round(root.regionEndFrame) + ") · " + (root.sourceDownbeatFrame >= 0 ? "强拍 " + Math.round(root.sourceDownbeatFrame) + " 帧" : "未标记强拍") + " ↔ " + root.songDownbeatQn.toFixed(3) + " QN"
                          : root.audioClip
                            ? (root.sourceDownbeatFrame >= 0 ? "源强拍 " + Math.round(root.sourceDownbeatFrame) + " 帧" : "未标记源强拍") + " ↔ " + root.songDownbeatQn.toFixed(3) + " QN" : ""
                    color: root.isReference ? S.lilac : S.sub
                    numeric: true
                    font.pixelSize: 10
                }
                Item { width: 0; height: 1 }
                Ink { width: 160 * root.densityScale; text: root.panelStatus || (root.operationPending ? "正在提交…" : ""); color: root.panelStatus.indexOf("失败") >= 0 || root.panelStatus.indexOf("无法") >= 0 ? S.red : S.sub; font.pixelSize: 10 }
            }
        }
    }
}
