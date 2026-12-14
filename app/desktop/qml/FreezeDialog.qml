pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import "Style.js" as S

DockPopup {
    id: dialog
    required property var studio
    required property real densityScale
    signal submitted()

    objectName: 'freeze.dialog'
    parent: Overlay.overlay
    modal: true; focus: true
    closePolicy: Popup.CloseOnEscape
    padding: Math.round(18 * densityScale)
    width: Math.min(470, (parent?.width ?? 1024) / scale - 24)
    height: body.implicitHeight + topPadding + bottomPadding
    x: Math.round(((parent?.width ?? 0) - width * scale) / 2)
    y: Math.round(((parent?.height ?? 0) - height * scale) / 2)
    background: Rectangle { color: S.panel; border.color: S.hover; radius: 6 }

    // This popup belongs to the mixer, not to a delegate or the selection.
    // Never rebase an open confirmation on a new revision, even after undo.
    property var draft: null
    property bool invalidated: false
    readonly property bool restoring: !!draft?.binding
    readonly property var target: draft ? S.byId(studio.project.tracks, draft.id) : null
    readonly property bool matches: !!draft && !!target && draft.epoch === String(studio.projectEpoch) &&
        draft.projectId === studio.project.id && draft.branch === studio.branchName &&
        draft.head === studio.revisionId && draft.rate === studio.project.sample_rate &&
        draft.kind === target.kind && restoring === !!target.pre_fader_freeze
    onMatchesChanged: if (visible && !matches) invalidated = true
    readonly property string reason: {
        if (!draft) return ''
        if (invalidated || !matches) return '工程、轨道或版本已更改。请关闭后重新确认。'
        if (!draft.head || !draft.branch || !draft.projectId || !/^\d+$/.test(draft.epoch) ||
                !Number.isSafeInteger(draft.rate) || draft.rate <= 0 || studio.loading)
            return '工程尚未就绪，请稍后重试。'
        if (!studio.trackFreeze || typeof studio.trackFreezeAction !== 'function') return '当前工作站未提供轨道冻结。'
        if (studio.trackFreeze.busy) return '请先完成或取消当前冻结任务。'
        if (studio.review?.monitorActive || studio.review?.blind) return '请先退出试听。'
        if (studio.audioRecording?.active || studio.playing) return '请先停止播放和录音。'
        if (studio.audioBake?.busy) return '请先完成或取消音频拉伸。'
        if (!restoring && tailFrames < 0) return '尾音须为 0 至 30 秒，或 0 至 ' + (draft.rate * 30) + ' 的整数帧。'
        return ''
    }
    property int tailFrames: -1
    property bool syncing: false

    function present(track, index) {
        if (visible || studio.trackFreeze?.busy || !track?.id || !['instrument', 'audio'].includes(track.kind)) return
        draft = { id: track.id, title: S.pad(index + 1) + '  ' + track.name,
                  kind: track.kind, binding: track.pre_fader_freeze,
                  epoch: String(studio.projectEpoch), projectId: studio.project.id,
                  branch: studio.branchName, head: studio.revisionId, rate: studio.project.sample_rate }
        invalidated = false
        seconds.text = '2'
        updateTail(false)
        open()
    }
    function updateTail(byFrame) {
        if (syncing || !draft) return
        const raw = (byFrame ? frames.text : seconds.text).trim()
        const rate = draft.rate
        let next = -1
        if (byFrame && /^\d+$/.test(raw) && Number(raw) <= 30 * rate) {
            next = Number(raw)
        } else if (!byFrame && /^(?:\d+(?:\.\d{0,9})?|\.\d{1,9})$/.test(raw) && Number(raw) <= 30) {
            // Round the exact decimal fraction once at the project sample rate.
            const parts = raw.split('.')
            const fraction = parts[1] || ''
            next = Number(parts[0]) * rate + Math.round(Number(fraction) * rate / Math.pow(10, fraction.length))
        }
        tailFrames = Number.isSafeInteger(next) ? next : -1
        syncing = true
        if (byFrame) seconds.text = tailFrames < 0 ? '' : String(Number((tailFrames / rate).toFixed(9)))
        else frames.text = tailFrames < 0 ? '' : String(tailFrames)
        syncing = false
    }
    function submit() {
        if (!opened || !draft || reason || !matches || invalidated) return
        const options = { project_epoch: draft.epoch, branch: draft.branch,
                          expected_head: draft.head, track_id: draft.id }
        const action = restoring ? 'unfreeze' : 'freeze'
        if (!restoring) options.tail_frames = String(tailFrames)
        close()
        submitted()
        studio.trackFreezeAction(action, options)
    }
    onOpened: {
        if (restoring || reason) dismiss.forceActiveFocus(Qt.TabFocusReason)
        else { seconds.forceActiveFocus(Qt.TabFocusReason); seconds.selectAll() }
    }
    onClosed: draft = null

    component TailField: TextField {
        id: field
        selectByMouse: true
        color: S.ink; selectedTextColor: S.edge; selectionColor: S.mint
        font.family: S.mono; font.pixelSize: 13
        horizontalAlignment: TextInput.AlignRight
        verticalAlignment: TextInput.AlignVCenter
        leftPadding: 8; rightPadding: 8
        background: Rectangle {
            color: S.recess; radius: 3
            border.color: field.activeFocus ? S.mint : S.line
        }
        onAccepted: if (apply.enabled) apply.forceActiveFocus(Qt.TabFocusReason)
    }
    contentItem: Column {
        id: body
        spacing: Math.round(10 * dialog.densityScale)
        Row {
            width: parent.width; spacing: 12
            Ink {
                id: heading
                text: dialog.restoring ? '解冻轨道' : '冻结轨道'
                font.pixelSize: 16; font.weight: Font.DemiBold
            }
            Ink {
                objectName: 'freeze.draftTarget'
                height: heading.height; width: parent.width - heading.width - parent.spacing
                color: S.mint; text: dialog.draft?.title || ''
            }
        }
        Ink {
            width: parent.width; color: S.sub; font.pixelSize: 12
            text: dialog.draft ? '推子前   /   ' + dialog.draft.rate + ' Hz   /   ' +
                dialog.draft.branch + '   ·   ' + String(dialog.draft.head || '').slice(0, 10) : ''
        }
        Rectangle { width: parent.width; height: 1; color: S.line }
        Ink {
            width: parent.width; wrapMode: Text.Wrap; elide: Text.ElideNone
            text: dialog.restoring
                ? '恢复原片段、乐器和效果器的实时处理与编辑。保留当前混音设置，不回退工程版本。'
                : '将乐器和效果器的输出（含侧链影响）离线渲染为推子前音频。原片段与设备都会保留，编辑音源前需先解冻。'
        }
        Ink {
            width: parent.width; wrapMode: Text.Wrap; elide: Text.ElideNone; color: S.sub
            text: dialog.restoring ? '当前冻结尾音：' + dialog.draft?.binding?.tail_frames + ' 帧'
                                   : '冻结后仍可调节推子、声像、静音、独听和输出路由。'
        }
        Row {
            visible: !dialog.restoring
            width: parent.width; height: 32; spacing: 8
            Ink { text: '固定尾音'; height: parent.height; width: 68 }
            TailField {
                id: seconds
                objectName: 'freeze.tailSeconds'
                width: Math.floor((parent.width - 182) / 2); height: parent.height
                Accessible.name: '固定尾音秒数，0 至 30 秒'
                inputMethodHints: Qt.ImhFormattedNumbersOnly
                onTextChanged: dialog.updateTail(false)
            }
            Ink { text: '秒'; height: parent.height; color: S.sub }
            Ink { text: '≈'; height: parent.height; width: 24; horizontalAlignment: Text.AlignHCenter; color: S.dim }
            TailField {
                id: frames
                objectName: 'freeze.tailFrames'
                width: seconds.width; height: parent.height
                Accessible.name: '固定尾音工程帧数'
                inputMethodHints: Qt.ImhDigitsOnly
                onTextChanged: dialog.updateTail(true)
            }
            Ink { text: '帧'; height: parent.height; color: S.sub }
        }
        Ink {
            visible: !dialog.restoring
            width: parent.width; font.pixelSize: 12; color: S.sub
            wrapMode: Text.Wrap; elide: Text.ElideNone
            text: '编曲结束后保留 0 至 30 秒，按整帧取整。超出设定长度的余音将被截断。'
        }
        Ink {
            objectName: 'freeze.guard'
            visible: !!text; width: parent.width; color: S.red; font.pixelSize: 12
            wrapMode: Text.Wrap; elide: Text.ElideNone
            text: dialog.reason
        }
        Row {
            anchors.right: parent.right; spacing: 8
            Pad {
                id: dismiss
                objectName: 'freeze.dismiss'
                label: '取消'; width: 72; height: 30
                onClicked: dialog.close()
            }
            Pad {
                id: apply
                objectName: 'freeze.confirm'
                label: dialog.restoring ? '确认解冻' : '确认冻结'
                width: 98; height: 30; solid: true; checked: true; accent: S.mint
                enabled: !!dialog.draft && !dialog.reason
                onClicked: dialog.submit()
            }
        }
    }
}
