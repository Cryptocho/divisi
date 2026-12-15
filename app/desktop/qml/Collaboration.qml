pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import "Style.js" as S
import "ChangeLabels.js" as Labels

Rectangle {
    id: root
    objectName: 'collaboration.drawer'
    required property var studio
    signal dismiss()
    signal openAccess()
    signal showProposal()
    signal followRequested(var presenter)
    signal compareHistoryRequested(string branch, string beforeRevision, string afterRevision)
    required property string followingId
    readonly property var preview: tray.preview
    readonly property var presenters: studio.access.presenters || []
    readonly property var labels: Labels.create(studio.project,studio.deviceCatalog,changes,historySnapshots)
    function eligible(p) {
        return !!p?.id && p.epoch === studio.projectEpoch && p.branch === studio.branchName
            && p.revision === studio.revisionId && Number.isFinite(p.startQN) && Number.isFinite(p.endQN)
            && p.startQN >= 0 && p.endQN > p.startQN && Number.isFinite(p.sequence)
    }
    color: '#202329'; clip: true
    property var branches: []
    property string source: ''
    property string sourceHead: ''
    property string targetHead: ''
    property string ancestor: ''
    property var changes: []
    property var currentChanges: ({})
    property var selection: []
    property var kept: []
    property string targetBranch: ''
    property string pending: ''
    property string error: ''
    property string original: ''
    property bool historical: false
    property var historyRecord: null
    property bool historyDetailsExpanded: false
    property var targetHistory: []
    property var historySnapshots: []
    property var historySnapshotSelectors: []
    property int historySnapshotStage: -1
    readonly property string historySnapshotStatus: {
        if (!historical) return 'idle'
        if (historySnapshotStage >= 0) return 'loading'
        if (historySnapshots.length !== 2 || !Array.isArray(historySnapshots[0]) ||
            !Array.isArray(historySnapshots[1])) return 'unavailable'
        return 'ready:' + historySnapshots[0].length + ':' + historySnapshots[1].length
    }
    property var reverseRecord: null
    property string reverseBranch: ''
    property string reverseHead: ''
    property var reverseEpoch: 0
    property string reverseProjectPath: ''
    property var inspectionEpoch: 0
    property string inspectionPath: ''
    readonly property bool stale: !!source && (targetHead !== studio.revisionId || targetBranch !== studio.branchName
        || inspectionEpoch !== studio.projectEpoch || inspectionPath !== studio.projectPath)
    readonly property bool comparing: !!source
    function request(method, params) {
        pending = method
        error = ''
        studio.serviceRequest(method, params)
    }
    function refresh() {
        clearInspection()
        if (!visible || !studio.revisionId) return
        request('branches', {})
    }
    function compare(branch) {
        if (studio.review.blind || !branch?.name || !branch.head_revision) return
        historical = false
        historyRecord = null; historyDetailsExpanded = false
        inspectionEpoch = studio.projectEpoch; inspectionPath = studio.projectPath
        targetBranch = studio.branchName
        source = branch.name
        targetHistory = studio.history.map(r => r.revision)
        sourceHead = branch.head_revision
        targetHead = studio.revisionId
        const saved = tray.find(source)
        const prior = saved?.source_revision === sourceHead ? saved.selections : []
        selection = prior.filter(s => s.decision === 'takeCandidate').map(s => stable(s.selector))
        kept = prior.filter(s => s.decision === 'keepCurrent').map(s => stable(s.selector))
        changes = []; currentChanges = ({})
        historySnapshots = []; historySnapshotSelectors = []; historySnapshotStage = -1
        request('history', {branch:source, limit:1000})
    }
    function inspectRevision(record) {
        if (!record?.revision || !record.parents?.length) return
        historical = true
        historyRecord = record
        historyDetailsExpanded = false
        targetBranch = studio.branchName
        inspectionEpoch = studio.projectEpoch
        inspectionPath = studio.projectPath
        changes = []; selection = []; kept = []; currentChanges = ({})
        historySnapshots = [null,null]; historySnapshotSelectors = []; historySnapshotStage = -1
        source = studio.branchName
        targetHead = studio.revisionId
        sourceHead = record.revision
        ancestor = record.parents[0]
        showDiff(sourceHead,0)
    }
    function clearInspection() {
        source = ''; changes = []; selection = []; kept = []; currentChanges = ({})
        historical = false; historyRecord = null; historyDetailsExpanded = false; targetHistory = []
        historySnapshots = []; historySnapshotSelectors = []; historySnapshotStage = -1
        reverseRecord = null; reverseBranch = ''; reverseHead = ''
        reverseConfirmation.close()
    }
    function loadHistoryContext() {
        if (!historical || historySnapshotStage >= 0) return
        historySnapshotSelectors = labels.historySelectors()
        if (!historySnapshotSelectors.length) return
        historySnapshots = [null,null]
        historySnapshotStage = 0
        request('inspect', {branch:studio.branchName,revision:ancestor,object:'selection',
                            selectors:historySnapshotSelectors,limit:1000})
    }
    function showHistoryComparison() {
        const record = historyRecord
        if (!historical || !record?.parents?.length || stale || pending) return
        compareHistoryRequested(studio.branchName,record.parents[0],record.revision)
    }
    function confirmReverse() {
        if (!reverseRecord || pending) return
        if (reverseEpoch !== studio.projectEpoch || reverseProjectPath !== studio.projectPath
                || reverseBranch !== studio.branchName || reverseHead !== studio.revisionId) {
            error = '工程、分支或当前版本已变化；请刷新历史后重新确认。'
            return
        }
        request('rewind', {
            target_branch:reverseBranch, expected_head:reverseHead,
            reverse_revision:reverseRecord.revision,
            label:'撤回：' + (reverseRecord.label || '历史操作')
        })
    }
    function askReverse(record) {
        if (!record?.revision || !record.parents?.length || pending) return
        reverseRecord = record
        reverseBranch = studio.branchName
        reverseHead = studio.revisionId
        reverseEpoch = studio.projectEpoch
        reverseProjectPath = studio.projectPath
        error = ''
        reverseConfirmation.open()
    }
    function showDiff(revision, offset) {
        request('diff', {branch:revision === sourceHead ? source : studio.branchName,
                         base_revision:ancestor, candidate_revision:revision, offset:offset, limit:100})
    }
    // QJsonObject and ListView delegates can enumerate the same selector in different orders.
    function stable(value) {
        if (value === null || typeof value !== 'object') return JSON.stringify(value)
        if (Array.isArray(value)) return '[' + value.map(v => stable(v)).join(',') + ']'
        return '{' + Object.keys(value).sort().map(k => JSON.stringify(k) + ':' + stable(value[k])).join(',') + '}'
    }
    function conflict(change) {
        const local = currentChanges[stable(change.selector)]
        return !!local && stable(local.after) !== stable(change.after)
    }
    readonly property int undecided: changes.filter(c => conflict(c)
        && !selection.includes(stable(c.selector)) && !kept.includes(stable(c.selector))).length
    function stash() {
        if (stale || pending || historical || undecided) return
        const decisions = []
        for (const c of changes) {
            const key = stable(c.selector)
            if (selection.includes(key)) decisions.push({selector:c.selector,decision:'takeCandidate'})
            else if (kept.includes(key)) decisions.push({selector:c.selector,decision:'keepCurrent'})
        }
        if (tray.stash(source,sourceHead,ancestor,targetHead,decisions)) refresh()
    }
    function merge() {
        const choices = changes.map(c => ({selector:c.selector,
            decision:selection.includes(stable(c.selector)) ? 'takeCandidate' : 'keepCurrent'}))
        if (!choices.some(c => c.decision === 'takeCandidate')) return
        request('merge', {source_branch:source, source_revision:sourceHead, target_branch:studio.branchName,
                          expected_head:targetHead, base_revision:ancestor, selections:choices})
    }
    function create(revision) {
        original = revision
        branchName.text = ''
        createPopup.open(); branchName.forceActiveFocus()
    }
    onVisibleChanged: {
        if (visible) refresh()
        else { createPopup.close(); followMenu.close(); reverseConfirmation.close() }
    }
    Connections {
        target: root.studio
        function onProjectPathChanged() { root.refresh() }
        function onProjectEpochChanged() { root.refresh() }
        function onRevisionChanged() {
            if (root.historical && root.pending !== 'rewind') root.refresh()
            else if (!root.comparing && !root.pending) root.refresh()
        }
        function onHistoryChanged() {
            if (!root.comparing && root.studio.branches) root.branches = root.studio.branches
        }
        function onServiceError(method, error) {
            if (root.pending !== method) return
            root.pending = ''
            if (method === 'inspect') {
                const failed = root.historySnapshots.slice()
                if (root.historySnapshotStage === 0) failed[0] = null
                failed[root.historySnapshotStage] = null
                if (root.historySnapshotStage === 0) failed[1] = null
                root.historySnapshotStage = -1
                root.historySnapshots = failed
                return
            }
            root.error = error
        }
        function onServiceResult(method, result) {
            if (root.pending !== method) return
            root.pending = ''
            if (method === 'branches') {
                root.branches = result.branches || []
            } else if (method === 'history') {
                const ids = new Set(root.targetHistory)
                const history = result.revisions || []
                const sourceAt = history.findIndex(r => r.revision === root.sourceHead)
                if (sourceAt < 0) { root.error = '未找到固定的候选版本，请重新选择。'; return }
                const common = history.slice(sourceAt).find(r => ids.has(r.revision))
                if (!common) { root.error = '当前历史页没有共同祖先，未合并'; return }
                root.ancestor = common.revision
                root.showDiff(root.targetHead,0)
            } else if (method === 'inspect') {
                if (!root.historical || root.historySnapshotStage < 0) return
                const rows = Array.isArray(result.data) ? result.data : []
                const snapshots = root.historySnapshots.slice()
                snapshots[root.historySnapshotStage] = rows
                root.historySnapshots = snapshots
                if (root.historySnapshotStage === 0) {
                    root.historySnapshotStage = 1
                    root.request('inspect', {branch:root.studio.branchName,revision:root.sourceHead,
                        object:'selection',selectors:root.historySnapshotSelectors,limit:1000})
                } else root.historySnapshotStage = -1
            } else if (method === 'diff') {
                if (result.base_revision !== root.ancestor) return
                const current = result.candidate_revision === root.targetHead && root.targetHead !== root.sourceHead
                const incoming = result.changes || []
                if (current) {
                    const updated = Object.assign({},root.currentChanges)
                    for (const c of incoming) updated[root.stable(c.selector)] = c
                    root.currentChanges = updated
                } else if (result.candidate_revision === root.sourceHead) {
                    root.changes = root.changes.concat(incoming)
                } else return
                if (result.has_more && incoming.length) root.showDiff(result.candidate_revision,result.offset + incoming.length)
                else if (current) root.showDiff(root.sourceHead,0)
                else if (root.historical) root.loadHistoryContext()
            } else if (method === 'rewind') {
                reverseConfirmation.close()
                root.refresh()
            } else if (method === 'branch' || method === 'merge') root.refresh()
        }
    }
    Row {
        x: 10; y: 7; spacing: 5
        Glyph { icon: 'branch'; tint: S.lilac; anchors.verticalCenter: parent.verticalCenter }
        Ink { width: root.width - 238; height: 28; text: root.width < 332 ? '协作' : '协作与版本'; font.weight: Font.DemiBold }
        Pad {
            objectName: 'follow.menu'; label: '跟随'; width: 56; flat: true; checked: !!root.followingId
            accent: S.lilac; hint: '选择已获授权的视口发布者'; onClicked: followMenu.open()
        }
        Pad {
            objectName: 'studio.access'; label: '授权'; width: 56; flat: true; tint: S.lilac
            hint: '本地连接、授权与活动'; onClicked: root.openAccess()
        }
        Pad { objectName: 'branch.refresh'; icon: 'history'; hint: '刷新分支列表'; flat: true; enabled: !root.pending; onClicked: root.refresh() }
        Pad { icon: 'close'; hint: '关闭协作'; flat: true; onClicked: root.dismiss() }
    }
    Rectangle { y: 41; width: parent.width; height: 1; color: S.line }
    DockPopup {
        id: followMenu
        width: root.width - 16; x: 8; y: 40; margins: 6
        height: Math.min(310,Math.max(115,66 + root.presenters.length * 52))
        padding: 10; focus: true
        background: Rectangle { color: S.panel; border.color: S.line; radius: 5 }
        Ink { text: '跟随时间视口  ·  手动移动即退出'; color: S.sub; font.pixelSize: 12 }
        ListView {
            id: publisherList
            y: 30; width: parent.width; height: parent.height - y; clip: true; spacing: 2
            model: followMenu.visible ? root.presenters : []
            ScrollBar.vertical: ScrollBar { width: 7 }
            delegate: Pad {
                id: publisher
                required property var modelData
                required property int index
                width: publisherList.width - 7; height: 49
                objectName: 'follow.presenter:' + index
                checked: modelData.id === root.followingId; enabled: root.eligible(modelData); accent: S.lilac
                onClicked: { root.followRequested(modelData); followMenu.close() }
                Ink { x: 9; width: parent.width - 18; height: 25; text: publisher.modelData.label; color: publisher.foreground }
                Ink {
                    x: 9; y: 24; width: parent.width - 18; height: 22; color: S.sub; font.pixelSize: 11
                    text: publisher.enabled ? S.bars(publisher.modelData.startQN) + ' – ' + S.bars(publisher.modelData.endQN)
                        : '分支或版本不同，无法跟随'
                }
            }
        }
        Ink { visible: !root.presenters.length; y: 38; text: '当前没有获授权的视口发布者'; color: S.dim; font.pixelSize: 12 }
    }
    MergeTray {
        id: tray
        x: 7; y: 45; width: parent.width - 14
        studio: root.studio; inspecting: root.comparing || !!root.pending
        onPreviewReady: root.showProposal()
        onCommitted: root.refresh()
        onRevise: item => root.compare({name:item.source_branch,head_revision:item.source_revision})
    }
    Ink {
        id: message
        objectName: 'collaboration.requestStatus'
        x: 12; y: tray.y + tray.height; width: parent.width - 24
        height: text ? (root.error ? 52 : 24) : 0; wrapMode: Text.Wrap; font.pixelSize: 12
        color: root.error || root.stale ? S.red : S.sub
        text: root.error || (root.stale ? '当前分支已更新，请重新比较' : root.pending === 'merge'
            ? '正在合并所选改动…' : root.pending === 'branch' ? '正在创建分支…' : root.pending ? '正在读取工程…'
            : root.undecided ? '有 ' + root.undecided + ' 项冲突，暂存前请选取或保留当前值' : '')
    }
    Item {
        id: normal
        y: message.y + message.height; height: parent.height - y; width: parent.width
        visible: !root.comparing
        Ink {
            objectName: 'collaboration.branchCount'
            x: 13; height: 34; text: '分支    ' + root.branches.length; color: S.sub; font.pixelSize: 12
        }
        Pad {
            objectName: 'branch.create'
            x: parent.width - 96; y: 3; icon: 'plus'; label: '新分支'; pixels: 12; flat: true; tint: S.lilac
            enabled: !!root.studio.revisionId && !root.pending && !root.studio.readOnlyRecovery
            hint: root.studio.readOnlyRecovery ? '只读恢复状态下无法创建分支' : '从当前修订新建分支'
            onClicked: root.create(root.studio.revisionId)
        }
        ListView {
            id: branchList
            y: 36; width: parent.width; height: Math.min(Math.max(59,parent.height * 0.43),contentHeight)
            clip: true; model: root.branches; spacing: 2
            ScrollBar.vertical: ScrollBar { width: 6 }
            delegate: Rectangle {
                id: branch
                required property var modelData
                readonly property bool current: modelData.name === root.studio.branchName
                x: 7; width: branchList.width - 14; height: 57; radius: 3
                color: current ? S.light : Qt.tint(S.recess,Qt.alpha(S.lilac,0.04))
                Ink {
                    x: 10; y: 4; height: 24; width: parent.width - 125
                    text: branch.modelData.name; color: branch.current ? S.ink : S.lilac
                }
                Ink {
                    x: 10; y: 29; height: 20; width: parent.width - 15; font.pixelSize: 11; color: S.sub
                    text: (branch.modelData.author || '') + '   ' + (branch.modelData.head_revision || '').slice(0,12)
                }
                Row {
                    anchors.right: parent.right; anchors.rightMargin: 5; spacing: 4; y: 3
                    enabled: !root.pending
                    Ink { visible: branch.current; text: '当前分支'; color: S.mint; font.pixelSize: 12; height: 25 }
                    Pad {
                        objectName: 'branch.switch:' + branch.modelData.name
                        hint: '切换到分支 ' + branch.modelData.name
                        visible: !branch.current; label: '切换'; height: 25; pixels: 12
                        onClicked: root.studio.selectBranch(branch.modelData.name)
                    }
                    Pad {
                        objectName: 'branch.compare:' + branch.modelData.name
                        hint: '比较分支 ' + branch.modelData.name + ' 与当前分支'
                        visible: !branch.current; label: '比较'; height: 25; pixels: 12; tint: S.lilac
                        onClicked: root.compare(branch.modelData)
                    }
                }
            }
        }
        Ink {
            id: heading
            x: 13; y: branchList.y + branchList.height + 6; height: 34
            text: '版本记录    ' + root.studio.history.length; color: S.sub; font.pixelSize: 12
        }
        ListView {
            id: history
            width: parent.width; y: heading.y + heading.height; height: parent.height - y
            clip: true; model: root.studio.history
            ScrollBar.vertical: ScrollBar { width: 6 }
            delegate: Item {
                id: record
                required property var modelData
                width: history.width; height: 64
                Rectangle { x: 16; height: parent.height; width: 1; color: S.line }
                Rectangle { x: 13; y: 15; width: 7; height: 7; radius: 4; color: record.modelData.revision === root.studio.revisionId ? S.amber : S.dim }
                Ink {
                    x: 31; y: 6; height: 24; width: parent.width - 110
                    text: record.modelData.label || '未命名操作'; font.pixelSize: 13
                    elide: Text.ElideRight
                }
                Ink {
                    x: 31; y: 30; height: 21; width: parent.width - 110
                    color: S.dim; font.pixelSize: 11; elide: Text.ElideRight
                    text: (record.modelData.author || '未知作者') + '   ' + (record.modelData.revision || '').slice(0,12)
                }
                MouseArea {
                    objectName: 'history.inspect:' + record.modelData.revision
                    width: parent.width - 78; height: parent.height; hoverEnabled: true
                    enabled: !!record.modelData.parents?.length && !root.pending
                    cursorShape: Qt.PointingHandCursor
                    onClicked: root.inspectRevision(record.modelData)
                    ToolTip.visible: containsMouse; ToolTip.delay: 600
                    ToolTip.text: '查看变更    ' + (record.modelData.label || '未命名操作')
                }
                Pad {
                    x: parent.width - 40; y: 14; flat: true; icon: 'branch'; hint: '从此版本创建分支'
                    enabled: !!record.modelData.revision && !root.pending && !root.studio.readOnlyRecovery
                    onClicked: root.create(record.modelData.revision)
                }
                Pad {
                    objectName: 'history.reverse:' + record.modelData.revision
                    x: parent.width - 76; y: 14; flat: true; icon: 'undo'
                    hint: '定向撤回：' + (record.modelData.label || '历史操作')
                    enabled: !!record.modelData.parents?.length && !root.pending && !root.studio.readOnlyRecovery
                    onClicked: root.askReverse(record.modelData)
                }
            }
        }
    }
    Item {
        id: compareView
        y: message.y + message.height; height: parent.height - y; width: parent.width
        visible: root.comparing
        Pad { x: 8; flat: true; icon: 'left'; label: '返回'; enabled: !root.pending; onClicked: root.refresh() }
        Ink {
            x: 90; width: parent.width - x - 10; height: 28; color: S.lilac
            text: root.historical ? (root.historyRecord?.label || '历史操作变更')
                : root.source + '  →  ' + root.studio.branchName
            elide: Text.ElideRight
            HoverHandler { id: historyHeadingHover }
            ToolTip.visible: historyHeadingHover.hovered && truncated; ToolTip.text: text
        }
        Ink {
            x: 12; y: 32; height: 22; width: parent.width - 24; color: S.sub; font.pixelSize: 12
            text: root.historical
                ? (root.historyRecord?.author || '未知作者') + '  ·  ' + root.sourceHead.slice(0,12)
                    + '  ←  ' + root.ancestor.slice(0,12)
                : '候选  ' + root.sourceHead.slice(0,12) + '     基点  ' + root.ancestor.slice(0,12)
        }
        Ink {
            objectName: 'history.impact'
            x: 12; y: 56; height: 24; width: root.width - 128
            visible: root.historical; color: S.lilac; font.pixelSize: 12; elide: Text.ElideRight
            text: root.labels.summary(root.changes)
            HoverHandler { id: summaryHover }
            ToolTip.visible: summaryHover.hovered && truncated; ToolTip.text: text
        }
        Pad {
            objectName: 'history.details'
            x: root.width - 108; y: 55; width: 96; height: 25
            visible: root.historical && root.changes.length > 12
            label: root.historyDetailsExpanded ? '收起逐项' : '展开逐项'; pixels: 11
            onClicked: root.historyDetailsExpanded = !root.historyDetailsExpanded
        }
        ListView {
            id: changeList
            x: 8; width: parent.width - 16; y: root.historical ? 86 : 61
            height: Math.max(0,parent.height - y - (root.historical ? 90 : 51))
            clip: true; spacing: 4
            model: root.historical && root.changes.length > 12 && !root.historyDetailsExpanded
                ? [] : root.changes
            ScrollBar.vertical: ScrollBar { width: 6 }
            delegate: Rectangle {
                id: change
                required property int index
                required property var modelData
                readonly property var locator: modelData.selector
                readonly property string key: root.stable(locator)
                readonly property var local: root.currentChanges[key]
                readonly property bool conflict: root.conflict(modelData)
                readonly property bool take: root.selection.includes(key)
                width: changeList.width; height: conflict ? 107 : 82; radius: 4
                color: take ? Qt.tint(S.recess,Qt.alpha(S.lilac,0.12)) : S.recess
                border.color: conflict ? S.red : take ? S.lilac : S.line
                Pad {
                    visible: !root.historical
                    objectName: 'change:' + change.key
                    x: 6; y: 6; width: 24; height: 24; checked: change.take; accent: S.lilac
                    icon: change.take ? 'check' : ''; hint: '选择此改动'
                    onClicked: {
                        root.kept = root.kept.filter(k => k !== change.key)
                        root.selection = change.take ? root.selection.filter(k => k !== change.key) : root.selection.concat(change.key)
                    }
                }
                Ink { x: root.historical ? 10 : 38; y: 6; height: 24; width: parent.width - x - 8; text: root.labels.title(change.modelData); color: change.conflict ? S.red : S.ink }
                Ink {
                    x: 10; y: 31; width: parent.width - 20; height: 20
                    text: root.labels.subject(change.locator); color: S.sub; font.pixelSize: 11
                    HoverHandler { id: subjectHover }
                    ToolTip.visible: subjectHover.hovered && truncated; ToolTip.text: text
                }
                Ink {
                    objectName: 'history.change.detail:' + change.key
                    x: 10; y: 52; width: parent.width - 20; height: 21; color: S.lilac; font.pixelSize: 12
                    text: root.labels.describe(change.locator,change.modelData.before,
                        root.historical ? root.historySnapshots[0] : undefined) + '  →  '
                        + root.labels.describe(change.locator,change.modelData.after,
                            root.historical ? root.historySnapshots[1] : undefined)
                    HoverHandler { id: detailHover }
                    ToolTip.visible: detailHover.hovered && truncated
                    ToolTip.text: text
                }
                Ink { visible: change.conflict; x: 10; y: 75; width: parent.width - 106; height: 24; color: S.red; font.pixelSize: 12; text: '当前值  ' + root.labels.describe(change.locator,change.local?.after) }
                Pad {
                    visible: change.conflict && !root.historical; objectName: 'keep:' + change.key
                    x: parent.width - 94; y: 75; width: 85; height: 25; label: '保留当前'; pixels: 12
                    checked: root.kept.includes(change.key); accent: S.mint
                    onClicked: {
                        root.selection = root.selection.filter(k => k !== change.key)
                        root.kept = checked ? root.kept.filter(k => k !== change.key) : root.kept.concat(change.key)
                    }
                }
            }
            Ink { visible: !root.pending && !root.error && !root.changes.length; anchors.centerIn: parent; text: '没有候选改动'; color: S.dim }
        }
        Ink {
            visible: root.historical && root.changes.length > 12 && !root.historyDetailsExpanded
            x: 16; y: changeList.y + 16; width: parent.width - 32; height: 72
            wrapMode: Text.Wrap; color: S.sub; font.pixelSize: 12
            text: '已折叠此长事务的逐项内容（' + root.changes.length
                + ' 项）。展开后可查看单个音符、参数及修改前后值。'
        }
        Pad {
            objectName: 'collaboration.compareHistory'
            visible: root.historical
            x: 10; y: parent.height - 80; width: parent.width - 20; height: 32
            label: '固定前后版本并打开对比'; tint: S.lilac
            hint: '随后在对比面板明确准备与试听，不会跳转或改变主线'
            enabled: !!root.historyRecord?.parents?.length && !root.pending && !root.stale
                     && !root.error && !root.studio.review.blind
            onClicked: root.showHistoryComparison()
        }
        Pad {
            x: 10; y: parent.height - 40; width: parent.width - (root.historical ? 20 : 115); height: 32
            objectName: 'collaboration.apply'
            checked: true; solid: true; accent: S.lilac
            label: root.historical ? '从此版本创建分支' : '合并所选    ' + root.selection.length + ' / ' + root.changes.length
            enabled: !root.studio.readOnlyRecovery && !root.pending && !root.error && !root.stale &&
                     (root.historical || (!!root.selection.length && !tray.count))
            onClicked: if (root.historical) root.create(root.sourceHead); else root.merge()
        }
        Pad {
            objectName: 'collaboration.stash'; visible: !root.historical
            x: parent.width - 99; y: parent.height - 40; width: 89; height: 32
            label: tray.find(root.source) ? '更新暂存' : '加入组合'; tint: S.lilac
            enabled: !root.pending && !root.error && !root.stale && !!root.selection.length && !root.undecided && tray.canAdd(root.source)
            onClicked: root.stash()
        }
    }
    DockPopup {
        id: createPopup
        x: 9; y: 76; width: root.width - 18; height: 139; padding: 12; modal: true; focus: true
        background: Rectangle { color: S.panel; border.color: S.line; radius: 5 }
        function submit() {
            const name = branchName.text.trim()
            if (!name) return
            close(); root.request('branch',{name:name, from_revision:root.original})
        }
        Ink { text: '从 ' + root.original.slice(0,10) + ' 分叉'; font.pixelSize: 13 }
        TextField {
            id: branchName
            objectName: 'branch.name'
            y: 33; width: parent.width; height: 36; font.family: S.face; color: S.ink; font.pixelSize: 13
            placeholderText: '新分支名'; placeholderTextColor: S.dim
            background: Rectangle { color: S.recess; border.color: S.lilac; radius: 3 }
            onAccepted: createPopup.submit()
        }
        Pad {
            objectName: 'branch.create.confirm'
            y: 83; width: parent.width; label: '创建分支'
            enabled: !!branchName.text.trim() && !root.studio.readOnlyRecovery
            onClicked: createPopup.submit()
        }
    }
    DockPopup {
        id: reverseConfirmation
        objectName: 'history.reverse.confirmation'
        x: 9; width: root.width - 18; height: Math.min(258,root.height - 16)
        y: Math.max(8,(root.height - height) / 2)
        padding: 12; modal: true; focus: true
        background: Rectangle { color: S.panel; border.color: S.red; radius: 5 }
        function submit() { root.confirmReverse() }
        Ink { height: 24; text: '定向撤回这次操作？'; color: S.ink; font.weight: Font.DemiBold }
        Ink {
            objectName: 'history.reverse.author'
            y: 28; width: parent.width; height: 22; font.pixelSize: 12; color: S.sub
            text: (root.reverseRecord?.author || '未知作者') + '  ·  ' + (root.reverseRecord?.label || '未命名操作')
            elide: Text.ElideRight
        }
        Ink {
            objectName: 'history.reverse.target'
            y: 52; width: parent.width; height: 42; wrapMode: Text.Wrap
            font.pixelSize: 10; font.family: S.mono; color: S.amber
            text: '目标修订：' + (root.reverseRecord?.revision || '—')
        }
        Ink {
            y: 96; width: parent.width; height: 23; font.pixelSize: 11; color: S.sub
            text: '分支 ' + root.reverseBranch + '  ·  当前基点 ' + root.reverseHead.slice(0,12)
            elide: Text.ElideRight
        }
        Ink {
            y: 120; width: parent.width; height: 42; wrapMode: Text.Wrap
            color: S.sub; font.pixelSize: 11
            text: '将以当前版本为基点提交反向事务，保留后续编辑；不删除原历史，也不是普通撤销。'
        }
        Ink {
            visible: !!root.error; y: 162; width: parent.width; height: 34
            wrapMode: Text.Wrap; color: S.red; font.pixelSize: 11; text: root.error
        }
        Pad {
            objectName: 'history.reverse.cancel'
            x: 0; y: parent.height - 40; width: (parent.width - 8) / 2; height: 32
            label: '取消'; enabled: root.pending !== 'rewind'
            onClicked: { reverseConfirmation.close(); root.reverseRecord = null; root.error = '' }
        }
        Pad {
            objectName: 'history.reverse.confirm'
            x: (parent.width + 8) / 2; y: parent.height - 40
            width: (parent.width - 8) / 2; height: 32
            label: root.pending === 'rewind' ? '正在处理…' : '确认定向撤回'
            checked: true; solid: true; accent: S.red
            enabled: !!root.reverseRecord && root.pending !== 'rewind' && !root.studio.readOnlyRecovery
            onClicked: reverseConfirmation.submit()
        }
    }
}
