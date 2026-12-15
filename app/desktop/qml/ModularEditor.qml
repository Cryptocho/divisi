pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import "Style.js" as S

Rectangle {
    id: root
    objectName: 'modular.editor'
    required property var studio
    required property var track
    required property var device
    required property color accent
    required property real densityScale
    property bool readOnly: false
    property var draft: null
    property var basePatch: null
    property var applyingPatch: null
    property string applyRequestId: ''
    property bool applyAccepted: false
    property string errorText: ''
    property bool applying: false
    property var sourceSelection: null
    property var inputTargets: []
    property var dragInputTarget: null
    property bool pointerWireActive: false
    property var pointerStart: Qt.point(0,0)
    property var pointerEnd: Qt.point(0,0)
    property var pointerSceneEnd: Qt.point(0,0)
    readonly property int selectedSourceNodeId: sourceSelection ? Number(sourceSelection.nodeId) : 0
    readonly property int selectedSourcePortIndex: sourceSelection ? Number(sourceSelection.portIndex) : -1
    property string baseProjectId: ''
    property string baseBranch: ''
    property string baseRevision: ''
    property string baseDeviceId: ''
    property var baseEpoch: 0
    readonly property var nodeCatalog: studio?.modularNodeCatalog || ({})
    readonly property var levelSpec: (studio?.deviceCatalog?.modular || []).find(p => p.key === 'level') || null
    readonly property var committedPatch: device?.modular_patch || null
    readonly property bool dirty: !!draft && !canonicalPatchEqual(draft,basePatch)
    readonly property string stateCode: !dirty ? 'committed' : applying ? 'applying'
        : identityMatches() ? 'draft' : 'stale'
    readonly property bool stale: dirty && !identityMatches()
    readonly property int nodeCount: draft?.nodes?.length || 0
    readonly property int connectionCount: draft?.connections?.length || 0
    readonly property real uiScale: S.clamp(Number(densityScale) || 1,0.9,1.35)
    readonly property int portRowHeight: Math.round(25 * uiScale)
    readonly property int parameterRowHeight: Math.round(40 * uiScale)
    color: 'transparent'

    function clone(value) { return JSON.parse(JSON.stringify(value)) }
    function canonicalObject(value) {
        if (Array.isArray(value)) return value.map(canonicalObject)
        if (value && typeof value === 'object') {
            const result = {}
            for (const key of Object.keys(value).sort()) result[key] = canonicalObject(value[key])
            return result
        }
        return value
    }
    function canonicalNode(node) {
        if (!node || typeof node !== 'object' || Array.isArray(node)) return canonicalObject(node)
        const result = {}
        for (const key of Object.keys(node).sort()) {
            if (key === 'parameters' && node.parameters && typeof node.parameters === 'object' &&
                !Array.isArray(node.parameters)) {
                const parameters = {}
                const specs = nodeSpec(node.kind).parameters || []
                for (const parameterKey of Object.keys(node.parameters).sort()) {
                    const value = node.parameters[parameterKey]
                    const known = specs.some(spec => spec.key === parameterKey)
                    parameters[parameterKey] = known && typeof value === 'number' && Number.isFinite(value)
                        ? Math.fround(value) : canonicalObject(value)
                }
                result[key] = parameters
            } else result[key] = canonicalObject(node[key])
        }
        return result
    }
    function compareCanonicalValue(left, right) {
        if (typeof left === 'number' && typeof right === 'number' &&
            Number.isFinite(left) && Number.isFinite(right))
            return left < right ? -1 : left > right ? 1 : 0
        const a = typeof left + ':' + JSON.stringify(left)
        const b = typeof right + ':' + JSON.stringify(right)
        return a < b ? -1 : a > b ? 1 : 0
    }
    function compareCanonicalNodes(left, right) {
        const order = compareCanonicalValue(left?.id,right?.id)
        if (order) return order
        const a = JSON.stringify(canonicalNode(left)), b = JSON.stringify(canonicalNode(right))
        return a < b ? -1 : a > b ? 1 : 0
    }
    function compareCanonicalConnections(left, right) {
        for (const key of ['source','source_port','destination','destination_port']) {
            const order = compareCanonicalValue(left?.[key],right?.[key])
            if (order) return order
        }
        const a = JSON.stringify(canonicalObject(left)), b = JSON.stringify(canonicalObject(right))
        return a < b ? -1 : a > b ? 1 : 0
    }
    function canonicalPatch(value) {
        if (!value || typeof value !== 'object' || Array.isArray(value)) return canonicalObject(value)
        const result = {}
        for (const key of Object.keys(value).sort()) {
            if (key === 'nodes' && Array.isArray(value.nodes))
                result[key] = value.nodes.map(canonicalNode).sort(compareCanonicalNodes)
            else if (key === 'connections' && Array.isArray(value.connections))
                result[key] = value.connections.map(canonicalObject).sort(compareCanonicalConnections)
            else result[key] = canonicalObject(value[key])
        }
        return result
    }
    function canonicalPatchText(value) { return JSON.stringify(canonicalPatch(value)) }
    function canonicalPatchEqual(left,right) { return canonicalPatchText(left) === canonicalPatchText(right) }
    function canonicalDraftText() { return canonicalPatchText(draft) }
    function applyingPatchComparison() {
        return canonicalPatchText(applyingPatch) + ' <> ' + canonicalPatchText(committedPatch)
    }
    function emptyPatch() { return {version:1,nodes:[],connections:[]} }
    function nodeKindName(kind) {
        return ({oscillator:'振荡器',envelope:'包络',filter:'滤波器',mixer:'混音器',vca:'放大器',output:'输出'})[kind] || kind
    }
    function parameterName(key) {
        return ({'osc.waveform':'波形','osc.level':'输出电平','osc.octave':'八度偏移',
            'osc.detune_cents':'失谐','osc.fm_depth_hz':'FM 深度','env.attack_ms':'起音',
            'env.decay_ms':'衰减','env.sustain':'保持','env.release_ms':'释音',
            'filter.cutoff_hz':'截止频率','filter.q':'共振 Q','filter.envelope_octaves':'包络深度',
            'mix.input_a':'输入 A 电平','mix.input_b':'输入 B 电平','vca.amount':'放大量','out.level':'输出电平'})[key] || key
    }
    function nodeSpec(kind) { return nodeCatalog[kind] || ({inputs:[],outputs:[],parameters:[]}) }
    function nodeById(id, graph) { return (graph || draft)?.nodes?.find(n => Number(n.id) === Number(id)) || null }
    function portSpec(node, direction, index) {
        if (!node) return null
        const ports = nodeSpec(node.kind)[direction] || []
        return ports.find(p => Number(p.index) === Number(index)) || null
    }
    function registerInputPort(port) {
        if (port && !inputTargets.includes(port)) inputTargets = inputTargets.concat([port])
    }
    function unregisterInputPort(port) {
        inputTargets = inputTargets.filter(item => item !== port)
        if (dragInputTarget === port) dragInputTarget = null
    }
    function clippedAncestorsContain(item, sceneX, sceneY) {
        let ancestor = item
        while (ancestor) {
            if (ancestor.clip) {
                const a = ancestor.mapToItem(null,0,0)
                const b = ancestor.mapToItem(null,ancestor.width,ancestor.height)
                const left = Math.min(a.x,b.x), right = Math.max(a.x,b.x)
                const top = Math.min(a.y,b.y), bottom = Math.max(a.y,b.y)
                if (sceneX < left || sceneX >= right || sceneY < top || sceneY >= bottom) return false
            }
            ancestor = ancestor.parent
        }
        return true
    }
    function inputPortAtScene(sceneX,sceneY) {
        for (const port of inputTargets) {
            if (!port || !port.visible || !port.enabled || port.width <= 0 || port.height <= 0) continue
            if (!clippedAncestorsContain(port,sceneX,sceneY)) continue
            const topLeft = port.mapToItem(null,0,0)
            const bottomRight = port.mapToItem(null,port.width,port.height)
            if (sceneX >= topLeft.x && sceneX < bottomRight.x &&
                sceneY >= topLeft.y && sceneY < bottomRight.y) return port
        }
        return null
    }
    function valueFor(node, spec) {
        return Number(node?.parameters?.[spec?.key] ?? spec?.defaultValue ?? 0)
    }
    function currentValue(nodeId, key) {
        const node = nodeById(nodeId, draft)
        const spec = (nodeSpec(node?.kind).parameters || []).find(p => p.key === key)
        return spec ? valueFor(node, spec) : 0
    }
    function committedValue(nodeId, key) {
        const node = nodeById(nodeId, committedPatch)
        const spec = (nodeSpec(node?.kind).parameters || []).find(p => p.key === key)
        return spec ? valueFor(node, spec) : 0
    }
    function committedText(nodeId, key) {
        const node = nodeById(nodeId, committedPatch)
        const spec = (nodeSpec(node?.kind).parameters || []).find(p => p.key === key)
        return spec ? S.fmt(valueFor(node, spec), spec.unit) : '—'
    }
    function captureIdentity() {
        baseProjectId = String(studio?.project?.id || '')
        baseBranch = String(studio?.branchName || '')
        baseRevision = String(studio?.revisionId || '')
        baseDeviceId = String(device?.id || '')
        baseEpoch = studio?.projectEpoch ?? 0
    }
    function identityMatches() {
        return !!studio && !!device && !!baseRevision &&
            baseProjectId === String(studio.project?.id || '') &&
            baseBranch === String(studio.branchName || '') &&
            baseRevision === String(studio.revisionId || '') &&
            Number(baseEpoch) === Number(studio.projectEpoch ?? 0) &&
            baseDeviceId === String(device.id || '') &&
            (studio.project?.devices || []).some(d => d.id === baseDeviceId && d.kind === 'modular')
    }
    function resetFromCommitted() {
        applying = false
        applyAccepted = false
        applyingPatch = null
        applyRequestId = ''
        sourceSelection = null
        pointerWireActive = false
        dragInputTarget = null
        errorText = ''
        const raw = committedPatch
        draft = null
        basePatch = raw ? clone(raw) : null
        draft = raw ? clone(raw) : null
        captureIdentity()
        if (!raw) errorText = '模块化补丁缺失；请重新创建此设备后再编辑。'
    }
    function refreshGuard() {
        if (applying) return
        if (dirty && !identityMatches()) {
            if (!errorText) errorText = '工程版本已变化；此草稿已过期，请丢弃后从当前设备重新编辑。'
        } else if (!dirty) resetFromCommitted()
    }
    function applyIdentityMatches() {
        return !!studio && !!device &&
            baseProjectId === String(studio.project?.id || '') &&
            baseBranch === String(studio.branchName || '') &&
            Number(baseEpoch) === Number(studio.projectEpoch ?? 0) &&
            baseDeviceId === String(device.id || '') &&
            (studio.project?.devices || []).some(d => d.id === baseDeviceId && d.kind === 'modular')
    }
    function applyingPatchMatches() {
        return applyingPatch !== null && applyIdentityMatches() &&
            canonicalPatchEqual(committedPatch,applyingPatch)
    }
    function completeApplyIfReady() {
        if (!applying || !applyAccepted) return
        if (!applyIdentityMatches()) {
            applying = false
            applyAccepted = false
            applyingPatch = null
            applyRequestId = ''
            setError('补丁提交时工程、分支或设备已切换；请重新检查当前设备。')
        } else if (applyingPatchMatches()) resetFromCommitted()
    }
    function setError(text) { errorText = String(text || '') }
    function setNodeParameter(nodeId, key, value, spec) {
        if (readOnly || stale || applying || !Number.isFinite(Number(value))) return false
        const numeric = Number(value)
        if (numeric < Number(spec.min) || numeric > Number(spec.max)) {
            setError('数值超出范围：' + S.fmt(Number(spec.min), spec.unit) + ' – ' + S.fmt(Number(spec.max), spec.unit))
            return false
        }
        const next = clone(draft || emptyPatch())
        const node = next.nodes.find(n => Number(n.id) === Number(nodeId))
        if (!node) return false
        node.parameters = Object.assign({}, node.parameters || {})
        node.parameters[key] = numeric
        draft = next
        errorText = ''
        return true
    }
    function addNode(kind) {
        if (readOnly || stale || applying || nodeCount >= 16) return
        const info = nodeSpec(kind)
        if (!info.name) { setError('模块参数目录尚未就绪'); return }
        const next = clone(draft || emptyPatch())
        let id = 1
        for (const node of next.nodes) id = Math.max(id, Number(node.id) + 1)
        const parameters = {}
        for (const spec of info.parameters || []) parameters[spec.key] = Number(spec.defaultValue)
        next.nodes.push({id:id,kind:kind,parameters:parameters})
        draft = next
        sourceSelection = null
        errorText = ''
        addMenu.close()
    }
    function removeNode(nodeId) {
        if (readOnly || stale || applying) return
        const next = clone(draft)
        next.nodes = next.nodes.filter(n => Number(n.id) !== Number(nodeId))
        next.connections = next.connections.filter(c =>
            Number(c.source) !== Number(nodeId) && Number(c.destination) !== Number(nodeId))
        draft = next
        sourceSelection = null
        errorText = ''
    }
    function beginWire(nodeId, portIndex) {
        if (readOnly || stale || applying) return
        const node = nodeById(nodeId, draft)
        const port = portSpec(node, 'outputs', portIndex)
        if (!node || !port) {
            sourceSelection = null
            setError('无效输出端口：节点或端口目录中不存在此输出。')
            return
        }
        sourceSelection = {nodeId:Number(nodeId),portIndex:Number(portIndex),type:String(port.type)}
        errorText = ''
    }
    function canConnect(sourceId, sourcePort, destinationId, destinationPort) {
        const source = nodeById(sourceId, draft)
        const destination = nodeById(destinationId, draft)
        const from = portSpec(source, 'outputs', sourcePort)
        const to = portSpec(destination, 'inputs', destinationPort)
        return !!from && !!to && String(from.type) === String(to.type)
    }
    function beginPointerWire(output, sceneX, sceneY) {
        if (!output || readOnly || stale || applying) return
        beginWire(output.nodeId,output.portIndex)
        if (!sourceSelection) return
        pointerWireActive = true
        dragInputTarget = null
        pointerStart = output.mapToItem(root,output.width / 2,output.height / 2)
        updatePointerWire(sceneX,sceneY)
    }
    function updatePointerWire(sceneX, sceneY) {
        if (!pointerWireActive || !Number.isFinite(sceneX) || !Number.isFinite(sceneY)) return
        pointerSceneEnd = Qt.point(sceneX,sceneY)
        pointerEnd = root.mapFromItem(null,sceneX,sceneY)
        const target = inputPortAtScene(sceneX,sceneY)
        dragInputTarget = target
        if (!target) {
            if (errorText.startsWith('端口类型不匹配') || errorText.startsWith('模块不能连接到自身')) errorText = ''
            return
        }
        const from = portSpec(nodeById(sourceSelection?.nodeId,draft),'outputs',sourceSelection?.portIndex)
        const to = portSpec(nodeById(target.nodeId,draft),'inputs',target.portIndex)
        if (!from || !to) setError('无效端口；请重新选择有效的模块端口。')
        else if (String(from.type) !== String(to.type))
            setError('端口类型不匹配：' + from.type + ' → ' + to.type + '。未更改连线。')
        else if (Number(sourceSelection.nodeId) === Number(target.nodeId))
            setError('模块不能连接到自身；未更改连线。')
        else if (errorText.startsWith('端口类型不匹配') || errorText.startsWith('模块不能连接到自身'))
            errorText = ''
    }
    function finishPointerWire() {
        if (!pointerWireActive) return
        const source = sourceSelection
        const target = inputPortAtScene(pointerSceneEnd.x,pointerSceneEnd.y)
        dragInputTarget = target
        pointerWireActive = false
        dragInputTarget = null
        if (source && target)
            connectPorts(source.nodeId,source.portIndex,target.nodeId,target.portIndex)
        else if (source) {
            sourceSelection = null
            setError('请将输出拖到可见的输入端口并松开；未更改连线。')
        }
    }
    function connectPorts(sourceId, sourcePort, destinationId, destinationPort) {
        if (readOnly || stale || applying) return false
        const source = nodeById(sourceId, draft)
        const destination = nodeById(destinationId, draft)
        const from = portSpec(source, 'outputs', sourcePort)
        const to = portSpec(destination, 'inputs', destinationPort)
        if (!from || !to) { setError('无效端口；请重新选择有效的模块端口。'); return false }
        if (String(from.type) !== String(to.type)) {
            setError('端口类型不匹配：' + from.type + ' → ' + to.type + '。未更改连线。')
            sourceSelection = null
            return false
        }
        if (Number(sourceId) === Number(destinationId)) {
            setError('模块不能连接到自身；未更改连线。')
            sourceSelection = null
            return false
        }
        const next = clone(draft)
        next.connections = next.connections.filter(c =>
            !(Number(c.destination) === Number(destinationId) && Number(c.destination_port) === Number(destinationPort)))
        next.connections.push({source:Number(sourceId),source_port:Number(sourcePort),
            destination:Number(destinationId),destination_port:Number(destinationPort)})
        draft = next
        sourceSelection = null
        errorText = ''
        return true
    }
    function connectSelected(destinationId, destinationPort) {
        if (!sourceSelection) { setError('先选择一个输出端口，再选择目标输入端口。'); return false }
        return connectPorts(sourceSelection.nodeId,sourceSelection.portIndex,destinationId,destinationPort)
    }
    function removeConnection(index) {
        if (readOnly || stale || applying) return
        const next = clone(draft)
        next.connections.splice(index,1)
        draft = next
        errorText = ''
    }
    function pathLabel(connection) {
        const source = nodeById(connection.source,draft)
        const destination = nodeById(connection.destination,draft)
        const from = portSpec(source,'outputs',connection.source_port)
        const to = portSpec(destination,'inputs',connection.destination_port)
        return '#' + connection.source + ' ' + nodeKindName(source?.kind || '未知') + ' · ' + (from?.name || '?') +
            '  →  #' + connection.destination + ' ' + nodeKindName(destination?.kind || '未知') + ' · ' + (to?.name || '?')
    }
    function pathType(connection) {
        return portSpec(nodeById(connection.source,draft),'outputs',connection.source_port)?.type || 'unknown'
    }
    function hasConnection(destinationId, destinationPort) {
        return (draft?.connections || []).some(c => Number(c.destination) === Number(destinationId) &&
            Number(c.destination_port) === Number(destinationPort))
    }
    function loadPreset(name) {
        if (readOnly || stale || applying) return
        const values = name === 'Velvet Twin Saw'
            ? [[1,'osc.level',0.52],[2,'osc.level',0.42],[2,'osc.detune_cents',8],[4,'filter.cutoff_hz',11000],[4,'filter.q',0.85],[7,'out.level',0.72]]
            : name === 'Glass FM'
            ? [[1,'osc.waveform',0],[2,'osc.waveform',0],[2,'osc.fm_depth_hz',480],[3,'env.attack_ms',1],[3,'env.decay_ms',500],[3,'env.sustain',0.2],[3,'env.release_ms',1200],[4,'filter.cutoff_hz',15500],[7,'out.level',0.55]]
            : [[1,'osc.waveform',0],[1,'osc.level',0.9],[2,'osc.waveform',2],[2,'osc.octave',-1],[2,'osc.level',0.36],[5,'mix.input_a',1.2],[5,'mix.input_b',0.35],[4,'filter.cutoff_hz',420],[4,'filter.q',0.8],[3,'env.release_ms',190],[7,'out.level',0.75]]
        const next = clone(draft || emptyPatch())
        let changed = false
        for (const entry of values) {
            const node = next.nodes.find(n => Number(n.id) === entry[0])
            const spec = node ? (nodeSpec(node.kind).parameters || []).find(p => p.key === entry[1]) : null
            if (!node || !spec || entry[2] < spec.min || entry[2] > spec.max) continue
            node.parameters = Object.assign({},node.parameters || {})
            node.parameters[entry[1]] = entry[2]
            changed = true
        }
        if (!changed) { setError('此预设适用于标准模块结构；当前图中没有可调整的对应模块。'); return }
        draft = next
        errorText = ''
    }
    function applyDraft() {
        if (readOnly || applying || !dirty) return
        if (!identityMatches()) { setError('工程版本已变化；草稿不会自动重基。请丢弃后重新编辑。'); return }
        applyingPatch = clone(draft)
        applyAccepted = false
        applying = true
        errorText = ''
        applyRequestId = studio.dispatchBatchWithId(
            [{op:'modular.patch.set',device_id:baseDeviceId,patch:clone(applyingPatch)}],
            '编辑模块合成补丁',baseRevision,baseBranch)
    }
    function discardDraft() { resetFromCommitted() }
    function acceptApplyResult(requestId, ok, error) {
        if (!applying || String(requestId) !== applyRequestId) return false
        if (!ok) {
            applying = false
            applyAccepted = false
            applyingPatch = null
            applyRequestId = ''
            setError(error || '补丁编译或提交失败；原设备补丁保持不变。')
            return true
        }
        applyAccepted = true
        completeApplyIfReady()
        return true
    }
    function expireApply(requestId) {
        if (!applying || String(requestId) !== applyRequestId) return false
        applying = false
        applyAccepted = false
        applyingPatch = null
        applyRequestId = ''
        setError('补丁提交超时；草稿仍保留，可重试或丢弃。')
        return true
    }
    function onProjectUpdated() {
        if (applying) {
            if (!applyIdentityMatches()) {
                if (applyAccepted) completeApplyIfReady()
                return
            }
            if (applyingPatchMatches()) {
                completeApplyIfReady()
                return
            }
            if (applyAccepted) {
                applying = false
                applyAccepted = false
                applyingPatch = null
                applyRequestId = ''
                setError('提交已返回成功，但当前设备补丁与草稿不同；草稿已过期。')
            }
            return
        }
        if (!dirty) resetFromCommitted()
        else if (!identityMatches())
            setError('工程版本已变化；当前草稿已过期，尚未写入工程。')
    }
    Component.onCompleted: resetFromCommitted()
    onDeviceChanged: {
        if (applying) completeApplyIfReady()
        else if (!dirty) resetFromCommitted()
        else refreshGuard()
    }

    Connections {
        target: root.studio
        function onProjectChanged() { root.onProjectUpdated() }
        function onRevisionChanged() { root.refreshGuard() }
        function onProjectEpochChanged() { root.refreshGuard() }
        function onOperationFinishedFor(requestId,ok,error) {
            root.acceptApplyResult(requestId,ok,error)
        }
    }
    Timer {
        objectName: 'modular.applyTimeout'
        interval: 30000
        running: root.applying
        repeat: false
        onTriggered: root.expireApply(root.applyRequestId)
    }

    Row {
        id: toolbar
        x: 8; y: 4; width: parent.width - 16; height: 30; spacing: 4
        Ink { width: Math.max(96,parent.width - 391); height: parent.height; text: '模块图' ; color: S.sub; font.pixelSize: 12 }
        Pad {
            objectName: 'modular.preset:Velvet Twin Saw'
            width: 99; height: 26; flat: true; pixels: 10; label: 'Velvet Twin Saw'
            hint: '温暖双锯齿 · 载入草稿，不会自动提交'
            enabled: !root.readOnly && !root.stale && !root.applying
            onClicked: root.loadPreset('Velvet Twin Saw')
        }
        Pad {
            objectName: 'modular.preset:Glass FM'
            width: 74; height: 26; flat: true; pixels: 10; label: 'Glass FM'
            hint: '清亮 FM 铃音 · 载入草稿，不会自动提交'
            enabled: !root.readOnly && !root.stale && !root.applying
            onClicked: root.loadPreset('Glass FM')
        }
        Pad {
            objectName: 'modular.preset:Sub Pulse'
            width: 76; height: 26; flat: true; pixels: 10; label: 'Sub Pulse'
            hint: '居中低频脉冲 · 载入草稿，不会自动提交'
            enabled: !root.readOnly && !root.stale && !root.applying
            onClicked: root.loadPreset('Sub Pulse')
        }
        Pad {
            objectName: 'modular.addNode'; icon: 'plus'; label: '模块'; width: 70; height: 26
            hint: '添加一个模块节点'
            enabled: !root.readOnly && !root.stale && !root.applying && root.nodeCount < 16
            onClicked: addMenu.open()
        }
    }
    DockPopup {
        id: addMenu
        x: Math.max(8,root.width - width - 8); y: 34; width: 194
        height: Math.min(232,root.nodeCatalog && Object.keys(root.nodeCatalog).length * 31 + 12)
        padding: 5; margins: 8; focus: true
        background: Rectangle { color: S.panel; border.color: S.line; radius: 5 }
        contentItem: ListView {
            model: ['oscillator','envelope','filter','mixer','vca','output']
            clip: true; spacing: 1
            delegate: Pad {
                required property string modelData
                width: ListView.view.width - 6; height: 29; flat: true; alignLeft: true
                objectName: 'modular.add:' + modelData
                enabled: !!root.nodeCatalog[modelData]
                label: root.nodeKindName(modelData)
                hint: '添加 ' + modelData + ' 节点'
                onClicked: root.addNode(modelData)
            }
        }
    }
    Row {
        id: statusRow
        x: 8; y: 36; width: parent.width - 16; height: 25; spacing: 7
        Ink {
            objectName: 'modular.draftState'
            width: 94; height: parent.height; color: stateCode === 'stale' ? S.red : stateCode === 'draft' ? S.amber : S.mint
            readonly property string stateCode: root.stateCode
            text: stateCode === 'stale' ? '版本已过期' : stateCode === 'draft' ? '有未提交改动'
                : stateCode === 'applying' ? '正在应用' : '已提交'
            font.pixelSize: 11
        }
        Ink {
            objectName: 'modular.wireHint'
            width: Math.max(82,parent.width - 278); height: parent.height; color: S.dim; font.pixelSize: 10
            text: root.readOnly ? '冻结来源 · 只读' : root.pointerWireActive
                ? '拖至同类型输入并松开'
                : root.sourceSelection ? '已选输出 #' + root.selectedSourceNodeId + ':' + root.selectedSourcePortIndex + ' · 请选择兼容输入'
                : '点击输出再点输入，或拖动端口连线'
            elide: Text.ElideRight
        }
        Pad {
            objectName: 'modular.discard'; width: 66; height: 23; flat: true; label: '丢弃'
            enabled: root.dirty && !root.applying
            onClicked: root.discardDraft()
        }
        Pad {
            objectName: 'modular.apply'; width: 75; height: 23; label: root.applying ? '编译中…' : '应用补丁'
            checked: true; solid: true; accent: S.amber
            enabled: root.dirty && !root.stale && !root.readOnly && !root.applying
            onClicked: root.applyDraft()
        }
    }
    Ink {
        objectName: 'modular.error'
        x: 8; y: 62; width: parent.width - 16; height: visible ? 28 : 0
        visible: !!root.errorText; text: root.errorText; color: S.red; font.pixelSize: 11
        elide: Text.ElideRight
        ToolTip.visible: hover.hovered && visible; ToolTip.text: text
        HoverHandler { id: hover }
    }
    Flickable {
        id: body
        objectName: 'modular.viewport'
        x: 8; y: 94; width: parent.width - 16
        height: Math.max(0,parent.height - y - 5)
        contentWidth: width; contentHeight: Math.max(height,bodyColumn.height + 8)
        clip: true; boundsBehavior: Flickable.StopAtBounds
        ScrollBar.vertical: ScrollBar { width: 7 }
        Column {
            id: bodyColumn
            width: body.width; spacing: 7
            Row {
                width: parent.width; spacing: 8
                Column {
                    id: modules
                    width: Math.max(280,Math.floor((parent.width - 8) * 0.60)); spacing: 5
                    Row {
                        width: parent.width; height: 22; spacing: 5
                        Ink { text: '模块节点'; color: S.sub; font.pixelSize: 12 }
                        Ink { objectName: 'modular.nodeCount'; readonly property int count: root.nodeCount; text: count + ' / 16'; color: S.dim; font.pixelSize: 10; numeric: true }
                    }
                    Repeater {
                        model: root.draft?.nodes || []
                        delegate: Rectangle {
                            id: nodeCard
                            required property var modelData
                            readonly property var info: root.nodeSpec(modelData.kind)
                            readonly property string title: '#' + modelData.id + '  ' + root.nodeKindName(modelData.kind)
                            readonly property int portHeight: ((info.inputs || []).length + (info.outputs || []).length) * root.portRowHeight
                            readonly property int parameterHeight: (info.parameters || []).length * root.parameterRowHeight
                            objectName: 'modular.node:' + modelData.id
                            width: modules.width; height: Math.round(40 * root.uiScale) + portHeight + parameterHeight + Math.round(7 * root.uiScale)
                            radius: 5; color: S.panel; border.width: 1; border.color: S.line
                            Column {
                                x: 6; y: 4; width: parent.width - 12; spacing: 2
                                Row {
                                    width: parent.width; height: Math.round(26 * root.uiScale); spacing: 5
                                    Ink { width: parent.width - remove.width - 8; height: parent.height; text: nodeCard.title
                                        color: root.sourceSelection?.nodeId === Number(nodeCard.modelData.id) ? S.amber : S.ink
                                        font.pixelSize: 12; font.weight: Font.DemiBold }
                                    Pad {
                                        id: remove; objectName: 'modular.remove:' + nodeCard.modelData.id
                                        icon: 'delete'; flat: true; width: 24; height: 23; hint: '移除此节点及相关连线'
                                        enabled: !root.readOnly && !root.stale && !root.applying
                                        onClicked: root.removeNode(nodeCard.modelData.id)
                                    }
                                }
                                Repeater {
                                    model: nodeCard.info.inputs || []
                                    delegate: Rectangle {
                                        id: inputPort
                                        required property var modelData
                                        required property int index
                                        property int nodeId: Number(nodeCard.modelData.id)
                                        property int portIndex: Number(modelData.index)
                                        property string portType: String(modelData.type)
                                        readonly property bool connected: root.hasConnection(nodeId,portIndex)
                                        readonly property bool dragCompatible: root.sourceSelection
                                            ? root.canConnect(root.selectedSourceNodeId,root.selectedSourcePortIndex,nodeId,portIndex) : false
                                        objectName: 'modular.port.in:' + nodeId + ':' + portIndex
                                        width: nodeCard.width - 24; height: Math.round(23 * root.uiScale); radius: 3
                                        color: root.dragInputTarget === inputPort ? dragCompatible ? '#243d3a' : '#402929'
                                            : inputHover.hovered ? S.hover : connected ? '#243d3a' : S.recess
                                        border.color: root.dragInputTarget === inputPort ? dragCompatible ? S.mint : S.red
                                            : connected ? S.mint : S.line
                                        Component.onCompleted: root.registerInputPort(inputPort)
                                        Component.onDestruction: root.unregisterInputPort(inputPort)
                                        Row {
                                            anchors.fill: parent; anchors.leftMargin: 6; anchors.rightMargin: 5; spacing: 5
                                            Ink { width: 30; height: parent.height; text: '输入'; color: S.dim; font.pixelSize: 10 }
                                            Ink { width: 100; height: parent.height; text: inputPort.modelData.name; color: S.ink; font.pixelSize: 10; elide: Text.ElideRight }
                                            Ink { width: 39; height: parent.height; text: inputPort.modelData.type; color: inputPort.modelData.type === 'audio' ? S.mint : S.lilac; font.pixelSize: 9 }
                                            Ink { width: 34; height: parent.height; text: inputPort.modelData.required ? '必需' : '可选'; color: S.dim; font.pixelSize: 9 }
                                            Ink { width: 18; height: parent.height; text: inputPort.connected ? '●' : '○'; color: inputPort.connected ? S.mint : S.dim; font.pixelSize: 9 }
                                        }
                                        MouseArea {
                                            anchors.fill: parent; enabled: !root.readOnly && !root.stale && !root.applying
                                            onClicked: root.connectSelected(inputPort.nodeId,inputPort.portIndex)
                                        }
                                        HoverHandler { id: inputHover }
                                        ToolTip.visible: inputHover.hovered
                                        ToolTip.text: inputPort.modelData.name + ' · ' + inputPort.modelData.type
                                            + (inputPort.modelData.required ? ' · 必需' : ' · 可选') + ' · 点击连接，或拖至此处并松开'
                                    }
                                }
                                Repeater {
                                    model: nodeCard.info.outputs || []
                                    delegate: Rectangle {
                                        id: outputPort
                                        required property var modelData
                                        required property int index
                                        property int nodeId: Number(nodeCard.modelData.id)
                                        property int portIndex: Number(modelData.index)
                                        property string portType: String(modelData.type)
                                        objectName: 'modular.port.out:' + nodeId + ':' + portIndex
                                        width: nodeCard.width - 24; height: Math.round(23 * root.uiScale); radius: 3
                                        color: root.sourceSelection?.nodeId === nodeId && root.sourceSelection?.portIndex === portIndex
                                            ? '#43351f' : outputHover.hovered ? S.hover : S.recess
                                        border.color: root.sourceSelection?.nodeId === nodeId && root.sourceSelection?.portIndex === portIndex ? S.amber : S.line
                                        Row {
                                            anchors.fill: parent; anchors.leftMargin: 6; anchors.rightMargin: 5; spacing: 5
                                            Ink { width: 30; height: parent.height; text: '输出'; color: S.dim; font.pixelSize: 10 }
                                            Ink { width: 100; height: parent.height; text: outputPort.modelData.name; color: S.ink; font.pixelSize: 10; elide: Text.ElideRight }
                                            Ink { width: 39; height: parent.height; text: outputPort.modelData.type; color: outputPort.modelData.type === 'audio' ? S.mint : S.lilac; font.pixelSize: 9 }
                                        }
                                        MouseArea {
                                            id: outputMouse
                                            anchors.fill: parent
                                            enabled: !root.readOnly && !root.stale && !root.applying
                                            preventStealing: true
                                            hoverEnabled: true
                                            cursorShape: Qt.PointingHandCursor
                                            property real pressedSceneX: 0
                                            property real pressedSceneY: 0
                                            property bool draggingWire: false
                                            property bool dragOccurred: false
                                            onPressed: mouse => {
                                                const point = outputPort.mapToItem(null,mouse.x,mouse.y)
                                                pressedSceneX = point.x
                                                pressedSceneY = point.y
                                                draggingWire = false
                                                dragOccurred = false
                                            }
                                            onPositionChanged: mouse => {
                                                if (!pressed) return
                                                const point = outputPort.mapToItem(null,mouse.x,mouse.y)
                                                const dx = point.x - pressedSceneX
                                                const dy = point.y - pressedSceneY
                                                if (!draggingWire && dx*dx + dy*dy >= 64) {
                                                    draggingWire = true
                                                    dragOccurred = true
                                                    root.beginPointerWire(outputPort,pressedSceneX,pressedSceneY)
                                                }
                                                if (draggingWire) root.updatePointerWire(point.x,point.y)
                                            }
                                            onReleased: mouse => {
                                                if (draggingWire) {
                                                    const point = outputPort.mapToItem(null,mouse.x,mouse.y)
                                                    root.updatePointerWire(point.x,point.y)
                                                    root.finishPointerWire()
                                                }
                                                draggingWire = false
                                            }
                                            onCanceled: {
                                                if (draggingWire) {
                                                    root.pointerWireActive = false
                                                    root.dragInputTarget = null
                                                    root.sourceSelection = null
                                                    root.setError('拖线已取消；未更改连线。')
                                                }
                                                draggingWire = false
                                                dragOccurred = true
                                            }
                                            onClicked: if (!dragOccurred)
                                                root.beginWire(outputPort.nodeId,outputPort.portIndex)
                                        }
                                        HoverHandler { id: outputHover }
                                        ToolTip.visible: outputHover.hovered
                                        ToolTip.text: modelData.name + ' · ' + modelData.type + ' · 点击选择，或拖至兼容输入并松开'
                                    }
                                }
                                Repeater {
                                    model: nodeCard.info.parameters || []
                                    delegate: Row {
                                        id: parameterRow
                                        required property var modelData
                                        required property int index
                                        readonly property string parameterKey: String(modelData.key)
                                        readonly property real current: root.currentValue(nodeCard.modelData.id,parameterKey)
                                        readonly property bool enumeration: modelData.unit === 'enum'
                                        readonly property real labelWidth: Math.min(94,Math.max(72,width * 0.25))
                                        readonly property real valueWidth: Math.min(68,Math.max(54,width * 0.18))
                                        readonly property real committedWidth: Math.min(92,Math.max(62,width * 0.22))
                                        readonly property real sliderWidth: Math.max(36,width - labelWidth - valueWidth - committedWidth - spacing * 3)
                                        objectName: 'modular.parameter:' + nodeCard.modelData.id + '/' + parameterKey
                                        width: nodeCard.width - 12; height: Math.round(38 * root.uiScale); spacing: 4
                                        Ink {
                                            width: parameterRow.labelWidth; height: parent.height
                                            text: root.parameterName(parameterRow.parameterKey)
                                            color: S.sub; font.pixelSize: 10; elide: Text.ElideRight
                                            ToolTip.visible: labelHover.hovered; ToolTip.text: parameterRow.parameterKey
                                            HoverHandler { id: labelHover }
                                        }
                                        Slider {
                                            visible: !parameterRow.enumeration
                                            width: parameterRow.sliderWidth; height: parent.height
                                            from: Number(parameterRow.modelData.min); to: Number(parameterRow.modelData.max)
                                            stepSize: Math.max((to - from) / 1000,0.000001)
                                            value: parameterRow.current
                                            enabled: !root.readOnly && !root.stale && !root.applying
                                            objectName: visible ? 'modular.parameterSlider:' + nodeCard.modelData.id + '/' + parameterRow.parameterKey : ''
                                            onMoved: root.setNodeParameter(nodeCard.modelData.id,parameterRow.parameterKey,value,parameterRow.modelData)
                                            Keys.onLeftPressed: event => { root.setNodeParameter(nodeCard.modelData.id,parameterRow.parameterKey,
                                                value - stepSize,parameterRow.modelData); event.accepted = true }
                                            Keys.onRightPressed: event => { root.setNodeParameter(nodeCard.modelData.id,parameterRow.parameterKey,
                                                value + stepSize,parameterRow.modelData); event.accepted = true }
                                        }
                                        ComboBox {
                                            id: waveformChoice
                                            visible: parameterRow.enumeration
                                            width: parameterRow.valueWidth; height: Math.round(28 * root.uiScale)
                                            model: parameterRow.parameterKey === 'osc.waveform' ? ['正弦波','带限锯齿','带限方波'] : []
                                            currentIndex: Math.round(parameterRow.current)
                                            enabled: !root.readOnly && !root.stale && !root.applying
                                            objectName: visible ? 'modular.parameterChoice:' + nodeCard.modelData.id + '/' + parameterRow.parameterKey : ''
                                            onActivated: index => root.setNodeParameter(nodeCard.modelData.id,parameterRow.parameterKey,index,parameterRow.modelData)
                                            contentItem: Ink {
                                                x: 6; width: Math.max(0,parent.width - 25); height: parent.height
                                                text: waveformChoice.displayText; color: S.ink; font.pixelSize: 10
                                                elide: Text.ElideRight; verticalAlignment: Text.AlignVCenter
                                            }
                                            indicator: Ink {
                                                x: parent.width - 18; width: 14; height: parent.height
                                                text: '▾'; color: S.sub; font.pixelSize: 10
                                                horizontalAlignment: Text.AlignHCenter; verticalAlignment: Text.AlignVCenter
                                            }
                                            background: Rectangle {
                                                color: S.recess; border.color: waveformChoice.activeFocus ? S.amber : S.line; radius: 3
                                            }
                                            delegate: ItemDelegate {
                                                id: waveformOption
                                                required property var modelData
                                                width: waveformChoice.width; height: 26
                                                contentItem: Ink {
                                                    text: waveformOption.modelData; color: S.ink; font.pixelSize: 10
                                                    elide: Text.ElideRight; verticalAlignment: Text.AlignVCenter
                                                }
                                                background: Rectangle { color: waveformOption.highlighted ? S.hover : S.panel }
                                            }
                                            popup: Popup {
                                                y: waveformChoice.height - 1; width: waveformChoice.width
                                                implicitHeight: Math.min(contentItem.implicitHeight,140)
                                                padding: 3
                                                contentItem: ListView {
                                                    clip: true; implicitHeight: contentHeight
                                                    model: waveformChoice.popup.visible ? waveformChoice.delegateModel : null
                                                    currentIndex: waveformChoice.highlightedIndex
                                                    ScrollBar.vertical: ScrollBar { policy: ScrollBar.AsNeeded }
                                                }
                                                background: Rectangle { color: S.panel; border.color: S.line; radius: 3 }
                                            }
                                        }
                                        Entry {
                                            visible: !parameterRow.enumeration
                                            width: parameterRow.valueWidth; height: Math.round(26 * root.uiScale)
                                            numeric: true; pixels: Math.round(10 * root.uiScale)
                                            objectName: visible ? 'modular.parameterValue:' + nodeCard.modelData.id + '/' + parameterRow.parameterKey : ''
                                            value: String(parameterRow.current)
                                            display: S.fmt(parameterRow.current,parameterRow.modelData.unit)
                                            enabled: !root.readOnly && !root.stale && !root.applying
                                            onCommit: text => root.setNodeParameter(nodeCard.modelData.id,parameterRow.parameterKey,Number(text),parameterRow.modelData)
                                        }
                                        Ink {
                                            objectName: 'modular.committedValue:' + nodeCard.modelData.id + '/' + parameterRow.parameterKey
                                            width: parameterRow.committedWidth; height: parent.height; horizontalAlignment: Text.AlignRight
                                            text: '已提交 ' + root.committedText(nodeCard.modelData.id,parameterRow.parameterKey)
                                            color: parameterRow.current === root.committedValue(nodeCard.modelData.id,parameterRow.parameterKey) ? S.dim : S.amber
                                            font.pixelSize: 9; numeric: true; elide: Text.ElideLeft
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
                Column {
                    id: signalPath
                    width: Math.max(210,parent.width - modules.width - 8); spacing: 5
                    Rectangle {
                        width: parent.width; height: 25; radius: 3; color: S.light
                        Row {
                            anchors.fill: parent; anchors.leftMargin: 7; spacing: 10
                            Ink { text: '信号路径'; color: S.sub; font.pixelSize: 11 }
                            Ink { objectName: 'modular.connectionCount'; readonly property int count: root.connectionCount; text: count + ' 条'; color: S.dim; font.pixelSize: 10; numeric: true }
                            Ink { text: '● audio'; color: S.mint; font.pixelSize: 9 }
                            Ink { text: '● control'; color: S.lilac; font.pixelSize: 9 }
                        }
                    }
                    Repeater {
                        model: root.draft?.connections || []
                        delegate: Rectangle {
                            id: route
                            required property var modelData
                            required property int index
                            objectName: 'modular.connection:' + modelData.source + ':' + modelData.source_port + ':' + modelData.destination + ':' + modelData.destination_port
                            width: signalPath.width; height: 48; radius: 4; color: S.panel; border.color: S.line
                            Ink {
                                x: 7; y: 2; width: parent.width - 37; height: parent.height - 4
                                text: root.pathLabel(route.modelData) + '\n' + root.pathType(route.modelData) + ' · ' + route.modelData.source_port + ' → ' + route.modelData.destination_port
                                color: root.pathType(route.modelData) === 'control' ? S.lilac : S.mint
                                font.pixelSize: 9; wrapMode: Text.Wrap; elide: Text.ElideRight
                            }
                            Pad {
                                objectName: 'modular.disconnect:' + route.modelData.source + ':' + route.modelData.source_port + ':' + route.modelData.destination + ':' + route.modelData.destination_port
                                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                icon: 'close'; flat: true; width: 24; height: 23; hint: '移除此连线'
                                enabled: !root.readOnly && !root.stale && !root.applying
                                onClicked: root.removeConnection(route.index)
                            }
                        }
                    }
                    Ink {
                        visible: root.connectionCount === 0; width: parent.width; height: 45
                        text: '尚无连线。选择左侧输出端口，再点击输入端口；仅接受同类型 audio / control。'
                        color: S.dim; wrapMode: Text.Wrap; font.pixelSize: 10
                    }
                    Rectangle {
                        visible: root.nodeCount === 0; width: parent.width; height: 72; radius: 4
                        color: S.panel; border.color: S.line
                        Ink {
                            anchors.fill: parent; anchors.margins: 8; wrapMode: Text.Wrap
                            text: '新设备应带有可编辑的默认图。若图为空，可添加节点；节点脱离路径或必需输入缺失时，应用会显示真实编译诊断。'
                            color: S.sub; font.pixelSize: 10
                        }
                    }
                    Rectangle {
                        objectName: 'modular.globalLevelPanel'
                        visible: !!root.levelSpec; width: signalPath.width; height: 148
                        radius: 4; color: S.panel; border.color: S.line
                        Ink {
                            objectName: 'modular.committedValue:level'
                            x: 8; y: 3; width: parent.width - 16; height: 20
                            text: '全局输出电平 · 已提交 ' + S.fmt(S.parameterBase(root.device?.parameters,root.levelSpec),root.levelSpec?.unit)
                            color: S.sub; font.pixelSize: 10; horizontalAlignment: Text.AlignHCenter
                        }
                        Knob {
                            objectName: 'modular.globalLevel'
                            x: Math.floor((parent.width - width)/2); y: 22; width: 112; height: 122
                            studio: root.studio; device: root.device; spec: root.levelSpec; accent: root.accent
                        }
                    }
                }
            }
        }
    }
    Canvas {
        id: wirePreview
        x: body.x; y: body.y; width: body.width; height: body.height
        visible: root.pointerWireActive; z: 10
        property var startPoint: root.pointerStart
        property var endPoint: root.pointerEnd
        onStartPointChanged: requestPaint()
        onEndPointChanged: requestPaint()
        onVisibleChanged: requestPaint()
        onPaint: {
            const context = getContext('2d')
            context.reset()
            const start = body.mapFromItem(root,startPoint.x,startPoint.y)
            const end = body.mapFromItem(root,endPoint.x,endPoint.y)
            context.strokeStyle = root.sourceSelection?.type === 'control' ? S.lilac : S.mint
            context.lineWidth = 2
            context.beginPath()
            context.moveTo(start.x,start.y)
            context.lineTo(end.x,end.y)
            context.stroke()
        }
    }
    Rectangle {
        visible: root.readOnly
        anchors.fill: parent; color: Qt.alpha(S.edge,0.42); z: 20
        Ink {
            anchors.right: parent.right; anchors.top: parent.top; anchors.margins: 9
            text: '冻结来源 · 只读'; color: '#e7c99d'; font.pixelSize: 10
        }
    }
}
