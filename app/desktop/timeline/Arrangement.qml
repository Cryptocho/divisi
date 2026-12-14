import QtQuick
import Divisi.Timeline 1.0

Item {
    id: root
    required property var studio

    property var project: studio ? studio.project : ({})
    readonly property var stagedPreview: {
        const preview = studio ? studio.stagedMergePreview : null
        if (!preview || !preview.valid || !studio ||
                preview.branch !== studio.branchName ||
                preview.base_revision !== studio.revisionId ||
                (studio.review && studio.review.blind))
            return ({})
        return preview
    }
    readonly property string stagedPreviewText: {
        const sources = stagedPreview.sources || []
        return sources.map(source =>
            "待合并 · " + String(source.source_branch || "来源分支") +
            " / " + String(source.operator || "未知操作者")).join("；")
    }
    property real rowHeight: 44
    property real headerHeight: 28
    property real scrollY: 0
    property var trackColors: []
    property var waveformPeaks: ({})
    property string toolMode: "select"
    property real snapQuarterNotes: 0.25
    property bool independentCopy: true
    property real textScale: 1.0
    property real densityScale: 1.0
    property var selectedIds: studio && studio.selectedClipId ? [studio.selectedClipId] : []
    property real visibleStartQuarterNotes: 0
    property real pixelsPerQuarter: 56
    property bool initialViewportSet: false
    property bool localSelectionUpdate: false
    property string lastStudioClipId: ""
    property bool updatingViewportFromCanvas: false
    property var waveformRequests: ({})
    property var waveformRequestHashes: ({})
    property int waveformRequestSerial: 0

    signal editClip(string clipId, string scope)

    function setSelection(ids) {
        localSelectionUpdate = true
        selectedIds = ids
        if (studio && studio.setTimelineSelection)
            studio.setTimelineSelection("clip", "", ids)
        lastStudioClipId = studio ? (studio.selectedClipId || "") : ""
        Qt.callLater(function() { root.localSelectionUpdate = false })
    }
    function quarterValue(value) {
        if (typeof value === "number") return value
        if (!value) return 0
        var denominator = Number(value.denominator)
        return denominator > 0 ? Number(value.numerator) / denominator : 0
    }
    function assetContentHash(sourceId) {
        var assets = project && project.assets ? project.assets : []
        for (var i = 0; i < assets.length; ++i)
            if (assets[i].id === sourceId) return String(assets[i].content_hash || "")
        return ""
    }
    function quarterAtProjectFrame(frame) {
        var sampleRate = Number(project && project.sample_rate) || 48000
        var targetSeconds = Number(frame) / sampleRate
        var tempos = (project && project.tempo_map ? project.tempo_map : []).slice()
        tempos.sort(function(a, b) { return quarterValue(a.at) - quarterValue(b.at) })
        var qn = 0
        var seconds = 0
        var bpm = 120
        for (var i = 0; i < tempos.length; ++i) {
            var at = quarterValue(tempos[i].at)
            var nextBpm = Number(tempos[i].bpm)
            if (!isFinite(nextBpm) || nextBpm <= 0) continue
            if (at <= qn) { bpm = nextBpm; continue }
            var segmentSeconds = (at - qn) * 60 / bpm
            if (targetSeconds < seconds + segmentSeconds)
                return qn + (targetSeconds - seconds) * bpm / 60
            seconds += segmentSeconds
            qn = at
            bpm = nextBpm
        }
        return qn + (targetSeconds - seconds) * bpm / 60
    }

    function clipTimeBounds(clip) {
        var start = quarterValue(clip.start)
        var length = quarterValue(clip.length)
        if (clip.timebase === "absolute" && Number(clip.absolute_duration_frames) > 0) {
            start = quarterAtProjectFrame(clip.absolute_frame_anchor)
            var end = quarterAtProjectFrame(Number(clip.absolute_frame_anchor) +
                                            Number(clip.absolute_duration_frames))
            return { start: start, end: end }
        }
        return { start: start, end: start + length }
    }

    function requestVisibleWaveforms() {
        if (!studio || !studio.requestWaveformPeaks || !project || !project.clips || width <= 0)
            return
        var tracks = (project.tracks || []).slice()
        tracks.sort(function(a, b) {
            var order = Number(a.order || 0) - Number(b.order || 0)
            if (order !== 0) return order
            var leftId = String(a.id || "")
            var rightId = String(b.id || "")
            return leftId < rightId ? -1 : leftId > rightId ? 1 : 0
        })
        var firstQn = visibleStartQuarterNotes
        var lastQn = firstQn + width / Math.max(1, pixelsPerQuarter)
        var seen = ({})
        for (var i = 0; i < project.clips.length; ++i) {
            var clip = project.clips[i]
            var sourceId = String(clip.asset_id || "")
            if (!sourceId || seen[sourceId]) continue
            var clipRange = clipTimeBounds(clip)
            if (clipRange.end < firstQn || clipRange.start > lastQn) continue
            var row = -1
            for (var trackIndex = 0; trackIndex < tracks.length; ++trackIndex) {
                if (tracks[trackIndex].id === clip.track_id) { row = trackIndex; break }
            }
            if (row < 0) continue
            var trackKind = String(tracks[row].kind || "")
            if (trackKind !== "audio" && trackKind !== "reference") continue
            var rowTop = headerHeight + row * rowHeight - scrollY
            if (rowTop + rowHeight < headerHeight || rowTop > height) continue
            seen[sourceId] = true
            var assetHash = assetContentHash(sourceId)
            if (waveformPeaks[sourceId] &&
                    String(waveformPeaks[sourceId].content_hash || "") === assetHash)
                continue
            if (waveformRequests[sourceId] &&
                    waveformRequestHashes[sourceId] === assetHash)
                continue
            if (waveformPeaks[sourceId]) {
                var stale = Object.assign({}, waveformPeaks || ({}))
                delete stale[sourceId]
                waveformPeaks = stale
            }
            waveformRequestSerial += 1
            var requestId = "timeline-" + sourceId + "-" + waveformRequestSerial
            var pending = Object.assign({}, waveformRequests || ({}))
            pending[sourceId] = requestId
            waveformRequests = pending
            var requestHashes = Object.assign({}, waveformRequestHashes || ({}))
            requestHashes[sourceId] = assetHash
            waveformRequestHashes = requestHashes
            studio.requestWaveformPeaks(sourceId, requestId, 4096)
        }
    }

    function acceptWaveformPeaks(sourceId, requestId, peaks,
                                 firstFrame, frameCount, sourceSampleRate, sourceFrameCount) {
        sourceId = String(sourceId || "")
        if (!sourceId || waveformRequests[sourceId] !== String(requestId) ||
                waveformRequestHashes[sourceId] !== assetContentHash(sourceId)) return
        var cache = Object.assign({}, waveformPeaks || ({}))
        cache[sourceId] = {
            peaks: peaks || [],
            first_frame: Number(firstFrame),
            frame_count: Number(frameCount),
            source_sample_rate: Number(sourceSampleRate),
            source_frame_count: Number(sourceFrameCount),
            content_hash: waveformRequestHashes[sourceId]
        }
        waveformPeaks = cache
        var pending = Object.assign({}, waveformRequests || ({}))
        delete pending[sourceId]
        var requestHashes = Object.assign({}, waveformRequestHashes || ({}))
        delete requestHashes[sourceId]
        waveformRequestHashes = requestHashes
        waveformRequests = pending
    }

    function rejectWaveformPeaks(sourceId, requestId) {
        sourceId = String(sourceId || "")
        if (!sourceId || waveformRequests[sourceId] !== String(requestId)) return
        var pending = Object.assign({}, waveformRequests || ({}))
        delete pending[sourceId]
        var requestHashes = Object.assign({}, waveformRequestHashes || ({}))
        delete requestHashes[sourceId]
        waveformRequestHashes = requestHashes
        waveformRequests = pending
    }

    function deleteSelection() {
        if (!studio) return
        if (selectedIds.length > 0 && studio.deleteTimelineSelection)
            studio.deleteTimelineSelection("clip", "", selectedIds)
        else if (studio.deleteSelection)
            studio.deleteSelection()
    }

    function duplicateSelection() {
        if (!studio) return
        if (selectedIds.length > 0 && studio.duplicateTimelineSelection)
            studio.duplicateTimelineSelection("clip", "", selectedIds)
        else if (studio.duplicateSelection)
            studio.duplicateSelection()
    }

    function zoom(factor) { canvas.zoom(factor) }
    function zoomAt(factor, x) { canvas.zoomAt(factor, x) }
    function splitSelectedAudioAtPlayhead() { canvas.splitSelectedAudioAtPlayhead() }

    // Fit the first real loop once; later project revisions/layout switches preserve the user's viewport.
    function fitInitialViewport() {
        if (initialViewportSet || !studio || width < 100 || !project ||
                !project.tracks || project.tracks.length === 0)
            return
        var barLength = 4.0
        var meters = project.time_signature_map || []
        var loopStart = Number(studio.loopStartQuarterNotes)
        var loopEnd = Number(studio.loopEndQuarterNotes)
        if (!isFinite(loopStart)) loopStart = 0
        for (var i = 0; i < meters.length; ++i) {
            var meterAt = Number(meters[i].at.numerator) / Number(meters[i].at.denominator)
            if (meterAt <= loopStart)
                barLength = Number(meters[i].numerator) * 4.0 / Number(meters[i].denominator)
        }
        if (!studio.loopEnabled || !isFinite(loopEnd) || loopEnd <= loopStart) {
            loopStart = 0
            loopEnd = barLength * 8
            var clips = project.clips || []
            if (clips.length > 0) {
                var first = Infinity
                var last = 0
                for (var c = 0; c < clips.length; ++c) {
                    var bounds = clipTimeBounds(clips[c])
                    first = Math.min(first, bounds.start)
                    last = Math.max(last, bounds.end)
                }
                if (last > first) { loopStart = first; loopEnd = last }
            }
        }
        var span = Math.max(loopEnd - loopStart + 2 * barLength, 10 * barLength)
        visibleStartQuarterNotes = loopStart - barLength
        pixelsPerQuarter = Math.max(4, Math.min(1024, width / span))
        initialViewportSet = true
    }

    onProjectChanged: {
        Qt.callLater(function() {
            root.fitInitialViewport()
            root.requestVisibleWaveforms()
        })
    }
    onWidthChanged: { fitInitialViewport(); requestVisibleWaveforms() }
    onHeightChanged: { fitInitialViewport(); requestVisibleWaveforms() }
    onScrollYChanged: {
        if (!updatingViewportFromCanvas && studio && studio.setViewport)
            studio.setViewport(visibleStartQuarterNotes, 1.0 / pixelsPerQuarter, scrollY)
        requestVisibleWaveforms()
    }
    onVisibleStartQuarterNotesChanged: {
        if (!updatingViewportFromCanvas && studio && studio.setViewport)
            studio.setViewport(visibleStartQuarterNotes, 1.0 / pixelsPerQuarter, scrollY)
        requestVisibleWaveforms()
    }
    onPixelsPerQuarterChanged: {
        if (!updatingViewportFromCanvas && studio && studio.setViewport)
            studio.setViewport(visibleStartQuarterNotes, 1.0 / pixelsPerQuarter, scrollY)
        requestVisibleWaveforms()
    }
    onRowHeightChanged: requestVisibleWaveforms()
    onHeaderHeightChanged: requestVisibleWaveforms()
    Component.onCompleted: {
        lastStudioClipId = studio ? (studio.selectedClipId || "") : ""
        fitInitialViewport()
        requestVisibleWaveforms()
    }

    Connections {
        target: root.studio
        ignoreUnknownSignals: true
        function onProjectChanged() {
            Qt.callLater(function() {
                root.fitInitialViewport()
                root.requestVisibleWaveforms()
            })
        }
        function onProjectPathChanged() {
            root.initialViewportSet = false
            root.waveformPeaks = ({})
            root.waveformRequests = ({})
            root.waveformRequestHashes = ({})
            Qt.callLater(function() {
                root.fitInitialViewport()
                root.requestVisibleWaveforms()
            })
        }
        function onWaveformPeaksReady(sourceId, requestId, peaks, firstFrame,
                                      frameCount, sourceSampleRate, sourceFrameCount) {
            root.acceptWaveformPeaks(sourceId, requestId, peaks, firstFrame,
                                     frameCount, sourceSampleRate, sourceFrameCount)
        }
        function onWaveformPeaksFailed(sourceId, requestId, error) {
            root.rejectWaveformPeaks(sourceId, requestId)
        }
        function onSelectionChanged() {
            var clipId = root.studio ? (root.studio.selectedClipId || "") : ""
            if (!root.localSelectionUpdate && clipId !== root.lastStudioClipId &&
                    root.selectedIds.indexOf(clipId) < 0)
                root.selectedIds = clipId ? [clipId] : []
            root.lastStudioClipId = clipId
        }
    }

    ArrangementCanvas {
        id: canvas
        objectName: "timelineCanvas"
        anchors.fill: parent
        project: root.project
        textScale: root.textScale
        densityScale: root.densityScale
        waveformPeaks: root.waveformPeaks
        rowHeight: root.rowHeight
        headerHeight: root.headerHeight
        scrollY: root.scrollY
        trackColors: root.trackColors
        toolMode: root.toolMode
        snapQuarterNotes: root.snapQuarterNotes
        independentCopy: root.independentCopy
        selectedIds: root.selectedIds
        stagedMergePreview: root.stagedPreview
        visibleStartQuarterNotes: root.visibleStartQuarterNotes
        pixelsPerQuarter: root.pixelsPerQuarter
        playheadQuarterNotes: root.studio ? root.studio.playheadQuarterNotes : 0
        loopEnabled: root.studio ? root.studio.loopEnabled : false
        loopStartQuarterNotes: root.studio ? root.studio.loopStartQuarterNotes : 0
        loopEndQuarterNotes: root.studio ? root.studio.loopEndQuarterNotes : 0

        onSelectionIntent: function(ids) { root.setSelection(ids) }
        onDeleteSelectionRequested: root.deleteSelection()
        onDuplicateSelectionRequested: root.duplicateSelection()
        onEditRequested: function(operation, arguments) {
            if (root.studio && root.studio.dispatchOperation)
                root.studio.dispatchOperation(operation, arguments)
        }
        onEditBatchRequested: function(operations, label) {
            if (root.studio && root.studio.dispatchBatch)
                root.studio.dispatchBatch(operations, label,
                    root.studio.revisionId || "", root.studio.branchName || "")
        }
        onGestureBegan: function(kind, target, initial) {
            if (root.studio && root.studio.beginEditGesture)
                root.studio.beginEditGesture(kind, target, initial)
        }
        onGestureUpdated: function(values) {
            if (root.studio && root.studio.updateEditGesture)
                root.studio.updateEditGesture(values)
        }
        onGestureFinished: function(commit) {
            if (!root.studio) return
            if (commit && root.studio.endEditGesture) root.studio.endEditGesture()
            else if (!commit && root.studio.cancelEditGesture) root.studio.cancelEditGesture()
        }
        onPlayheadSeekRequested: function(position) {
            if (root.studio && root.studio.seek) root.studio.seek(position)
        }
        onLoopRangeRequested: function(enabled, start, end) {
            if (root.studio && root.studio.setLoop) root.studio.setLoop(enabled, start, end)
        }
        onViewportIntent: function(start, quarterNotesPerPixel, verticalOffset) {
            root.updatingViewportFromCanvas = true
            root.visibleStartQuarterNotes = start
            root.pixelsPerQuarter = quarterNotesPerPixel > 0 ? 1.0 / quarterNotesPerPixel : root.pixelsPerQuarter
            root.scrollY = verticalOffset
            root.updatingViewportFromCanvas = false
            if (root.studio && root.studio.setViewport)
                root.studio.setViewport(start, quarterNotesPerPixel, verticalOffset)
        }
        onOpenClipRequested: function(clipId, scope) {
            if (scope === "audio") {
                if (root.studio && root.studio.selectClip) root.studio.selectClip(clipId)
                root.editClip(clipId, "audio")
            } else {
                if (root.studio && root.studio.editClip) root.studio.editClip(clipId, scope)
                root.editClip(clipId, scope)
            }
        }
    }
}
