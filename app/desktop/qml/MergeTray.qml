pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import "Style.js" as S

Rectangle {
    id: root
    required property var studio
    required property bool inspecting
    readonly property bool compact: inspecting && parent && parent.height < 520
    property var contributions: []
    property string branch: ''
    property string head: ''
    property string operation: ''
    property string error: ''
    readonly property bool busy: !!studio.stagedMergeBusy || !!operation
    readonly property bool pinned: !!head && branch === studio.branchName && head === studio.revisionId
    readonly property var stage: studio.stagedMerge || ({})
    readonly property var preview: pinned && stage.preview && stage.branch === branch && stage.base_revision === head
        && stage.project_epoch === studio.projectEpoch && !!stage.transaction_id
        ? {branch:branch,base_revision:head,transaction_id:stage.transaction_id} : null
    readonly property bool locked: !!preview || busy
    readonly property int count: contributions.length
    signal previewReady()
    signal committed()
    signal revise(var contribution)
    color: '#282731'; radius: 4
    visible: count > 0 || !!error
    height: visible ? layout.height + 12 : 0
    function clear() {
        contributions = []; branch = ''; head = ''; operation = ''; error = ''
    }
    function invalidate() {
        if (!count || (branch === studio.branchName && head === studio.revisionId)) return
        const finished = operation === 'commit'
        clear()
        if (!finished) error = '目标版本已变，已清除暂存选择。请重新比较。'
    }
    function find(name) { return contributions.find(s => s.source_branch === name) }
    function canAdd(name) { return !locked && (count < 2 || !!find(name)) }
    function remove(name) {
        if (locked) return
        contributions = contributions.filter(s => s.source_branch !== name)
        if (!count) clear()
        else error = ''
    }
    function stash(name,revision,base,expected,selections) {
        if (expected !== studio.revisionId || !canAdd(name) || (count && !pinned)) return false
        const kept = contributions.filter(s => s.source_branch !== name)
        const total = kept.reduce((n,s) => n + s.selections.length,selections.length)
        if (total > 512) { error = '组合最多支持 512 个字段，请减少所选改动。'; return false }
        if (!selections.some(s => s.decision === 'takeCandidate')) return false
        branch = studio.branchName; head = expected; error = ''
        contributions = kept.concat([{source_branch:name,source_revision:revision,base_revision:base,selections:selections}])
        return true
    }
    function prepare() {
        if (!count || !pinned || locked) return
        error = ''; operation = 'prepare'
        studio.previewStagedMerge(branch,head,contributions)
    }
    function publish() {
        if (!preview || busy || studio.review.blind) return
        error = ''; operation = 'commit'
        studio.commitStagedMerge(preview.transaction_id,head)
    }
    function discard() {
        if (busy) return
        if (!preview) { clear(); return }
        error = ''; operation = 'discard'
        studio.discardStagedMerge(preview.transaction_id)
    }
    function finish() {
        if (studio.stagedMergeBusy || !operation) return
        // Studio clears an older stage before announcing the busy request. Its
        // empty intermediate snapshot is not completion of this proposal.
        if (!studio.stagedMergeError && (operation === 'prepare' ? !stage.transaction_id : !!stage.transaction_id)) return
        const action = operation
        operation = ''
        if (studio.stagedMergeError) { error = studio.stagedMergeError; return }
        if (action === 'prepare') {
            if (preview) previewReady()
            else error = '未收到当前版本的合并提案，请重新比较。'
        } else if (!preview) {
            clear()
            if (action === 'commit') committed()
        }
    }
    Connections {
        target: root.studio
        function onStagedMergeChanged() {
            if (!root.operation && root.count && root.studio.stagedMergeError)
                root.error = root.studio.stagedMergeError
            Qt.callLater(root.finish)
        }
        function onRevisionChanged() { root.invalidate() }
        function onProjectAboutToBeReplaced() { root.clear() }
        function onProjectEpochChanged() { root.clear() }
    }
    Column {
        id: layout
        x: 7; y: 6; width: parent.width - 14; spacing: 4
        Ink {
            visible: root.count > 0; width: parent.width; height: 22; font.pixelSize: 12; color: S.lilac
            text: (root.preview ? '待提交' : '组合提案') + '   ·   ' + root.count + ' 个来源   →   ' + root.branch + '   ' + root.head.slice(0,9)
        }
        Repeater {
            model: root.compact ? [] : root.contributions
            delegate: Row {
                id: part
                required property var modelData
                required property int index
                width: layout.width; spacing: 3
                Pad {
                    width: parent.width - 31; height: 26; flat: true; alignLeft: true
                    objectName: 'collaboration.revise:' + part.index
                    hint: part.modelData.source_branch + '  ' + part.modelData.source_revision + (root.preview ? '   ·   查看对比' : '   ·   修改选择')
                    enabled: !root.busy
                    onClicked: { if (root.preview) root.previewReady(); else root.revise(part.modelData) }
                    Ink {
                        x: 5; height: parent.height; width: parent.width - 104; font.pixelSize: 12
                        text: part.modelData.source_branch
                    }
                    Ink {
                        anchors.right: parent.right; anchors.rightMargin: 5; height: parent.height
                        color: S.sub; font.pixelSize: 11
                        text: part.modelData.source_revision.slice(0,7) + '   ·   ' + part.modelData.selections.filter(s => s.decision === 'takeCandidate').length + ' 项'
                    }
                }
                Pad {
                    width: 28; height: 26; icon: 'close'; glyphSize: 14; flat: true; enabled: !root.locked
                    hint: '从组合中移除此来源'; objectName: 'collaboration.unstash:' + part.index
                    onClicked: root.remove(part.modelData.source_branch)
                }
            }
        }
        Ink {
            width: parent.width; height: 40; color: S.red; visible: !!text; font.pixelSize: 12; wrapMode: Text.Wrap
            text: root.error
            HoverHandler { id: errorHover }
            ToolTip.visible: errorHover.hovered; ToolTip.text: text
        }
        Row {
            visible: !root.compact
            width: parent.width; spacing: 5
            Pad {
                objectName: 'collaboration.discard'; width: 66; height: 28
                enabled: !root.busy; label: root.preview ? '丢弃' : '清空'; onClicked: root.discard()
            }
            Pad {
                objectName: root.preview ? 'collaboration.commit' : 'collaboration.preview'
                width: parent.width - 71; height: 28; checked: true; accent: S.lilac; solid: !!root.preview
                enabled: root.count > 0 && root.pinned && !root.busy && !root.inspecting && !root.studio.review.blind
                label: root.busy ? '正在处理…' : root.preview ? '提交合并提案' : '生成合并提案'
                hint: root.inspecting ? '暂存本次选择或先返回分支列表' : root.preview ? '将全部暂存选择作为一次编辑提交' : '校验依赖并打开试听对比，不改写工程'
                onClicked: { if (root.preview) root.publish(); else root.prepare() }
            }
        }
    }
}
