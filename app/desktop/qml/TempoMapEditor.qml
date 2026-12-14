pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import QtQuick.Window
import "Style.js" as S

Popup {
    id: root
    objectName: "transport.tempoMapEditor"
    required property var studio
    required property bool recording
    required property bool monitoring
    required property bool hostVisible
    required property Item anchorItem
    property string kind: "tempo"
    property string positionMode: "qn"
    property string positionText: "0"
    property string bpmText: "120"
    property string numeratorText: "4"
    property int denominator: 4
    property real selectedAt: -1
    property bool selectedPositionEdited: false
    property string selectedPointKey: ""
    property bool confirmFirstUpdate: false
    property string feedback: ""
    property var pending: null
    property string contextProject: ""
    property string contextBranch: ""
    property string contextRevision: ""
    property string contextEpoch: ""

    readonly property var project: studio ? (studio.project || ({})) : ({})
    readonly property var musicTime: studio ? studio.musicTime : null
    readonly property var targetWindow: anchorItem ? anchorItem.Window.window : null
    readonly property real viewportWidth: targetWindow ? targetWindow.width : (parent ? parent.width : 660)
    readonly property real viewportHeight: targetWindow ? targetWindow.height : (parent ? parent.height : 540)
    readonly property bool available: !!project.id && !studio.loading
    readonly property bool busy: !!pending
    readonly property bool canEdit: available && !recording && !monitoring && !busy
    readonly property var nodes: kind === "tempo" ? (project.tempo_map || []) : (project.time_signature_map || [])
    readonly property var selectedNode: findNodeByKey(selectedPointKey)
    readonly property bool selectedIsFirst: !!selectedNode && pointKey(selectedNode) === "0/1"
    readonly property string lockReason: !available ? "请先打开工程" : recording ? "录音进行中，速度与拍号图暂不可编辑" : monitoring ? "独听 / 监听进行中，速度与拍号图暂不可编辑" : busy ? "正在等待 Session 确认" : ""

    modal: false
    focus: true
    padding: 0
    closePolicy: Popup.NoAutoClose
    parent: Overlay.overlay
    width: Math.min(600, Math.max(340, viewportWidth - 16))
    height: Math.min(492, Math.max(260, viewportHeight - 16))
    function anchorInOverlay() {
        const anchor = anchorItem.mapToItem(null, 0, 0)
        const overlayOrigin = parent ? parent.mapToItem(null, 0, 0) : Qt.point(0, 0)
        return Qt.point(anchor.x - overlayOrigin.x, anchor.y - overlayOrigin.y)
    }
    x: {
        const anchor = anchorInOverlay()
        const maxX = Math.max(8, viewportWidth - width - 8)
        return Math.max(8, Math.min(maxX, anchor.x + anchorItem.width - width))
    }
    y: {
        const anchor = anchorInOverlay()
        const maxY = Math.max(8, viewportHeight - height - 8)
        return Math.max(8, Math.min(maxY, anchor.y + anchorItem.height + 5))
    }

    function qn(at) {
        return typeof at === "number" ? at : S.time(at)
    }
    function fmtNumber(value, digits) {
        if (!Number.isFinite(value)) return ""
        return Number(value.toFixed(digits)).toString()
    }
    function rational(at) {
        if (!Number.isFinite(at) || at < 0) return null
        const denominator = 1000000
        const numerator = Math.round(at * denominator)
        if (!Number.isSafeInteger(numerator)) return null
        let a = numerator, b = denominator
        while (b !== 0) { const remainder = a % b; a = b; b = remainder }
        const divisor = Math.max(1, a)
        return { numerator: numerator / divisor, denominator: denominator / divisor }
    }
    function keyForTime(value) {
        if (typeof value === "number") value = rational(value)
        if (!value || typeof value !== "object") return ""
        const numerator = Number(value.numerator), denominator = Number(value.denominator)
        if (!Number.isSafeInteger(numerator) || !Number.isSafeInteger(denominator) || denominator <= 0) return ""
        let a = Math.abs(numerator), b = denominator
        while (b !== 0) { const remainder = a % b; a = b; b = remainder }
        const divisor = Math.max(1, a)
        return String(numerator / divisor) + "/" + String(denominator / divisor)
    }
    function pointKey(point) { return point ? keyForTime(point.at) : "" }
    function findNodeByKey(key) {
        if (!key) return null
        return nodes.find(point => pointKey(point) === key) || null
    }
    function findNodeAt(at) {
        if (!Number.isFinite(at) || at < 0) return null
        return findNodeByKey(keyForTime(at))
    }
    function findNamedItem(item, name) {
        if (!item) return null
        if (item.objectName === name) return item
        const children = item.children || []
        for (let index = 0; index < children.length; ++index) {
            const found = findNamedItem(children[index], name)
            if (found) return found
        }
        return null
    }
    function activeEntryText(name) {
        const field = findNamedItem(panel, name)
        const input = findNamedItem(field, name + ".input")
        return input && input.activeFocus ? String(input.text).trim() : null
    }
    function syncDraftInputs() {
        const at = activeEntryText("tempoMap.position")
        if (at !== null && at !== positionText) {
            positionText = at
            selectedPositionEdited = true
            confirmFirstUpdate = false
        }
        const value = activeEntryText("tempoMap.value")
        if (value !== null && value !== (kind === "tempo" ? bpmText : numeratorText)) {
            if (kind === "tempo") bpmText = value
            else numeratorText = value
            confirmFirstUpdate = false
        }
    }
    function positionForQN(at) {
        if (!musicTime || !Number.isFinite(at) || at < 0) return null
        const value = musicTime.positionAt(at)
        return value && value.valid ? value : null
    }
    function inputQN() {
        if (!String(positionText).trim()) return NaN
        const value = Number(positionText)
        if (!Number.isFinite(value)) return NaN
        if (positionMode === "bar") {
            if (value < 1 || !musicTime) return NaN
            return Number(musicTime.quarterNotesAtBar(value))
        }
        return value
    }
    function setInputQN(at) {
        if (!Number.isFinite(at) || at < 0) return
        positionText = fmtNumber(at, 12)
    }
    function setPositionMode(nextMode) {
        if (nextMode === positionMode) return
        const oldQN = inputQN()
        positionMode = nextMode
        if (!Number.isFinite(oldQN) || !musicTime) return
        if (nextMode === "qn") {
            positionText = fmtNumber(oldQN, 12)
        } else {
            const bar = positionForQN(oldQN)
            if (!bar || !(bar.barEnd > bar.barStart)) {
                feedback = "无法把当前位置换算为小节；请检查速度 / 拍号图"
                return
            }
            const fractionalBar = Number(bar.bar) + (oldQN - Number(bar.barStart)) /
                (Number(bar.barEnd) - Number(bar.barStart))
            positionText = fmtNumber(fractionalBar, 12)
        }
        confirmFirstUpdate = false
    }
    function playheadQN() {
        const value = Number(studio ? studio.playheadQuarterNotes : 0)
        return Number.isFinite(value) && value >= 0 ? value : 0
    }
    function defaultValueAt(at) {
        const point = positionForQN(at)
        if (!point) return
        if (kind === "tempo") bpmText = fmtNumber(Number(point.bpm), 3)
        else {
            numeratorText = String(Number(point.numerator) || 4)
            denominator = Number(point.denominator) || 4
        }
    }
    function clearSelection() {
        selectedAt = -1
        selectedPointKey = ""
        selectedPositionEdited = false
        confirmFirstUpdate = false
    }
    function resetDraft() {
        clearSelection()
        kind = "tempo"
        positionMode = "qn"
        setInputQN(playheadQN())
        defaultValueAt(playheadQN())
        feedback = "在四分音符 QN 位置添加；选择已有点后可更新或移除。"
    }
    function selectNode(point) {
        if (!point) return
        const at = qn(point.at)
        if (!Number.isFinite(at)) return
        selectedAt = at
        selectedPointKey = pointKey(point)
        positionMode = "qn"
        setInputQN(at)
        selectedPositionEdited = false
        confirmFirstUpdate = false
        if (kind === "tempo") bpmText = fmtNumber(Number(point.bpm), 3)
        else {
            numeratorText = String(Number(point.numerator))
            denominator = Number(point.denominator)
        }
        feedback = at <= 0.0000001
            ? "已选择全局首点 0 QN；更新需再次确认，首点不可移除。"
            : "已选择此变化点；更新只作用于它，不会清除其他节点。"
    }
    function validatePosition() {
        const at = inputQN()
        if (!Number.isFinite(at) || at < 0) {
            feedback = positionMode === "bar" ? "小节位置必须是大于或等于 1 的有效数字。" : "QN 必须是大于或等于 0 的有限数字。"
            return NaN
        }
        if (!musicTime || !positionForQN(at)) {
            feedback = "当前位置超出工程时间范围，未提交。"
            return NaN
        }
        return at
    }
    function pointValueValid() {
        if (kind === "tempo") {
            const bpm = Number(bpmText)
            if (!Number.isFinite(bpm) || bpm < 10 || bpm > 1000) {
                feedback = "速度必须是 10–1000 BPM 之间的有效数字。"
                return false
            }
        } else {
            const numerator = Number(numeratorText)
            const denom = Number(denominator)
            if (!Number.isInteger(numerator) || numerator < 1 || numerator > 255) {
                feedback = "拍号分子必须是 1–255 的整数。"
                return false
            }
            if (!Number.isInteger(denom) || denom < 1 || denom > 256 || (denom & (denom - 1)) !== 0) {
                feedback = "拍号分母必须是 1–256 范围内的 2 的幂。"
                return false
            }
        }
        return true
    }
    function expectedMatches(request) {
        const revision = String(studio ? studio.revisionId : "")
        const branch = String(studio ? studio.branchName : "")
        const epoch = String(studio ? studio.projectEpoch : "")
        if (!request || revision === request.baseRevision || branch !== request.branch ||
                epoch !== request.epoch || String(project.id || "") !== request.projectId) return false
        const point = findNodeByKey(request.key)
        if (request.action === "remove") return !point
        if (!point) return false
        if (request.kind === "tempo") return Number(point.bpm) === request.value
        return Number(point.numerator) === request.value && Number(point.denominator) === request.denominator
    }
    function handleConfirmed(request) {
        contextProject = String(project.id || "")
        contextBranch = String(studio ? studio.branchName : "")
        contextRevision = String(studio ? studio.revisionId : "")
        contextEpoch = String(studio ? studio.projectEpoch : "")
        pending = null
        submitTimer.stop()
        if (request.action === "remove") {
            clearSelection()
            feedback = (request.kind === "tempo" ? "速度" : "拍号") + "变化点已移除（工程版本已更新）。"
        } else {
            kind = request.kind
            selectedPointKey = request.key
            const confirmedPoint = findNodeByKey(request.key)
            selectedAt = confirmedPoint ? qn(confirmedPoint.at) : request.at
            positionMode = "qn"
            selectedPositionEdited = false
            if (request.kind === "tempo") bpmText = fmtNumber(request.value, 3)
            else {
                numeratorText = String(request.value)
                denominator = request.denominator
            }
            feedback = (request.action === "add" ? "已添加" : "已更新") +
                (request.kind === "tempo" ? "速度" : "拍号") + "变化点（工程版本已更新）。"
        }
    }
    function checkPending() {
        if (!pending || !expectedMatches(pending)) return
        handleConfirmed(pending)
    }
    function syncContext() {
        const projectId = String(project.id || "")
        const branch = String(studio ? studio.branchName : "")
        const revision = String(studio ? studio.revisionId : "")
        const epoch = String(studio ? studio.projectEpoch : "")
        if (contextProject === "") {
            contextProject = projectId; contextBranch = branch
            contextRevision = revision; contextEpoch = epoch
            resetDraft()
            return
        }
        if (epoch !== contextEpoch || projectId !== contextProject || branch !== contextBranch) {
            pending = null
            submitTimer.stop()
            contextProject = projectId; contextBranch = branch
            contextRevision = revision; contextEpoch = epoch
            resetDraft()
            feedback = "工程、分支或项目会话已切换；未提交草稿已清空。"
            return
        }
        if (revision !== contextRevision) {
            contextRevision = revision
            if (pending) {
                checkPending()
                if (pending) {
                    resetDraft()
                    feedback = "工程版本已变化；已清空未提交输入，正在确认 Session 结果。"
                }
            } else {
                resetDraft()
                feedback = "工程版本已变化；未提交草稿已清空。"
            }
        } else {
            checkPending()
        }
    }
    function submit(operations, label, request) {
        if (!canEdit) {
            feedback = lockReason || "当前不能编辑速度 / 拍号图。"
            return
        }
        const head = String(studio.revisionId || "")
        const branch = String(studio.branchName || "")
        if (!head || !branch) {
            feedback = "工程版本 / 分支尚未就绪，未提交。"
            return
        }
        pending = Object.assign(request, {
            baseRevision: head, branch: branch, epoch: String(studio.projectEpoch),
            projectId: String(project.id || "")
        })
        feedback = "正在提交到 Session，等待工程版本确认…"
        studio.dispatchBatch(operations, label, head, branch)
        submitTimer.restart()
    }
    function addPoint() {
        if (!canEdit) { feedback = lockReason; return }
        syncDraftInputs()
        if (!pointValueValid()) return
        const at = validatePosition()
        if (!Number.isFinite(at)) return
        const atValue = rational(at)
        if (!atValue) { feedback = "QN 太大，无法安全保存为精确有理数。"; return }
        const key = keyForTime(atValue)
        if (key === "0/1") {
            feedback = "0 QN 是不可添加 / 移除的全局首点；请在列表选择首点并显式更新。"
            return
        }
        const collision = findNodeByKey(key)
        if (collision) {
            selectedAt = qn(collision.at)
            selectedPointKey = pointKey(collision)
            feedback = "此位置已有同类变化点；已选中它，请使用“更新选中点”或改选新位置。"
            return
        }
        let operation, value, denom = 0
        if (kind === "tempo") {
            value = Number(bpmText)
            operation = { op: "tempo.point.add", at: atValue, bpm: value }
        } else {
            value = Number(numeratorText); denom = Number(denominator)
            operation = { op: "time_signature.point.add", at: atValue, numerator: value, denominator: denom }
        }
        submit([operation], "添加" + (kind === "tempo" ? "速度" : "拍号") + "变化点",
            { action: "add", kind: kind, at: at, key: key, value: value, denominator: denom })
    }
    function updateSelected() {
        if (!canEdit) { feedback = lockReason; return }
        syncDraftInputs()
        if (!selectedNode || selectedAt < 0) { feedback = "请先在列表选择要更新的变化点。"; return }
        if (!pointValueValid()) return
        const at = validatePosition()
        if (!Number.isFinite(at)) return
        const oldAt = selectedAt
        const oldKey = selectedPointKey
        const oldSource = selectedNode.at
        const oldRational = oldSource && typeof oldSource === "object"
            ? { numerator: Number(oldSource.numerator), denominator: Number(oldSource.denominator) }
            : rational(oldAt)
        const newRational = !selectedPositionEdited || Math.abs(at - oldAt) < 0.000000001
            ? oldRational : rational(at)
        if (!oldRational || !newRational) { feedback = "QN 太大，无法安全保存为精确有理数。"; return }
        const targetKey = keyForTime(newRational)
        const targetIsFirst = targetKey === "0/1"
        if (selectedIsFirst && !targetIsFirst) {
            feedback = "全局首点固定在 0 QN，不能移动；只可显式更新其值。"
            return
        }
        if (!selectedIsFirst && targetIsFirst) {
            feedback = "不能把变化点移入已存在的全局首点；请选中首点后显式更新。"
            return
        }
        const collision = findNodeByKey(targetKey)
        if (collision && pointKey(collision) !== oldKey) {
            selectedAt = qn(collision.at)
            selectedPointKey = pointKey(collision)
            feedback = "目标位置已有同类变化点；已选中冲突点，未合并或覆盖。"
            return
        }
        if (targetKey === oldKey) {
            const unchanged = kind === "tempo"
                ? Number(bpmText) === Number(selectedNode.bpm)
                : Number(numeratorText) === Number(selectedNode.numerator) &&
                    Number(denominator) === Number(selectedNode.denominator)
            if (unchanged) {
                confirmFirstUpdate = false
                feedback = "所选位置和值均未改变，无需提交。"
                return
            }
        }
        if (selectedIsFirst && !confirmFirstUpdate) {
            confirmFirstUpdate = true
            feedback = "首点控制全工程初始速度 / 拍号；请再次点击“确认更新首点”才会更改。"
            return
        }
        let value, denom = 0, removeOperation, addOperation
        if (kind === "tempo") {
            value = Number(bpmText)
            removeOperation = { op: "tempo.point.remove", at: oldRational }
            addOperation = { op: "tempo.point.add", at: newRational, bpm: value }
            if (targetKey === oldKey)
                submit([{ op: "tempo.point.update", at: oldRational, bpm: value }], "更新速度变化点",
                    { action: "update", kind: kind, at: at, key: targetKey, value: value, denominator: denom })
            else
                submit([removeOperation, addOperation], "移动并更新速度变化点",
                    { action: "update", kind: kind, at: at, key: targetKey, value: value, denominator: denom })
        } else {
            value = Number(numeratorText); denom = Number(denominator)
            removeOperation = { op: "time_signature.point.remove", at: oldRational }
            addOperation = { op: "time_signature.point.add", at: newRational, numerator: value, denominator: denom }
            if (targetKey === oldKey)
                submit([{ op: "time_signature.point.update", at: oldRational, numerator: value, denominator: denom }], "更新拍号变化点",
                    { action: "update", kind: kind, at: at, key: targetKey, value: value, denominator: denom })
            else
                submit([removeOperation, addOperation], "移动并更新拍号变化点",
                    { action: "update", kind: kind, at: at, key: targetKey, value: value, denominator: denom })
        }
        confirmFirstUpdate = false
    }
    function removeSelected() {
        if (!canEdit) { feedback = lockReason; return }
        if (!selectedNode || selectedAt < 0) { feedback = "请先在列表选择要移除的变化点。"; return }
        if (selectedIsFirst) { feedback = "0 QN 全局首点受保护，不能移除。"; return }
        const sourceAt = selectedNode.at
        const at = sourceAt && typeof sourceAt === "object"
            ? { numerator: Number(sourceAt.numerator), denominator: Number(sourceAt.denominator) }
            : rational(selectedAt)
        if (!at) { feedback = "所选 QN 无法安全保存为有理数。"; return }
        const operation = kind === "tempo"
            ? { op: "tempo.point.remove", at: at }
            : { op: "time_signature.point.remove", at: at }
        submit([operation], "移除" + (kind === "tempo" ? "速度" : "拍号") + "变化点",
            { action: "remove", kind: kind, at: selectedAt, key: selectedPointKey, value: 0, denominator: 0 })
    }
    function selectKind(nextKind) {
        if (nextKind === kind) return
        kind = nextKind
        clearSelection()
        defaultValueAt(inputQN())
        feedback = nextKind === "tempo" ? "速度图：首点为全工程初始速度，其余为独立变化点。" : "拍号图：首点为全工程初始拍号，其余为独立变化点。"
    }
    function resetForOpen() {
        contextProject = String(project.id || "")
        contextBranch = String(studio ? studio.branchName : "")
        contextRevision = String(studio ? studio.revisionId : "")
        contextEpoch = String(studio ? studio.projectEpoch : "")
        pending = null
        resetDraft()
    }

    onOpened: resetForOpen()
    onHostVisibleChanged: if (!hostVisible) { pending = null; submitTimer.stop(); close() }
    onVisibleChanged: if (!visible) { pending = null; submitTimer.stop() }

    Timer {
        id: contextSyncTimer
        interval: 40
        repeat: false
        onTriggered: root.syncContext()
    }
    Connections {
        target: root.studio
        function onProjectChanged() { contextSyncTimer.restart() }
        function onRevisionChanged() { contextSyncTimer.restart() }
        function onProjectEpochChanged() { contextSyncTimer.restart() }
        function onOperationFinished(ok, error) {
            if (!root.pending) return
            if (!ok) {
                Qt.callLater(root.syncContext)
                return
            }
            Qt.callLater(root.checkPending)
        }
    }
    Timer {
        id: submitTimer
        interval: 1800
        repeat: false
        onTriggered: {
            if (!root.pending) return
            if (root.expectedMatches(root.pending)) root.handleConfirmed(root.pending)
            else {
                root.pending = null
                root.feedback = "操作结果尚未反映到工程版本；未显示成功，请重新载入 / 检查工程状态。"
            }
        }
    }

    contentItem: Rectangle {
        id: panel
        radius: 8
        color: S.panel
        border.color: S.edge
        border.width: 1
        focus: true
        Keys.priority: Keys.BeforeItem
        Keys.onShortcutOverride: event => { if (root.visible) event.accepted = true }

        Column {
            anchors.fill: parent
            anchors.margins: 14
            spacing: 9
            Row {
                width: parent.width; height: 27; spacing: 8
                Ink {
                    width: parent.width - closeButton.width - 82; height: parent.height
                    text: "速度 / 拍号图"; color: S.ink; font.pixelSize: 16; font.weight: Font.DemiBold
                    verticalAlignment: Text.AlignVCenter
                }
                Ink {
                    width: 74; height: parent.height; text: "0 QN 首点保护"
                    color: S.amber; font.pixelSize: 10; verticalAlignment: Text.AlignVCenter
                    horizontalAlignment: Text.AlignRight
                }
                Pad {
                    id: closeButton; objectName: "tempoMap.close"
                    width: 56; height: 27; pixels: 11; label: "关闭"; flat: true
                    hint: "关闭编辑器；尚未提交的草稿将丢弃"
                    onClicked: root.close()
                }
            }
            Ink {
                width: parent.width; height: 27
                text: root.lockReason ? root.lockReason + "。" : "变化全局生效；添加不移动播放头。录音 / 独听期间仅查看。"
                color: root.lockReason ? S.amber : S.dim; font.pixelSize: 11
                verticalAlignment: Text.AlignVCenter; wrapMode: Text.WordWrap
            }
            Row {
                width: parent.width; height: 34; spacing: 7
                ComboBox {
                    id: typePicker; objectName: "tempoMap.type"
                    width: 105; height: 32; model: ["速度", "拍号"]
                    currentIndex: root.kind === "tempo" ? 0 : 1
                    enabled: root.available && !root.busy
                    onActivated: index => root.selectKind(index === 0 ? "tempo" : "meter")
                    contentItem: Ink { x: 8; width: parent.width - 28; height: parent.height; text: typePicker.displayText; color: S.ink; font.pixelSize: 12; verticalAlignment: Text.AlignVCenter }
                    indicator: Ink { x: parent.width - 20; width: 14; height: parent.height; text: "▾"; color: S.sub; font.pixelSize: 11; horizontalAlignment: Text.AlignHCenter; verticalAlignment: Text.AlignVCenter }
                    background: Rectangle { color: S.recess; border.color: S.line; radius: 4 }
                    delegate: ItemDelegate {
                        id: typeDelegate
                        required property var modelData
                        width: typePicker.width; height: 30
                        contentItem: Ink { text: typeDelegate.modelData; color: S.ink; font.pixelSize: 12; verticalAlignment: Text.AlignVCenter }
                        background: Rectangle { color: typeDelegate.highlighted ? S.hover : S.panel }
                    }
                }
                Ink { width: 44; height: parent.height; text: "位置"; color: S.sub; font.pixelSize: 11; verticalAlignment: Text.AlignVCenter; horizontalAlignment: Text.AlignRight }
                ComboBox {
                    id: positionPicker; objectName: "tempoMap.positionMode"
                    width: 86; height: 32; model: ["QN", "小节"]
                    currentIndex: root.positionMode === "qn" ? 0 : 1
                    enabled: root.available && !root.busy
                    onActivated: index => root.setPositionMode(index === 0 ? "qn" : "bar")
                    contentItem: Ink { x: 8; width: parent.width - 28; height: parent.height; text: positionPicker.displayText; color: S.ink; font.pixelSize: 12; verticalAlignment: Text.AlignVCenter }
                    indicator: Ink { x: parent.width - 20; width: 14; height: parent.height; text: "▾"; color: S.sub; font.pixelSize: 11; horizontalAlignment: Text.AlignHCenter; verticalAlignment: Text.AlignVCenter }
                    background: Rectangle { color: S.recess; border.color: S.line; radius: 4 }
                    delegate: ItemDelegate {
                        id: positionDelegate
                        required property var modelData
                        width: positionPicker.width; height: 30
                        contentItem: Ink { text: positionDelegate.modelData; color: S.ink; font.pixelSize: 12; verticalAlignment: Text.AlignVCenter }
                        background: Rectangle { color: positionDelegate.highlighted ? S.hover : S.panel }
                    }
                }
                Entry {
                    id: positionField; objectName: "tempoMap.position"
                    width: 122; height: 32; numeric: true; pixels: 13
                    value: root.positionText; display: root.positionText
                    hint: root.positionMode === "qn" ? "输入四分音符 QN；新位置精确到 0.000001 QN；按 Enter 确认" : "输入从第 1 小节开始的小节位置；提交精确到 0.000001 QN；按 Enter 确认"
                    enabled: root.canEdit
                    onCommit: text => { root.positionText = text; root.selectedPositionEdited = true; root.confirmFirstUpdate = false }
                }
                Item { width: 1; height: 1 }
            }
            Row {
                width: parent.width; height: 34; spacing: 7
                Loader {
                    width: parent.width; height: 34
                    sourceComponent: root.kind === "tempo" ? tempoValueEditor : meterValueEditor
                }
            }
            Row {
                width: parent.width; height: 31; spacing: 7
                Pad {
                    objectName: "tempoMap.add"; width: 112; height: 30; label: "在此位置添加"
                    pixels: 11; checked: true; accent: S.amber; enabled: root.canEdit
                    takeFocusOnPress: false
                    hint: "输入后按 Enter，或保持字段焦点直接添加；不覆盖已有节点或全局首点"
                    onClicked: root.addPoint()
                }
                Pad {
                    objectName: "tempoMap.update"; width: 116; height: 30
                    label: root.selectedIsFirst && root.confirmFirstUpdate ? "确认更新首点" : "更新选中点"
                    pixels: 11; accent: root.selectedIsFirst ? S.amber : S.lilac
                    enabled: root.canEdit && !!root.selectedNode
                    hint: root.selectedIsFirst ? "全局首点更新需要连续确认两次" : "更新所选节点；改位置时以单个 Session 批次移动"
                    takeFocusOnPress: false
                    onClicked: root.updateSelected()
                }
                Pad {
                    objectName: "tempoMap.remove"; width: 94; height: 30; label: "移除选中点"
                    pixels: 11; tint: S.red; enabled: root.canEdit && !!root.selectedNode && !root.selectedIsFirst
                    hint: root.selectedIsFirst ? "0 QN 全局首点不可移除" : "移除一个所选变化点，不影响其他节点"
                    onClicked: root.removeSelected()
                }
                Item { width: 1; height: 1 }
            }
            Rectangle { width: parent.width; height: 1; color: S.line }
            Row {
                width: parent.width; height: 22; spacing: 8
                Ink { width: parent.width - 120; height: parent.height; text: root.kind === "tempo" ? "速度变化点" : "拍号变化点"; color: S.sub; font.pixelSize: 11; verticalAlignment: Text.AlignVCenter }
                Ink { width: 112; height: parent.height; text: root.selectedNode ? "已选择 " + root.formatPointPosition(root.selectedNode) : "可点选并重新编辑"; color: S.dim; font.pixelSize: 10; horizontalAlignment: Text.AlignRight; verticalAlignment: Text.AlignVCenter; elide: Text.ElideRight }
            }
            ListView {
                id: nodeList; objectName: "tempoMap.nodes"
                width: parent.width; height: 167; clip: true; spacing: 2
                model: root.nodes
                delegate: Rectangle {
                    id: nodeRow
                    required property var modelData
                    required property int index
                    objectName: "tempoMap.node." + root.kind + "." + index
                    activeFocusOnTab: true
                    width: nodeList.width; height: 30; radius: 3
                    readonly property real atQN: root.qn(modelData.at)
                    readonly property bool chosen: root.pointKey(modelData) === root.selectedPointKey
                    color: chosen ? "#34302a" : (index % 2 ? S.recess : "#202329")
                    border.width: chosen || activeFocus ? 1 : 0
                    border.color: chosen ? S.amber : activeFocus ? S.lilac : S.line
                    Row {
                        anchors.fill: parent; anchors.leftMargin: 9; anchors.rightMargin: 8; spacing: 8
                        Ink {
                            width: parent.width * 0.36; height: parent.height
                            text: root.pointKey(nodeRow.modelData) === "0/1" ? "首点 · 全局 · 0 QN" : "QN " + root.formatPointPosition(nodeRow.modelData)
                            color: root.pointKey(nodeRow.modelData) === "0/1" ? S.amber : S.sub; font.pixelSize: 11
                            numeric: true; verticalAlignment: Text.AlignVCenter; elide: Text.ElideRight
                        }
                        Ink {
                            width: parent.width * 0.42; height: parent.height
                            text: root.kind === "tempo" ? Number(nodeRow.modelData.bpm).toFixed(2) + " BPM" : Number(nodeRow.modelData.numerator) + "/" + Number(nodeRow.modelData.denominator)
                            color: nodeRow.chosen ? S.ink : S.sub; font.pixelSize: 11; numeric: true
                            verticalAlignment: Text.AlignVCenter
                        }
                        Ink {
                            width: parent.width * 0.20; height: parent.height
                            text: nodeRow.chosen ? "已选" : (root.pointKey(nodeRow.modelData) === "0/1" ? "不可移除" : "选择")
                            color: nodeRow.chosen ? S.amber : S.dim; font.pixelSize: 10
                            horizontalAlignment: Text.AlignRight; verticalAlignment: Text.AlignVCenter
                        }
                    }
                    Keys.onReturnPressed: root.selectNode(nodeRow.modelData)
                    Keys.onEnterPressed: root.selectNode(nodeRow.modelData)
                    Keys.onSpacePressed: event => { root.selectNode(nodeRow.modelData); event.accepted = true }
                    MouseArea {
                        anchors.fill: parent; cursorShape: Qt.PointingHandCursor
                        onClicked: root.selectNode(nodeRow.modelData)
                    }
                    Accessible.role: Accessible.ListItem
                    Accessible.name: (root.kind === "tempo" ? "速度" : "拍号") + "点 " + root.formatPointPosition(nodeRow.modelData)
                    Accessible.onPressAction: root.selectNode(nodeRow.modelData)
                }
                ScrollBar.vertical: ScrollBar { policy: ScrollBar.AsNeeded }
            }
            Ink {
                width: parent.width; height: 27
                text: root.feedback
                color: root.feedback.includes("失败") || root.feedback.includes("无效") || root.feedback.includes("不能") || root.feedback.includes("已存在") || root.feedback.includes("超出") || root.feedback.includes("未确认") ? S.red : S.dim
                font.pixelSize: 10; wrapMode: Text.WordWrap; elide: Text.ElideRight
            }
        }
    }

    function formatPointPosition(point) {
        const at = qn(point.at)
        const rationalAt = point.at
        if (rationalAt && typeof rationalAt === "object")
            return String(rationalAt.numerator) + "/" + String(rationalAt.denominator) + " QN"
        return fmtNumber(at, 6) + " QN"
    }

    Component {
        id: tempoValueEditor
        Row {
            spacing: 7
            Ink { width: 115; height: 34; text: "速度 BPM"; color: S.sub; font.pixelSize: 11; verticalAlignment: Text.AlignVCenter; horizontalAlignment: Text.AlignRight }
            Entry {
                objectName: "tempoMap.value"; width: 122; height: 32; numeric: true; pixels: 13
                value: root.bpmText; display: root.bpmText; hint: "速度范围 10–1000 BPM；按 Enter 确认"
                enabled: root.canEdit
                onCommit: text => { root.bpmText = text; root.confirmFirstUpdate = false }
            }
            Ink { width: 260; height: 34; text: "可独立添加多个速度点；全局 BPM 单独显示在传输栏。"; color: S.dim; font.pixelSize: 10; verticalAlignment: Text.AlignVCenter; elide: Text.ElideRight }
        }
    }
    Component {
        id: meterValueEditor
        Row {
            spacing: 7
            Ink { width: 115; height: 34; text: "拍号 分子 / 分母"; color: S.sub; font.pixelSize: 11; verticalAlignment: Text.AlignVCenter; horizontalAlignment: Text.AlignRight }
            Entry {
                objectName: "tempoMap.value"; width: 74; height: 32; numeric: true; pixels: 13
                value: root.numeratorText; display: root.numeratorText; hint: "拍号分子 1–255；按 Enter 确认"
                enabled: root.canEdit
                onCommit: text => { root.numeratorText = text; root.confirmFirstUpdate = false }
            }
            ComboBox {
                objectName: "tempoMap.denominator"
                width: 84; height: 32
                model: [1, 2, 4, 8, 16, 32, 64, 128, 256]
                currentIndex: Math.max(0, model.indexOf(root.denominator))
                enabled: root.canEdit
                onActivated: index => { root.denominator = Number(model[index]); root.confirmFirstUpdate = false }
                contentItem: Ink { x: 8; width: parent.width - 28; height: parent.height; text: "／" + denominatorPicker.displayText; color: S.ink; font.pixelSize: 12; verticalAlignment: Text.AlignVCenter }
                indicator: Ink { id: denominatorPickerIndicator; x: parent.width - 20; width: 14; height: parent.height; text: "▾"; color: S.sub; font.pixelSize: 11; horizontalAlignment: Text.AlignHCenter; verticalAlignment: Text.AlignVCenter }
                background: Rectangle { color: S.recess; border.color: S.line; radius: 4 }
                delegate: ItemDelegate {
                    id: denominatorDelegate
                    required property var modelData
                    width: 84; height: 27
                    contentItem: Ink { text: "／" + denominatorDelegate.modelData; color: S.ink; font.pixelSize: 12; verticalAlignment: Text.AlignVCenter }
                    background: Rectangle { color: denominatorDelegate.highlighted ? S.hover : S.panel }
                }
                id: denominatorPicker
            }
            Ink { width: 205; height: 34; text: "拍号点建立新的小节起点。"; color: S.dim; font.pixelSize: 10; verticalAlignment: Text.AlignVCenter; elide: Text.ElideRight }
        }
    }
}