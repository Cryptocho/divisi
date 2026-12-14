pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import "Style.js" as S

Rectangle {
    id: root
    objectName: objectPrefix + (editable ? '.lookahead' : '.graph')
    property string objectPrefix: 'latency'
    required property var studio
    property var track: null
    property var device: null
    property real densityScale: 1
    property bool editable: false

    readonly property var graphStatus: studio?.liveGraphStatus || ({})
    readonly property string activeProjectId: String(graphStatus.active_project_id || '')
    readonly property string activeBranch: String(graphStatus.active_branch || '')
    readonly property string activeRevision: String(graphStatus.active_revision || '')
    readonly property real activeFrames: Number(graphStatus.delay_compensation_frames)
    readonly property real activeRate: Number(graphStatus.sample_rate)
    readonly property bool hasActiveGraph: !!activeProjectId && !!activeRevision &&
        Number.isInteger(activeFrames) && activeFrames >= 0 && Number.isFinite(activeRate) && activeRate > 0
    readonly property bool activeGraphCurrent: hasActiveGraph &&
        activeProjectId === String(studio?.project?.id || '') &&
        activeBranch === String(studio?.branchName || '') &&
        activeRevision === String(studio?.revisionId || '')
    readonly property bool hasRequestedGraph: !!String(graphStatus.requested_project_id || '') ||
        !!String(graphStatus.requested_branch || '') || !!String(graphStatus.requested_revision || '')
    readonly property bool requestedGraphDiffers: hasRequestedGraph &&
        ((!!String(graphStatus.requested_project_id || '') && String(graphStatus.requested_project_id) !== activeProjectId) ||
         (!!String(graphStatus.requested_branch || '') && String(graphStatus.requested_branch) !== activeBranch) ||
         (!!String(graphStatus.requested_revision || '') && String(graphStatus.requested_revision) !== activeRevision))
    readonly property bool graphPending: !!graphStatus.compiling || requestedGraphDiffers
    readonly property bool hasFrozenSource: (studio?.project?.tracks || []).some(item => !!item.pre_fader_freeze)
    readonly property bool renderingOriginalSources: graphStatus.rendering_original_sources === true
    readonly property string activeCompensationText: hasActiveGraph
        ? activeFrames + ' 帧 · ' + (activeFrames * 1000 / activeRate).toFixed(3) +
            ' ms @ ' + activeRate + ' Hz · 图 ' + activeRevision.slice(0, 8)
        : '尚无可确认的活动图'
    readonly property string pendingText: graphStatus.compiling
        ? (hasActiveGraph ? '图正在加载 / 编译；上方仍为当前活动图' : '首个活动图正在加载 / 编译')
        : requestedGraphDiffers ? (hasActiveGraph
            ? '新图等待切换；上方仍为当前活动图'
            : '新图已请求；等待首个活动图切换') : ''
    readonly property string frozenRenderText: !hasFrozenSource ? ''
        : !hasActiveGraph ? '冻结来源渲染方式等待活动图确认'
        : !activeGraphCurrent ? '原始来源状态尚未与当前工程版本对齐'
        : renderingOriginalSources ? '当前活动图使用原始冻结来源（循环 / 速率兼容回退）'
        : '当前活动图使用冻结渲染音频'
    readonly property real projectLookahead: {
        const value = device?.parameters?.lookahead_frames
        return value === undefined || value === null || !Number.isFinite(Number(value)) ? 0 : Number(value)
    }
    property string draftText: '0'
    property string draftTrackId: ''
    property string draftDeviceId: ''
    property string draftProjectId: ''
    property string draftBranch: ''
    property string draftRevision: ''
    property double draftEpoch: 0
    readonly property bool draftValueValid: /^\d+$/.test(draftText) && Number.isInteger(Number(draftText)) &&
        Number(draftText) >= 0 && Number(draftText) <= 2048
    readonly property bool draftContextCurrent: !!studio && draftProjectId !== '' &&
        draftTrackId !== '' && draftDeviceId !== '' &&
        draftTrackId === String(track?.id || '') && draftDeviceId === String(device?.id || '') &&
        draftProjectId === String(studio.project?.id || '') && draftBranch === String(studio.branchName || '') &&
        draftRevision === String(studio.revisionId || '') && draftEpoch === Number(studio.projectEpoch || 0) &&
        String(studio.selectedTrackId || '') === draftTrackId
    readonly property bool canEditDraft: editable && draftContextCurrent &&
        device?.kind === 'limiter' && !track?.pre_fader_freeze && !targetMissing
    readonly property bool canApply: canEditDraft && draftValueValid &&
        Number(draftText) !== projectLookahead
    readonly property bool targetMissing: {
        const currentTrack = (studio?.project?.tracks || []).find(item => item.id === draftTrackId)
        const currentDevice = (studio?.project?.devices || []).find(item => item.id === draftDeviceId)
        return !currentTrack || !currentDevice || currentDevice.kind !== 'limiter' ||
            !(currentTrack.device_ids || []).includes(draftDeviceId) || !!currentTrack.pre_fader_freeze
    }

    implicitHeight: Math.round((editable ? 90 : 42) +
        (pendingText ? 15 : 0) + (frozenRenderText ? 15 : 0)) * densityScale
    height: implicitHeight
    radius: 5
    color: S.panel
    border.width: 1
    border.color: S.line

    function resetDraft() {
        const owner = studio
        const projectId = String(owner?.project?.id || '')
        draftText = String(projectLookahead)
        draftTrackId = projectId ? String(track?.id || '') : ''
        draftDeviceId = projectId ? String(device?.id || '') : ''
        draftProjectId = projectId
        draftBranch = String(owner?.branchName || '')
        draftRevision = String(owner?.revisionId || '')
        draftEpoch = Number(owner?.projectEpoch || 0)
    }
    function applyLookahead() {
        if (!canApply) return
        studio.dispatchOperation('parameter.set', {
            target: draftDeviceId + '/lookahead_frames',
            value: Number(draftText),
            unit: 'frames'
        })
    }
    onStudioChanged: resetDraft()
    onTrackChanged: resetDraft()
    onDeviceChanged: resetDraft()
    onEditableChanged: resetDraft()
    Component.onCompleted: resetDraft()
    Connections {
        target: root.studio
        function onProjectChanged() { root.resetDraft() }
        function onProjectEpochChanged() { root.resetDraft() }
        function onSelectionChanged() { root.resetDraft() }
        function onRevisionChanged() { root.resetDraft() }
    }

    Column {
        anchors.fill: parent
        anchors.margins: Math.round(7 * root.densityScale)
        spacing: Math.round(2 * root.densityScale)
        Row {
            width: parent.width
            height: Math.round(16 * root.densityScale)
            spacing: Math.round(5 * root.densityScale)
            Ink {
                text: '图补偿 · 非硬件'
                color: S.ink
                font.pixelSize: 11
                font.weight: Font.DemiBold
                width: Math.round(94 * root.densityScale)
                height: parent.height
                verticalAlignment: Text.AlignVCenter
            }
            Ink {
                objectName: root.objectPrefix + '.active'
                width: parent.width - x
                height: parent.height
                text: root.activeCompensationText
                color: root.hasActiveGraph ? S.mint : S.sub
                font.pixelSize: 11
                numeric: true
                elide: Text.ElideRight
                ToolTip.visible: activeHover.hovered && truncated
                ToolTip.text: root.hasActiveGraph
                    ? '活动图补偿 · ' + root.activeBranch + ' · ' + root.activeRevision +
                        ' · 非硬件或往返延迟'
                    : root.activeCompensationText
                HoverHandler { id: activeHover }
            }
        }
        Ink {
            objectName: root.objectPrefix + '.pending'
            visible: !!root.pendingText
            width: parent.width
            height: visible ? Math.round(15 * root.densityScale) : 0
            text: root.pendingText
            color: S.amber
            font.pixelSize: 10
            elide: Text.ElideRight
        }
        Ink {
            objectName: root.objectPrefix + '.frozenRendering'
            visible: !!root.frozenRenderText
            width: parent.width
            height: visible ? Math.round(15 * root.densityScale) : 0
            text: root.frozenRenderText
            color: root.activeGraphCurrent ? S.mint : S.sub
            font.pixelSize: 10
            elide: Text.ElideRight
            ToolTip.visible: frozenHover.hovered && truncated
            ToolTip.text: root.frozenRenderText
            HoverHandler { id: frozenHover }
        }
        Rectangle {
            visible: root.editable
            width: parent.width
            height: 1
            color: S.line
        }
        Row {
            visible: root.editable
            width: parent.width
            height: Math.round(31 * root.densityScale)
            spacing: Math.round(6 * root.densityScale)
            Ink {
                text: 'Limiter 前瞻'
                color: S.sub
                font.pixelSize: 11
                width: Math.min(82, parent.width * 0.28)
                height: parent.height
                verticalAlignment: Text.AlignVCenter
            }
            TextField {
                id: lookaheadInput
                objectName: root.objectPrefix + '.lookahead.input'
                width: Math.min(96, parent.width * 0.32)
                height: parent.height
                Accessible.name: 'Limiter lookahead_frames，0 至 2048 整数帧'
                text: root.draftText
                readOnly: !!root.track?.pre_fader_freeze
                enabled: root.canEditDraft
                validator: IntValidator { bottom: 0; top: 2048 }
                inputMethodHints: Qt.ImhDigitsOnly
                selectByMouse: true
                color: S.ink
                selectedTextColor: S.edge
                selectionColor: S.mint
                font.family: S.mono
                font.pixelSize: 12
                horizontalAlignment: TextInput.AlignRight
                verticalAlignment: TextInput.AlignVCenter
                leftPadding: 7
                rightPadding: 7
                background: Rectangle {
                    color: S.recess
                    radius: 3
                    border.color: lookaheadInput.activeFocus ? S.mint : S.line
                }
                onTextEdited: root.draftText = text
                onAccepted: if (lookaheadApply.enabled) lookaheadApply.forceActiveFocus(Qt.TabFocusReason)
            }
            Ink {
                text: '帧'
                color: S.sub
                font.pixelSize: 11
                height: parent.height
                verticalAlignment: Text.AlignVCenter
            }
            Pad {
                id: lookaheadApply
                objectName: root.objectPrefix + '.lookahead.apply'
                width: Math.max(58, parent.width - x - 2)
                height: parent.height
                label: '提交参数'
                pixels: 10
                solid: true
                enabled: root.canApply
                hint: '提交普通 parameter.set 工程修改；仅活动图切换后才影响实时处理'
                onClicked: root.applyLookahead()
            }
        }
    }
}
