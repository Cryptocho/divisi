import QtQuick
import Divisi.Timeline 1.0

Item {
    id: root
    required property var studio

    property var project: studio ? studio.project : ({})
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

    signal editClip(string clipId, string scope)

    function setSelection(ids) {
        localSelectionUpdate = true
        selectedIds = ids
        if (studio && studio.setTimelineSelection)
            studio.setTimelineSelection("clip", "", ids)
        lastStudioClipId = studio ? (studio.selectedClipId || "") : ""
        Qt.callLater(function() { root.localSelectionUpdate = false })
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
                    var clipStart = Number(clips[c].start.numerator) / Number(clips[c].start.denominator)
                    var clipLength = Number(clips[c].length.numerator) / Number(clips[c].length.denominator)
                    first = Math.min(first, clipStart)
                    last = Math.max(last, clipStart + clipLength)
                }
                if (last > first) { loopStart = first; loopEnd = last }
            }
        }
        var span = Math.max(loopEnd - loopStart + 2 * barLength, 10 * barLength)
        visibleStartQuarterNotes = loopStart - barLength
        pixelsPerQuarter = Math.max(4, Math.min(1024, width / span))
        initialViewportSet = true
    }

    onProjectChanged: Qt.callLater(function() { fitInitialViewport() })
    onWidthChanged: fitInitialViewport()
    onHeightChanged: fitInitialViewport()
    onScrollYChanged: {
        if (!updatingViewportFromCanvas && studio && studio.setViewport)
            studio.setViewport(visibleStartQuarterNotes, 1.0 / pixelsPerQuarter, scrollY)
    }
    onVisibleStartQuarterNotesChanged: {
        if (!updatingViewportFromCanvas && studio && studio.setViewport)
            studio.setViewport(visibleStartQuarterNotes, 1.0 / pixelsPerQuarter, scrollY)
    }
    onPixelsPerQuarterChanged: {
        if (!updatingViewportFromCanvas && studio && studio.setViewport)
            studio.setViewport(visibleStartQuarterNotes, 1.0 / pixelsPerQuarter, scrollY)
    }
    Component.onCompleted: {
        lastStudioClipId = studio ? (studio.selectedClipId || "") : ""
        fitInitialViewport()
    }

    Connections {
        target: root.studio
        ignoreUnknownSignals: true
        function onProjectChanged() { Qt.callLater(function() { root.fitInitialViewport() }) }
        function onProjectPathChanged() {
            root.initialViewportSet = false
            Qt.callLater(function() { root.fitInitialViewport() })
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
            if (root.studio && root.studio.editClip) root.studio.editClip(clipId, scope)
            root.editClip(clipId, scope)
        }
    }
}
