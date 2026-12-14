pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls

Flickable {
    id: root
    required property var studio
    required property string editor
    required property real densityScale
    required property var track
    required property var device
    required property var instance
    required property color accent
    required property real timeOrigin
    required property real startQN
    required property real pxPerQN
    required property real snap
    required property var staged
    property var reviewRange: null
    readonly property bool blind: !!studio.review.blind
    readonly property var referenceContext:
        (analysisLoader.item as AnalysisPanel)?.monitorReference || null
    function publishStudioSnapshot() {
        const access = studio?.access
        if (!access || typeof access.publishStudioSnapshot !== "function") return
        if (blind) { access.publishStudioSnapshot({}); return }
        const snapshot = {
            kind: "studio_snapshot",
            project_epoch: Number(studio.projectEpoch),
            branch: String(studio.branchName || ""),
            revision: String(studio.revisionId || ""),
            loop_enabled: !!studio.loopEnabled,
            loop_start_qn: Number(studio.loopStartQuarterNotes),
            loop_end_qn: Number(studio.loopEndQuarterNotes)
        }
        const range = reviewRange
        if (range && Number.isSafeInteger(range.startFrame) && Number.isSafeInteger(range.endFrame)
                && range.startFrame >= 0 && range.endFrame > range.startFrame
                && Number.isSafeInteger(range.sampleRate) && range.sampleRate > 0) {
            snapshot.review_window = {
                frame_start: range.startFrame, frame_end: range.endFrame, sample_rate: range.sampleRate
            }
        }
        const review = studio.review || ({})
        const otherMonitoring = !!review.monitorActive || !!review.tapBusy || !!review.analysisBusy
            || !!(analysisLoader.item as AnalysisPanel)?.live
        if (!otherMonitoring) {
            if (studio.selectedTrackId) snapshot.selected_track_id = String(studio.selectedTrackId)
            if (studio.selectedClipId) snapshot.selected_clip_id = String(studio.selectedClipId)
            if (referenceContext) snapshot.reference_context = referenceContext
            snapshot.transport = {
                playing: !!studio.playing, playhead_qn: Number(studio.playheadQuarterNotes)
            }
            if (studio.capabilities?.meters_available)
                snapshot.meters = {
                    master_peak_left: Number(studio.masterPeakLeft),
                    master_peak_right: Number(studio.masterPeakRight)
                }
        }
        access.publishStudioSnapshot(snapshot)
    }
    onBlindChanged: {
        if (blind) pendingHistoryComparison = null
        publishStudioSnapshot()
    }
    onReferenceContextChanged: publishStudioSnapshot()
    onReviewRangeChanged: publishStudioSnapshot()
    onTrackChanged: publishStudioSnapshot()
    onInstanceChanged: publishStudioSnapshot()
    signal inspectBranch(string branchName, string revisionId)
    signal compareRequested()
    signal editReference(string clipId)
    signal viewportRequested(real start, real scale)
    property var pendingHistoryComparison: null
    function compareHistory(branch, beforeRevision, afterRevision) {
        if (blind || !branch || !beforeRevision || !afterRevision || beforeRevision === afterRevision) return
        pendingHistoryComparison = {
            branch:branch, beforeRevision:beforeRevision, afterRevision:afterRevision,
            epoch:Number(studio.projectEpoch)
        }
        comparisonLoader.active = true
        Qt.callLater(forwardHistoryComparison)
    }
    function forwardHistoryComparison() {
        const request = pendingHistoryComparison
        if (!request) return
        if (blind || editor !== 'compare' || request.epoch !== Number(studio.projectEpoch)) {
            pendingHistoryComparison = null
            return
        }
        const panel = comparisonLoader.item as ComparePanel
        if (!panel) return
        pendingHistoryComparison = null
        if (typeof panel.compareHistory === 'function')
            panel.compareHistory(request.branch,request.beforeRevision,request.afterRevision)
    }

    contentWidth: Math.max(700,width); contentHeight: Math.max(176,height)
    clip: true; boundsBehavior: Flickable.StopAtBounds
    interactive: contentWidth > width || contentHeight > height
    ScrollBar.vertical: ScrollBar { width: 8 }
    ScrollBar.horizontal: ScrollBar { height: 8 }
    function selectRange(first,end) {
        if (blind || !Number.isSafeInteger(first) || !Number.isSafeInteger(end) || first < 0 || end <= first) return
        const rate = studio.project.sample_rate
        if (!rate || (reviewRange?.sampleRate === rate && first === reviewRange.startFrame && end === reviewRange.endFrame)) return
        reviewRange = {startFrame:first,endFrame:end,sampleRate:rate}
    }
    Connections {
        target: root.studio
        function onProjectAboutToBeReplaced() {
            root.studio?.access?.publishStudioSnapshot({})
            root.reviewRange = null
            root.pendingHistoryComparison = null
        }
        function onProjectEpochChanged() {
            root.studio?.access?.publishStudioSnapshot({})
            root.reviewRange = null
            root.pendingHistoryComparison = null
            root.publishStudioSnapshot()
        }
        function onProjectChanged() { root.publishStudioSnapshot() }
        function onRevisionChanged() { root.publishStudioSnapshot() }
        function onSelectionChanged() { root.publishStudioSnapshot() }
        function onLoopChanged() { root.publishStudioSnapshot() }
        function onTransportChanged() { root.publishStudioSnapshot() }
        function onMetersChanged() { root.publishStudioSnapshot() }
    }
    Connections {
        target: root.studio?.review || null
        function onBlindChanged() { root.publishStudioSnapshot() }
        function onMonitorChanged() { root.publishStudioSnapshot() }
        function onTapChanged() { root.publishStudioSnapshot() }
        function onAnalysisChanged() { root.publishStudioSnapshot() }
    }
    Connections {
        target: analysisLoader.item || null
        function onLiveChanged() { root.publishStudioSnapshot() }
    }
    Component.onCompleted: publishStudioSnapshot()
    onEditorChanged: {
        contentX = 0; contentY = 0
        if (editor !== 'compare') pendingHistoryComparison = null
    }
    // Retain analysis and comparison after first use. A workspace change is not
    // a request to discard a pinned render, restart an audition, or reveal it.
    Loader {
        id: analysisLoader
        width: root.contentWidth; height: root.contentHeight
        visible: !root.blind && root.editor === 'analysis'
        active: false
        onVisibleChanged: if (visible) active = true
        Component.onCompleted: if (visible) active = true
        sourceComponent: AnalysisPanel {
            studio: root.studio; track: root.track; device: root.device; selectedClip: root.instance
            accent: root.accent; densityScale: root.densityScale
            reviewRange: root.reviewRange
            timeOrigin: root.timeOrigin; visibleStartQuarterNotes: root.startQN
            pixelsPerQuarter: root.pxPerQN; snapQuarterNotes: root.snap
            onRangeSelected: (first,end) => root.selectRange(first,end)
            onCompareRequested: root.compareRequested()
            onViewportRequested: (start,scale) => root.viewportRequested(start,scale)
            onEditReference: clipId => root.editReference(clipId)
        }
    }
    Loader {
        id: comparisonLoader
        width: root.contentWidth; height: root.contentHeight
        visible: root.blind || root.editor === 'compare'
        active: false
        onVisibleChanged: {
            if (visible) active = true
            if (root.studio?.review) root.studio.review.setMonitorVisible(visible)
        }
        Component.onCompleted: if (visible) { active = true; root.studio.review.setMonitorVisible(true) }
        onLoaded: root.forwardHistoryComparison()
        sourceComponent: ComparePanel {
            studio: root.studio; selectedClip: root.instance; densityScale: root.densityScale
            reviewRange: root.reviewRange; mergePreview: root.blind ? null : root.staged
            onRangeSelected: (first,end) => root.selectRange(first,end)
            onInspectBranch: (branch,revision) => { if (!root.blind) root.inspectBranch(branch,revision) }
        }
    }
    Loader {
        id: accessLoader
        width: root.contentWidth; height: root.contentHeight
        visible: root.visible && !root.blind && root.editor === 'access'
        active: false
        onVisibleChanged: if (visible) active = true
        Component.onCompleted: if (visible) active = true
        sourceComponent: AccessPanel {
            studio: root.studio; densityScale: root.densityScale
            panelActive: root.visible && !root.blind && root.editor === 'access'
        }
    }
}
