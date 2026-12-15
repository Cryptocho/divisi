pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import "Style.js" as S

Item {
    id: root
    required property var studio
    required property var tracks
    required property var trackColors
    signal route(string trackId)
    property real densityScale: 1
    readonly property int minimumStrip: Math.max(106, Math.round(114 * densityScale))
    readonly property int page: Math.max(1, Math.min(tracks.length, Math.floor(view.width / (minimumStrip + 1))))
    readonly property int stripWidth: S.clamp(Math.floor(view.width / page) - 1, minimumStrip, 181)
    readonly property var operation: studio.trackFreeze || ({})
    readonly property bool busy: operation.busy === true
    readonly property bool otherOutput: !!studio.review?.audibleRevisionId &&
        (studio.review.audibleRevisionId !== studio.revisionId || studio.review.audibleBranchName !== studio.branchName)
    property bool dismissed: false
    onOperationChanged: dismissed = false
    function revealSelection() {
        if (!visible) return
        const index = tracks.findIndex(t => t.id === studio.selectedTrackId)
        if (index < 0) return
        const left = index * (stripWidth + 1)
        if (left < view.contentX) view.contentX = left
        else if (left + stripWidth > view.contentX + view.width) view.contentX = left + stripWidth - view.width
    }
    onVisibleChanged: {
        if (visible) Qt.callLater(revealSelection)
        else confirmation.close()
    }
    Connections { target: root.studio; function onSelectionChanged() { root.revealSelection() } }
    FreezeDialog {
        id: confirmation
        studio: root.studio; densityScale: root.densityScale
        onSubmitted: root.dismissed = false
    }

    // Reserve a real column for the current job, independent of strip scroll,
    // selection and delegate lifetime. Never put job controls over the faders.
    Rectangle {
        id: job
        visible: root.busy || (!root.dismissed && (!!root.operation.error ||
            (!!root.operation.track_id && !!root.operation.status)))
        width: Math.min(Math.round(210 * root.densityScale), root.width * 0.4)
        anchors.right: parent.right; height: parent.height
        color: S.panel; clip: true
        readonly property int index: root.tracks.findIndex(t => t.id === root.operation.track_id)
        readonly property string target: index < 0 ? String(root.operation.track_id || '')
            : S.pad(index + 1) + '  ' + root.tracks[index].name
        readonly property bool measured: Number.isFinite(root.operation.progress) && root.operation.progress >= 0
        readonly property real fraction: measured ? S.clamp(root.operation.progress, 0, 1) : 0
        Ink {
            objectName: 'freeze.target'
            readonly property string trackId: root.operation.track_id || ''
            x: 10; y: 5; width: parent.width - 20; height: 21
            text: (root.busy ? '轨道冻结' : '上次操作') + '   ' + job.target
            font.pixelSize: 12; color: S.ink
        }
        ProgressBar {
            objectName: 'freeze.progress'
            visible: root.busy; x: 10; y: 31; width: parent.width - 20; height: 5
            indeterminate: !job.measured; value: job.fraction
            palette.highlight: S.mint
        }
        Flickable {
            id: jobMessage
            x: 10; y: root.busy ? 43 : 29
            width: parent.width - 20; height: Math.max(0, jobActions.y - y - 5)
            clip: true; boundsBehavior: Flickable.StopAtBounds
            contentWidth: width; contentHeight: message.implicitHeight
            ScrollBar.vertical: ScrollBar {}
            Ink {
                id: message
                objectName: 'freeze.status'
                width: parent.width - 9; font.pixelSize: 12
                text: root.operation.error || root.operation.status || ''
                color: root.operation.error ? S.red : S.sub
                wrapMode: Text.Wrap; elide: Text.ElideNone
                onTextChanged: jobMessage.contentY = 0
            }
        }
        Item {
            id: jobActions
            x: 10; y: Math.min(parent.height - 34, 174); width: parent.width - 20; height: 26
            Ink {
                visible: root.busy && job.measured
                height: parent.height; numeric: true; color: S.mint
                text: Math.floor(job.fraction * 100) + '%'
            }
            Pad {
                objectName: 'freeze.cancel'
                anchors.right: parent.right; height: parent.height
                visible: root.busy; enabled: root.operation.cancellable === true
                label: '取消任务'; pixels: 12
                onClicked: if (visible && enabled) root.studio.trackFreezeAction('cancel', {})
            }
            Pad {
                anchors.right: parent.right; height: parent.height
                visible: !root.busy; label: '收起'; pixels: 12
                onClicked: root.dismissed = true
            }
        }
    }
    Flickable {
        id: view
        width: root.width - (job.visible ? job.width + 1 : 0); height: root.height
        onWidthChanged: if (visible) Qt.callLater(root.revealSelection)
        contentWidth: channels.width; contentHeight: height
        clip: true; boundsBehavior: Flickable.StopAtBounds
        ScrollBar.horizontal: ScrollBar { height: 8; policy: view.contentWidth > view.width ? ScrollBar.AlwaysOn : ScrollBar.AlwaysOff }
        WheelHandler {
            enabled: view.contentWidth > view.width
            onWheel: event => {
                const delta = event.pixelDelta.x || event.pixelDelta.y || (event.angleDelta.x || event.angleDelta.y) * (root.stripWidth + 1) / 120
                view.contentX = S.clamp(view.contentX - delta, 0, view.contentWidth - view.width)
                event.accepted = true
            }
        }
    }
    Row {
        id: channels
        parent: view.contentItem
        height: root.height; spacing: 1
        Repeater {
            model: root.visible ? root.tracks : []
            delegate: Rectangle {
                id: channel
                required property int index
                required property var modelData
                objectName: 'mixer.strip:' + modelData.id
                readonly property bool eligible: modelData.kind === 'instrument' || modelData.kind === 'audio'
                readonly property bool frozen: !!modelData.pre_fader_freeze
                readonly property bool compact: height < 184
                readonly property color accent: root.trackColors[index] || S.sub
                readonly property bool current: root.studio.selectedTrackId === modelData.id
                readonly property var output: S.byId(root.tracks,modelData.output_id) || S.byId(root.studio.project.outputs,modelData.output_id)
                readonly property var peaks: root.studio.trackPeaks[modelData.id]
                function set(fields) { root.studio.dispatchOperation('track.update', {track_id:modelData.id, fields:fields}) }
                width: root.stripWidth
                height: channels.height
                color: current ? Qt.tint(S.panel, Qt.alpha(accent,0.1)) : S.panel
                Rectangle { width: parent.width; height: 3; color: channel.accent }
                Ink {
                    id: title
                    objectName: 'mixer.track:' + channel.modelData.id
                    x: 6; width: parent.width - 12 - (badge.visible ? badge.width + 3 : 0)
                    y: 4; height: channel.compact ? 20 : 25
                    text: S.pad(channel.index + 1) + '  ' + S.title(channel.modelData.name)
                    font.pixelSize: 12; color: channel.accent
                    TapHandler { onTapped: root.studio.selectTrack(channel.modelData.id) }
                    HoverHandler { id: titleHover }
                    ToolTip.visible: titleHover.hovered && truncated
                    ToolTip.delay: 500
                    ToolTip.text: channel.modelData.name
                }
                Ink {
                    id: badge
                    objectName: 'mixer.frozen:' + channel.modelData.id
                    visible: channel.frozen
                    anchors.right: parent.right; anchors.rightMargin: 6
                    y: title.y; height: title.height
                    text: '已冻结'; color: S.mint; font.pixelSize: 11
                    HoverHandler { id: badgeHover }
                    ToolTip.visible: badgeHover.hovered
                    ToolTip.text: root.otherOutput ? '已提交版本已冻结，当前主输出来自其他版本。' : '已提交版本已冻结，编辑音源前请先解冻。'
                }
                Pad {
                    id: routing
                    objectName: 'mixer.route:' + channel.modelData.id
                    x: 4; width: (freezeAction.visible ? freezeAction.x - 3 : parent.width - 4) - x
                    y: title.y + title.height + 1; height: 20
                    flat: true; alignLeft: true; icon: 'route'; glyphSize: 13
                    hint: '路由与发送    ' + destination.text; enabled: channel.modelData.kind !== 'reference'
                    Ink {
                        id: destination
                        x: 25; width: parent.width - x - 2; height: parent.height
                        text: S.title(channel.output?.name) || (channel.modelData.kind === 'reference' ? '参考监听' : 'Master')
                        font.pixelSize: 11; color: routing.foreground
                    }
                    onClicked: root.route(channel.modelData.id)
                }
                Pad {
                    id: freezeAction
                    objectName: 'mixer.freeze:' + channel.modelData.id
                    visible: channel.eligible; enabled: visible && !root.busy
                    anchors.right: parent.right; anchors.rightMargin: 5
                    width: 39; y: routing.y; height: routing.height
                    checked: channel.frozen; accent: S.mint
                    label: checked ? '解冻' : '冻结'; pixels: 11
                    hint: checked ? '解冻轨道，恢复音源编辑' : '冻结轨道 · 将乐器和效果渲染为推子前音频'
                    onClicked: if (enabled) confirmation.present(channel.modelData, channel.index)
                }
                Row {
                    id: controls
                    y: routing.y + routing.height + (channel.compact ? 3 : 5)
                    spacing: 4; anchors.horizontalCenter: parent.horizontalCenter
                    Pad {
                        objectName: 'mixer.mute:' + channel.modelData.id
                        width: 23; height: 22; label: 'M'; pixels: 11; solid: true; accent: S.red
                        checked: channel.modelData.muted; hint: '静音'; onClicked: channel.set({muted:!checked})
                    }
                    Pad {
                        objectName: 'mixer.solo:' + channel.modelData.id
                        width: 23; height: 22; label: 'S'; pixels: 11; solid: true
                        checked: channel.modelData.solo; hint: '独听'; onClicked: channel.set({solo:!checked})
                    }
                    Entry {
                        objectName: 'mixer.pan:' + channel.modelData.id
                        width: 42; height: 22; pixels: 11; numeric: true; singleClick: true; base: S.recess
                        value: String(Math.round(channel.modelData.pan * 100))
                        display: Number(value) === 0 ? 'C' : (Number(value) < 0 ? 'L' : 'R') + Math.abs(Number(value))
                        hint: '声像  −100 至 100'; onCommit: text => channel.set({pan:S.clamp(Number(text) / 100,-1,1)})
                    }
                }
                Item {
                    id: slider
                    objectName: 'mixer.faderSlider:' + channel.modelData.id
                    width: Math.min(118, channel.width - 10)
                    y: controls.y + controls.height + (channel.compact ? 5 : 9)
                    anchors.horizontalCenter: parent.horizontalCenter
                    height: Math.max(18, parent.height - y - (channel.compact ? 37 : 42))
                    property real preview: 0
                    property bool dragging: false
                    readonly property real value: dragging ? preview : channel.modelData.fader_db
                    function at(db) { return Math.round((12 - S.clamp(db,-60,12)) / 72 * (height - 12)) }
                    function editTo(db) {
                        if (dragging) return
                        const next = S.clamp(Math.round(db * 10) / 10, -60, 12)
                        if (next === channel.modelData.fader_db) return
                        root.studio.beginEditGesture("track.fader", {
                            track_id: channel.modelData.id,
                            expected_head: String(root.studio.revisionId || ''),
                            branch: String(root.studio.branchName || '')
                        }, {fader_db: channel.modelData.fader_db})
                        root.studio.updateEditGesture({fader_db: next})
                        root.studio.endEditGesture()
                    }
                    onVisibleChanged: {
                        if (!visible && dragging) {
                            root.studio.cancelEditGesture()
                            dragging = false
                        }
                    }
                    Component.onDestruction: if (dragging) root.studio.cancelEditGesture()
                    activeFocusOnTab: true
                    Keys.onEscapePressed: {
                        if (dragging) root.studio.cancelEditGesture()
                        dragging = false
                    }
                    Keys.onUpPressed: slider.editTo(value + 0.5)
                    Keys.onDownPressed: slider.editTo(value - 0.5)
                    Rectangle { x: 22; width: 5; height: parent.height; color: S.edge; radius: 3 }
                    Repeater {
                        model: slider.height >= 166 ? [12,6,0,-6,-12,-24,-36,-48,-60]
                             : slider.height >= 90 ? [12,0,-24,-60] : slider.height >= 48 ? [0,-24,-60] : [0]
                        delegate: Item {
                            required property int modelData
                            x: 39; width: 32; height: 12; y: slider.at(modelData)
                            Rectangle { width: 5; height: 1; y: 6; color: parent.modelData === 0 ? S.ink : S.dim }
                            Ink { x: 7; text: String(parent.modelData); numeric: true; height: parent.height; font.pixelSize: 10; color: S.dim }
                        }
                    }
                    Rectangle {
                        x: 10; width: 29; height: 15; radius: 3; y: slider.at(slider.value) - 1
                        color: slider.activeFocus ? channel.accent : '#a6acb5'; border.color: S.edge
                        Rectangle { y: 7; width: parent.width; height: 1; color: S.edge }
                    }
                    MouseArea {
                        width: 46; height: parent.height; preventStealing: true; cursorShape: Qt.SizeVerCursor
                        property real startY
                        onPressed: event => {
                            slider.forceActiveFocus(); startY = event.y
                            slider.preview = slider.value; slider.dragging = true
                            root.studio.beginEditGesture("track.fader", {
                                track_id: channel.modelData.id,
                                expected_head: String(root.studio.revisionId || ''),
                                branch: String(root.studio.branchName || '')
                            }, {fader_db: slider.preview})
                        }
                        onPositionChanged: event => {
                            if (slider.dragging) {
                                slider.preview = S.clamp(Math.round(10 * (channel.modelData.fader_db + (startY-event.y) * 72 / Math.max(slider.height,120))) / 10,-60,12)
                                root.studio.updateEditGesture({fader_db: slider.preview})
                            }
                        }
                        onReleased: {
                            if (slider.dragging && slider.preview !== channel.modelData.fader_db) {
                                root.studio.updateEditGesture({fader_db: slider.preview})
                                root.studio.endEditGesture()
                            } else if (slider.dragging) {
                                root.studio.cancelEditGesture()
                            }
                            slider.dragging = false
                        }
                        onCanceled: {
                            if (slider.dragging) root.studio.cancelEditGesture()
                            slider.dragging = false
                        }
                    }
                    PeakMeter { width: 19; x: parent.width - 24; y: 6; height: parent.height - 12; ceiling: 12; peaks: channel.peaks }
                }
                Entry {
                    objectName: 'mixer.fader:' + channel.modelData.id
                    y: parent.height - 32; width: parent.width - 16; x: 8; height: 21
                    singleClick: true; numeric: true; pixels: 12; base: S.recess
                    value: slider.value.toFixed(1); display: value + ' dB'
                    hint: '输入推子增益'; onCommit: text => channel.set({fader_db:Number(text)})
                }
            }
        }
    }
}
