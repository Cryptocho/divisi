pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import "Style.js" as S

Rectangle {
    id: root
    required property var studio
    signal dismiss()
    color: '#202329'; clip: true
    property var branches: []
    property string source: ''
    property string sourceHead: ''
    property string targetHead: ''
    property string ancestor: ''
    property var changes: []
    property var currentChanges: ({})
    property var selection: []
    property string pending: ''
    property string error: ''
    property string original: ''
    property bool historical: false
    property var targetHistory: []
    readonly property bool stale: !!source && targetHead !== studio.revisionId
    readonly property bool comparing: !!source
    function request(method, params) {
        pending = method
        error = ''
        studio.serviceRequest(method, params)
    }
    function refresh() {
        if (!visible || !studio.revisionId) return
        source = ''; changes = []; selection = []; currentChanges = ({})
        historical = false
        request('branches', {})
    }
    function compare(branch) {
        source = branch.name
        targetHistory = studio.history.map(r => r.revision)
        sourceHead = branch.head_revision
        targetHead = studio.revisionId
        selection = []; changes = []; currentChanges = ({})
        request('history', {branch:source, limit:1000})
    }
    function inspectRevision(record) {
        historical = true
        source = studio.branchName
        targetHead = studio.revisionId
        sourceHead = record.revision
        ancestor = record.parents[0]
        showDiff(sourceHead,0)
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
    function describeField(selector, value) {
        if (selector.entity === 'device' && typeof value === 'number') {
            const device = S.byId(studio.project.devices, selector.id)
            const param = studio.deviceCatalog[device?.kind]?.find(p => p.key === selector.key)
            if (param) return S.fmt(value,param.unit)
        }
        return describe(value)
    }
    function title(change) {
        const s = change.selector
        const entity = ({device:'设备',modulation:'调制连线',automation:'自动化',track:'轨道',
                         pattern:'乐句',note:'音符',clip:'片段',send:'发送'})[s.entity] || s.entity
        const field = s.field === '$entity' ? (change.after === null ? '移除' : '新增') : s.key || s.field
        return entity + '   ·   ' + field
    }
    function merge() {
        const choices = changes.map(c => ({selector:c.selector,
            decision:selection.includes(stable(c.selector)) ? 'takeCandidate' : 'keepCurrent'}))
        if (!choices.some(c => c.decision === 'takeCandidate')) return
        request('merge', {source_branch:source, source_revision:sourceHead, target_branch:studio.branchName,
                          expected_head:targetHead, base_revision:ancestor, selections:choices})
    }
    function describe(value) {
        if (value === undefined || value === null) return '无'
        if (value?.denominator) return value.numerator + '/' + value.denominator + ' 拍'
        if (value?.target && value?.source_device_id)
            return value.source_device_id + ' → ' + value.target.key + '  ' + value.amount
        return typeof value === 'object' ? JSON.stringify(value) : String(value)
    }
    function create(revision) {
        original = revision
        branchName.text = ''
        createPopup.open(); branchName.forceActiveFocus()
    }
    onVisibleChanged: if (visible) refresh()
    Connections {
        target: root.studio
        function onProjectPathChanged() { root.refresh() }
        function onRevisionChanged() { if (!root.comparing && !root.pending) root.refresh() }
        function onHistoryChanged() {
            if (!root.comparing && root.studio.branches) root.branches = root.studio.branches
        }
        function onServiceError(method, error) {
            if (root.pending !== method) return
            root.error = error
            root.pending = ''
        }
        function onServiceResult(method, result) {
            if (root.pending !== method) return
            root.pending = ''
            if (method === 'branches') {
                root.branches = result.branches || []
            } else if (method === 'history') {
                const ids = new Set(root.targetHistory)
                const common = (result.revisions || []).find(r => ids.has(r.revision))
                if (!common) { root.error = '当前历史页没有共同祖先，未合并'; return }
                root.ancestor = common.revision
                root.showDiff(root.targetHead,0)
            } else if (method === 'diff') {
                if (result.base_revision !== root.ancestor) return
                const current = result.candidate_revision === root.targetHead && root.targetHead !== root.sourceHead
                const incoming = result.changes || []
                if (current) {
                    for (const c of incoming) root.currentChanges[root.stable(c.selector)] = c
                } else if (result.candidate_revision === root.sourceHead) {
                    root.changes = root.changes.concat(incoming)
                } else return
                if (result.has_more && incoming.length) root.showDiff(result.candidate_revision,result.offset + incoming.length)
                else if (current) root.showDiff(root.sourceHead,0)
            } else if (method === 'branch' || method === 'merge') root.refresh()
        }
    }
    Row {
        x: 10; y: 7; spacing: 5
        Glyph { icon: 'branch'; tint: S.lilac; anchors.verticalCenter: parent.verticalCenter }
        Ink { width: root.width - 112; height: 28; text: '协作与版本'; font.weight: Font.DemiBold }
        Pad { objectName: 'branch.refresh'; icon: 'history'; hint: '刷新分支列表'; flat: true; enabled: !root.pending; onClicked: root.refresh() }
        Pad { icon: 'close'; hint: '关闭协作'; flat: true; onClicked: root.dismiss() }
    }
    Rectangle { y: 41; width: parent.width; height: 1; color: S.line }
    Ink {
        id: message
        x: 12; y: 45; width: parent.width - 24
        height: text ? (root.error ? 52 : 24) : 0; wrapMode: Text.Wrap; font.pixelSize: 12
        color: root.error || root.stale ? S.red : S.sub
        text: root.error || (root.stale ? '当前分支已更新，请重新比较' : root.pending === 'merge'
            ? '正在合并所选改动…' : root.pending === 'branch' ? '正在创建分支…' : root.pending ? '正在读取工程…' : '')
    }
    Item {
        id: normal
        y: message.y + message.height; height: parent.height - y; width: parent.width
        visible: !root.comparing
        Ink { x: 13; height: 34; text: '分支    ' + root.branches.length; color: S.sub; font.pixelSize: 12 }
        Pad {
            x: parent.width - 96; y: 3; icon: 'plus'; label: '新分支'; pixels: 12; flat: true; tint: S.lilac
            enabled: !!root.studio.revisionId && !root.pending; onClicked: root.create(root.studio.revisionId)
        }
        ListView {
            id: branchList
            y: 36; width: parent.width; height: Math.min(parent.height * 0.38,contentHeight)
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
                width: history.width; height: 62
                Rectangle { x: 16; height: parent.height; width: 1; color: S.line }
                Rectangle { x: 13; y: 15; width: 7; height: 7; radius: 4; color: record.modelData.revision === root.studio.revisionId ? S.amber : S.dim }
                Ink { x: 31; y: 6; height: 24; width: parent.width - 77; text: record.modelData.label || ''; font.pixelSize: 13 }
                Ink {
                    x: 31; y: 30; height: 21; width: parent.width - 77; color: S.dim; font.pixelSize: 11
                    text: (record.modelData.author || '') + '   ' + (record.modelData.revision || '').slice(0,12)
                }
                MouseArea {
                    width: parent.width - 43; height: parent.height; hoverEnabled: true
                    enabled: !!record.modelData.parents?.length && !root.pending
                    cursorShape: Qt.PointingHandCursor
                    onClicked: root.inspectRevision(record.modelData)
                    ToolTip.visible: containsMouse; ToolTip.delay: 600
                    ToolTip.text: '查看变更    ' + record.modelData.label
                }
                Pad {
                    x: parent.width - 40; y: 14; flat: true; icon: 'branch'; hint: '从此版本创建分支'
                    enabled: !!record.modelData.revision && !root.pending
                    onClicked: root.create(record.modelData.revision)
                }
            }
        }
    }
    Item {
        id: compareView
        y: message.y + message.height; height: parent.height - y; width: parent.width
        visible: root.comparing
        Pad { x: 8; flat: true; icon: 'left'; label: '返回'; enabled: !root.pending; onClicked: root.refresh() }
        Ink { x: 90; width: parent.width - x - 10; height: 28; color: S.lilac; text: root.historical ? '版本变更' : root.source + '  →  ' + root.studio.branchName }
        Ink { x: 12; y: 32; height: 24; color: S.sub; font.pixelSize: 11; text: (root.historical ? '版本  ' : '候选  ') + root.sourceHead.slice(0,12) + '     基点  ' + root.ancestor.slice(0,12) }
        ListView {
            id: changeList
            x: 8; width: parent.width - 16; y: 61; height: parent.height - y - 51
            clip: true; spacing: 4; model: root.changes
            ScrollBar.vertical: ScrollBar { width: 6 }
            delegate: Rectangle {
                id: change
                required property var modelData
                readonly property var locator: modelData.selector
                readonly property string key: root.stable(locator)
                readonly property var local: root.currentChanges[key]
                readonly property bool conflict: !!local && root.stable(local.after) !== root.stable(modelData.after)
                readonly property bool take: root.selection.includes(key)
                width: changeList.width; height: conflict ? 104 : 82; radius: 4
                color: take ? Qt.tint(S.recess,Qt.alpha(S.lilac,0.12)) : S.recess
                border.color: conflict ? S.red : take ? S.lilac : S.line
                Pad {
                    visible: !root.historical
                    objectName: 'change:' + change.key
                    x: 6; y: 6; width: 24; height: 24; checked: change.take; accent: S.lilac
                    icon: change.take ? 'check' : ''; hint: '选择此改动'
                    onClicked: root.selection = change.take ? root.selection.filter(k => k !== change.key) : root.selection.concat(change.key)
                }
                Ink { x: root.historical ? 10 : 38; y: 6; height: 24; width: parent.width - x - 8; text: root.title(change.modelData); color: change.conflict ? S.red : S.ink }
                Ink { x: 10; y: 31; width: parent.width - 20; height: 20; text: change.locator.id; color: S.sub; font.pixelSize: 11 }
                Ink {
                    x: 10; y: 52; width: parent.width - 20; height: 21; color: S.lilac; font.pixelSize: 12
                    text: root.describeField(change.locator,change.modelData.before) + '  →  ' + root.describeField(change.locator,change.modelData.after)
                    HoverHandler { id: detailHover }
                    ToolTip.visible: detailHover.hovered && truncated
                    ToolTip.text: text
                }
                Ink { visible: change.conflict; x: 10; y: 74; width: parent.width - 20; height: 21; color: S.red; font.pixelSize: 12; text: '冲突 · 当前值  ' + root.describeField(change.locator,change.local?.after) }
            }
            Ink { visible: !root.pending && !root.error && !root.changes.length; anchors.centerIn: parent; text: '没有候选改动'; color: S.dim }
        }
        Pad {
            x: 10; y: parent.height - 40; width: parent.width - 20; height: 32
            objectName: 'collaboration.apply'
            checked: true; solid: true; accent: S.lilac
            label: root.historical ? '从此版本创建分支' : '合并所选    ' + root.selection.length + ' / ' + root.changes.length
            enabled: !root.pending && !root.error && !root.stale && (root.historical || !!root.selection.length)
            onClicked: if (root.historical) root.create(root.sourceHead); else root.merge()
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
            y: 33; width: parent.width; height: 36; font.family: S.face; color: S.ink; font.pixelSize: 13
            placeholderText: '新分支名'; placeholderTextColor: S.dim
            background: Rectangle { color: S.recess; border.color: S.lilac; radius: 3 }
            onAccepted: createPopup.submit()
        }
        Pad { y: 83; width: parent.width; label: '创建分支'; enabled: !!branchName.text.trim(); onClicked: createPopup.submit() }
    }
}
