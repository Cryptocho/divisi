pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import "Style.js" as S

Rectangle {
    id: root
    required property var studio
    required property var track
    property var device: null
    required property color accent
    property real densityScale: 1
    property string parameterKey: ""
    property real timeOrigin: 240
    property real visibleStartQuarterNotes: 0
    property real pixelsPerQuarter: 48
    property real snapQuarterNotes: 0.25
    signal viewportRequested(real start, real scale)

    color: S.panel
    clip: true
    objectName: "automationPanel"

    readonly property var project: studio.project || ({})
    readonly property var tracks: project.tracks || []
    readonly property var devices: project.devices || []
    readonly property var lanes: project.automation || []
    readonly property var stagedPreview: {
        const preview = studio ? studio.stagedMergePreview : null
        if (!preview || !preview.valid ||
                preview.branch !== studio.branchName ||
                preview.base_revision !== studio.revisionId ||
                (studio.review && studio.review.blind))
            return ({})
        return preview
    }
    readonly property string stagedPreviewText: (stagedPreview.sources || []).map(source =>
        "待合并 · " + String(source.source_branch || "来源分支") +
        " / " + String(source.operator || "未知操作者")).join("；")
    readonly property var parameterCatalog: studio.deviceCatalog || ({})
    readonly property string trackId: track?.id || ""
    readonly property string deviceId: device?.id || ""
    property string selectedAutomationId: ""
    property string newTargetAddress: ""
    property real selectedPointAt: -1
    property string feedback: ""
    property string pendingCreateId: ""

    readonly property var lane: lanes.find(item => item.id === selectedAutomationId) || null
    readonly property string targetAddress: (lane?.target?.device_id || "") + "/" + (lane?.target?.key || "")
    readonly property var targetSpec: parameterSpec(lane ? targetAddress : newTargetAddress)
    readonly property string previewTargetAddress: lane ? targetAddress : newTargetAddress
    readonly property var stagedLane: {
        const candidates = stagedPreview.project?.automation || []
        if (lane) {
            const byId = candidates.find(item => item.id === lane.id)
            if (byId) return byId
        }
        return candidates.find(item =>
            (item.target?.device_id || "") + "/" + (item.target?.key || "") === previewTargetAddress) || null
    }
    readonly property bool stagedLaneDeleted: !!stagedPreview.valid && !!lane &&
        !(stagedPreview.project?.automation || []).some(item => item.id === lane.id)
    readonly property bool stagedLaneDiffers: !!stagedPreview.valid &&
        (stagedLaneDeleted || (!!stagedLane && (!lane || stagedLane.id !== lane.id ||
            !samePreviewLane(lane, stagedLane))))
    readonly property real baseValue: {
        const address = lane ? targetAddress : newTargetAddress
        const separator = address.indexOf("/")
        if (!targetSpec || separator < 1) return 0
        const deviceId = address.slice(0, separator)
        return Number(S.parameterBase(devices.find(d => d.id === deviceId)?.parameters, targetSpec))
    }
    readonly property bool canEdit: !!lane && !!targetSpec && !!track
    readonly property bool logarithmic: targetSpec?.unit === "Hz" && targetSpec?.min > 0
    readonly property real selectorWidth: Math.max(175, Math.min(width, timeOrigin))
    readonly property real graphBottom: Math.max(74, height - 9)
    readonly property real graphHeight: Math.max(1, graphBottom - 66)
    readonly property var writeTargetLanes: lanes.filter(item =>
        (item.target?.device_id || "") + "/" + (item.target?.key || "") === previewTargetAddress)
    readonly property bool writeTargetArmed: !!studio.automationWriteArmed &&
        studio.automationWriteTarget === previewTargetAddress
    readonly property bool writeInterpolationSupported: !!lane &&
        ["linear", "step"].includes(lane.interpolation)
    readonly property bool writeReadHeadAvailable:
        Number.isFinite(studio.parameterReadouts[previewTargetAddress]?.automation)
    readonly property real writeSpanStart: lane?.points?.length ? qn(lane.points[0].at) : NaN
    readonly property real writeSpanEnd: lane?.points?.length
        ? qn(lane.points[lane.points.length - 1].at) : NaN
    readonly property bool writePlayheadInSpan: Number.isFinite(writeSpanStart) &&
        Number.isFinite(writeSpanEnd) && studio.playheadQuarterNotes >= writeSpanStart &&
        studio.playheadQuarterNotes < writeSpanEnd
    readonly property bool canArmAutomationWrite: !!lane && !!targetSpec &&
        writeTargetLanes.length === 1 && writeInterpolationSupported &&
        writeReadHeadAvailable && writePlayheadInSpan && !!studio.playing
    readonly property string pinnedWriteTargetLabel: {
        const option = allTargets().find(item => item.value === studio.automationWriteTarget)
        return option?.label || studio.automationWriteTarget
    }
    readonly property string automationWriteStatus:
        studio.automationWriteArmed && !writeTargetArmed
            ? "写入已锁定到：" + pinnedWriteTargetLabel
            : !lane ? "读取模式：选择已有曲线后可武装写入"
        : !targetSpec ? "当前曲线目标不支持写入"
        : writeTargetLanes.length > 1 ? "同一参数有多条曲线，无法安全写入"
        : !writeInterpolationSupported ? "仅支持线性或阶梯曲线写入"
        : writeTargetArmed && !studio.playing ? "写入已锁定；播放期间才会录制"
        : !studio.playing ? "读取模式：播放后可武装写入"
        : !writePlayheadInSpan ? "游标在曲线区间外；不会填补曲线空白"
        : !writeReadHeadAvailable ? "自动化实时值暂不可用；不会写入基础值"
        : writeTargetArmed ? "写入已锁定到当前曲线；松手后恢复曲线读取"
        : studio.automationWriteArmed ? "写入已锁定到：" + pinnedWriteTargetLabel
        : "读取模式：手调后回到自动化曲线"

    function qn(at) { return typeof at === "number" ? at : S.time(at) }
    function rational(at) {
        const ticks = Math.max(0, Math.round(at * 960))
        let a = ticks, b = 960
        while (b) { const r = a % b; a = b; b = r }
        const divisor = Math.max(1, a)
        return {numerator: ticks / divisor, denominator: 960 / divisor}
    }
    function samePreviewLane(currentLane, candidateLane) {
        if (!currentLane || !candidateLane ||
                currentLane.interpolation !== candidateLane.interpolation ||
                currentLane.unit !== candidateLane.unit ||
                (currentLane.target?.device_id || "") !== (candidateLane.target?.device_id || "") ||
                (currentLane.target?.key || "") !== (candidateLane.target?.key || ""))
            return false
        const left = (currentLane.points || []).slice().sort((a, b) => qn(a.at) - qn(b.at))
        const right = (candidateLane.points || []).slice().sort((a, b) => qn(a.at) - qn(b.at))
        if (left.length !== right.length) return false
        for (let i = 0; i < left.length; ++i) {
            if (Math.abs(qn(left[i].at) - qn(right[i].at)) > 1e-8 ||
                    Math.abs(Number(left[i].value) - Number(right[i].value)) > 1e-9)
                return false
        }
        return true
    }
    function quantize(qnValue) {
        const q = Math.max(0, Number(qnValue) || 0)
        const snapped = snapQuarterNotes > 0
            ? Math.round(q / snapQuarterNotes) * snapQuarterNotes : q
        return Math.max(0, Math.round(snapped * 960) / 960)
    }
    function meterAt(qnValue) {
        let meter = {at: 0, numerator: 4, denominator: 4}
        for (const point of (project.time_signature_map || []).slice().sort((a,b) => qn(a.at) - qn(b.at))) {
            if (qn(point.at) <= qnValue + 1e-9) meter = point
            else break
        }
        return meter
    }
    function barLength(qnValue) {
        const meter = meterAt(qnValue)
        return Math.max(0.0625, Number(meter.numerator || 4) * 4 / Math.max(1, Number(meter.denominator || 4)))
    }
    function ownerTrack(deviceId) { return tracks.find(t => (t.device_ids || []).includes(deviceId)) || null }
    function parameterSpec(address) {
        const slash = String(address || "").indexOf("/")
        if (slash <= 0) return null
        const id = address.slice(0, slash), key = address.slice(slash + 1)
        const dev = devices.find(item => item.id === id)
        if (!dev) return null
        return (parameterCatalog[dev.kind] || []).find(spec => spec.key === key && spec.automatable && !spec.read_only && !spec.readOnly) || null
    }
    function isStepped(spec) {
        const type = spec?.value_type || spec?.valueType || "continuous"
        return type !== "continuous"
    }
    function validValue(spec, value) {
        const bounded = Math.max(spec.min, Math.min(spec.max, Number(value)))
        return isStepped(spec) ? Math.round(bounded) : bounded
    }
    function allTargets() {
        const result = []
        for (const dev of devices) {
            const host = ownerTrack(dev.id)
            if (!host) continue
            for (const spec of (parameterCatalog[dev.kind] || [])) {
                if (!spec.automatable || spec.read_only || spec.readOnly) continue
                result.push({
                    value: dev.id + "/" + spec.key,
                    label: S.title(host.name) + "  ›  " + S.deviceName(dev.kind) + "  ·  " + spec.name,
                    hint: dev.id + "/" + spec.key + "  ·  " + spec.unit,
                    deviceId: dev.id, key: spec.key, unit: spec.unit, min: spec.min, max: spec.max,
                    valueType: spec.value_type || spec.valueType || "continuous",
                    baseValue: S.parameterBase(dev.parameters, spec), parameterName: spec.name
                })
            }
        }
        return result
    }
    function targetsForLane(currentLane) {
        if (!currentLane) return allTargets()
        const currentSpec = parameterSpec((currentLane.target?.device_id || "") + "/" + (currentLane.target?.key || ""))
        if (!currentSpec) return []
        return allTargets().filter(option => option.unit === currentSpec.unit &&
            (!isStepped(option) || (currentLane.points || []).every(point => Number.isInteger(Number(point.value)))) &&
            (currentLane.points || []).every(point => Number(point.value) >= option.min && Number(point.value) <= option.max))
    }
    function laneOptions() {
        return lanes.map(item => {
            const spec = parameterSpec((item.target?.device_id || "") + "/" + (item.target?.key || ""))
            const dev = devices.find(d => d.id === item.target?.device_id)
            const host = ownerTrack(item.target?.device_id)
            const name = spec?.name || item.target?.key || "目标缺失"
            return {value: item.id, label: (host ? S.title(host.name) + " · " : "") +
                (dev ? S.deviceName(dev.kind) + " · " : "") + name,
                hint: item.id + "  ·  " + (item.target?.device_id || "") + "/" + (item.target?.key || "")}
        })
    }
    function makeId() { return studio.newEntityId("auto") }
    function setDefaultSelection() {
        const address = device?.id && parameterKey ? device.id + "/" + parameterKey : ""
        const preferred = lanes.find(item => (item.target?.device_id + "/" + item.target?.key) === address)
        const onTrack = lanes.find(item => (track?.device_ids || []).includes(item.target?.device_id))
        if (!selectedAutomationId) selectedAutomationId = preferred?.id || onTrack?.id || ""
        const preferredTarget = allTargets().find(item => item.value === address)
        if (!newTargetAddress) newTargetAddress = preferredTarget?.value || allTargets()[0]?.value || ""
    }
    function resetContext() {
        cancelPointDrags()
        selectedAutomationId = ""; selectedPointAt = -1
        newTargetAddress = ""; pendingCreateId = ""; feedback = ""
        if (visible) Qt.callLater(setDefaultSelection)
    }
    function addLane() {
        const target = allTargets().find(item => item.value === newTargetAddress) || allTargets()[0]
        if (!target) { feedback = "没有可自动化的设备参数；目标必须属于公开、可写目录"; return }
        const spec = parameterSpec(target.value)
        if (!spec) { feedback = "自动化目标已失效，请重新选择有效参数"; return }
        const at = quantize(studio.playheadQuarterNotes)
        const length = barLength(at)
        let end = quantize(at + length)
        if (end <= at) end = quantize(at + Math.max(1 / 16, snapQuarterNotes || 1 / 16))
        const value = validValue(spec, Number(target.baseValue))
        const id = makeId()
        pendingCreateId = id
        selectedAutomationId = id
        selectedPointAt = -1
        studio.dispatchOperation("automation.create", {automation: {
            id: id, target: target.value, unit: spec.unit, interpolation: isStepped(spec) ? "step" : "linear",
            points: [{at: rational(at), value: value}, {at: rational(end), value: value}]
        }})
    }
    function addPoint(at, value) {
        if (!canEdit) { feedback = "先选择有效的自动化曲线与公开参数目标"; return }
        const position = quantize(at)
        if ((lane.points || []).some(point => Math.abs(qn(point.at) - position) < 1e-8)) {
            selectedPointAt = position
            feedback = "该栅格位置已有点；拖动现有点或选择其他刻度"
            return
        }
        studio.dispatchOperation("automation.point.add", {
            automation_id: lane.id, at: rational(position), value: validValue(targetSpec, value), unit: targetSpec.unit
        })
        selectedPointAt = position
    }
    function removePoint() {
        if (!canEdit || selectedPointAt < 0) return
        const point = (lane.points || []).find(item => Math.abs(qn(item.at) - selectedPointAt) < 1e-8)
        if (!point) { selectedPointAt = -1; feedback = "所选点已被其他编辑移除"; return }
        studio.dispatchOperation("automation.point.remove", {automation_id: lane.id, at: rational(qn(point.at))})
        selectedPointAt = -1
    }
    function removeLane() {
        if (!lane) return
        studio.dispatchOperation("automation.remove", {automation_id: lane.id})
        selectedAutomationId = ""
        selectedPointAt = -1
    }
    function editPoint(oldAt, newAt, value, expectedHead, branch, cancelled) {
        if (cancelled) {
            studio.cancelEditGesture()
            feedback = "拖动已取消，曲线未更改"
            return
        }
        if (!canEdit) {
            studio.cancelEditGesture()
            feedback = "目标已变化，曲线点未提交"
            return
        }
        if (expectedHead !== studio.revisionId || branch !== studio.branchName) {
            studio.cancelEditGesture()
            feedback = "工程版本或分支在拖动期间已变化；已取消此点编辑，请重新拖动"
            return
        }
        const points = lane.points || []
        const oldPoint = points.find(item => Math.abs(qn(item.at) - oldAt) < 1e-8)
        if (!oldPoint) {
            studio.cancelEditGesture()
            feedback = "拖动起点已过期；未提交更改"
            return
        }
        const collision = points.find(item => item !== oldPoint && Math.abs(qn(item.at) - newAt) < 1e-8)
        if (collision) {
            studio.cancelEditGesture()
            feedback = "目标时间已有另一个点；未移动曲线点"
            return
        }
        const nextValue = validValue(targetSpec, value)
        if (Math.abs(newAt - oldAt) < 1e-8) {
            if (Math.abs(nextValue - Number(oldPoint.value)) < 1e-10) {
                studio.cancelEditGesture()
                return
            }
            studio.updateEditGesture({at: oldAt, value: nextValue})
            studio.endEditGesture()
            return
        }
        studio.updateEditGesture({at: newAt, value: nextValue})
        studio.endEditGesture()
        selectedPointAt = newAt
    }
    function requestZoom(factor) {
        const oldScale = Math.max(0.000001, pixelsPerQuarter)
        const newScale = Math.max(1, Math.min(1200, oldScale * factor))
        const span = Math.max(0, width - timeOrigin)
        const center = visibleStartQuarterNotes + span / oldScale / 2
        viewportRequested(Math.max(0, center - span / newScale / 2), newScale)
    }
    function pan(direction) {
        const span = Math.max(0, width - timeOrigin) / Math.max(0.000001, pixelsPerQuarter)
        viewportRequested(Math.max(0, visibleStartQuarterNotes + direction * span * 0.2), pixelsPerQuarter)
    }
    function pointerAt(point) {
        return quantize(visibleStartQuarterNotes + (point.x - timeOrigin) / Math.max(0.000001, pixelsPerQuarter))
    }
    function interpolationLabel(value) {
        return value === "step" ? "阶梯" : value === "cubic" ? "平滑立方" : "线性"
    }

    function cancelPointDrags() {
        for (let i = 0; i < pointHandles.count; ++i) pointHandles.itemAt(i)?.cancelDrag()
    }
    Component.onCompleted: if (visible) Qt.callLater(setDefaultSelection)
    onTrackIdChanged: resetContext()
    onDeviceIdChanged: resetContext()
    onParameterKeyChanged: resetContext()
    onVisibleChanged: {
        if (!visible) cancelPointDrags()
        else if (!selectedAutomationId) Qt.callLater(setDefaultSelection)
    }

    Connections {
        target: root.studio
        function onProjectEpochChanged() { root.resetContext() }
        function onOperationFinished() {
            // This controller-wide signal is not correlated to a curve request.
            // Never infer that a curve edit succeeded from an unrelated operation.
            root.feedback = ""
            if (root.pendingCreateId && root.lanes.some(item => item.id === root.pendingCreateId))
                root.pendingCreateId = ""
        }
        function onProjectChanged() {
            if (root.pendingCreateId && root.lanes.some(item => item.id === root.pendingCreateId))
                root.pendingCreateId = ""
            if (root.selectedAutomationId && root.selectedAutomationId !== root.pendingCreateId &&
                !root.lanes.some(item => item.id === root.selectedAutomationId)) {
                root.selectedAutomationId = ""
                root.selectedPointAt = -1
                root.feedback = "当前曲线已被其他编辑移除"
            }
        }
    }

    AutomationCurve {
        id: curve
        anchors.fill: parent
        studio: root.studio; densityScale: root.densityScale
        lane: root.lane; spec: root.targetSpec; project: root.project
        previewLane: root.stagedLaneDiffers ? root.stagedLane : null
        previewEnabled: root.stagedLaneDiffers
        previewDeleted: root.stagedLaneDeleted
        accent: root.accent
        timeOrigin: root.timeOrigin
        visibleStartQuarterNotes: root.visibleStartQuarterNotes
        pixelsPerQuarter: root.pixelsPerQuarter
        snapQuarterNotes: root.snapQuarterNotes
        laneTop: 66
        laneHeight: root.graphHeight
        baseValue: root.baseValue
    }

    MouseArea {
        id: graphInteraction
        x: Math.max(0, Math.min(root.width, root.timeOrigin))
        y: 42
        width: Math.max(0, root.width - x)
        height: Math.max(0, root.height - y)
        z: 1
        enabled: root.canEdit
        hoverEnabled: true
        acceptedButtons: Qt.LeftButton
        onClicked: event => {
            const p = graphInteraction.mapToItem(root, event.x, event.y)
            const qn = root.pointerAt(p)
            if (p.y < curve.laneTop) root.studio.seek(qn)
            else root.addPoint(qn, curve.fromY(p.y))
        }
        ToolTip.visible: containsMouse && root.canEdit
        ToolTip.delay: 700
        ToolTip.text: "点击时间标尺定位游标；点击曲线区域添加自动化点"
    }

    Repeater {
        id: pointHandles
        model: root.canEdit ? (root.lane.points || []) : []
        delegate: AutomationPoint {
            required property var modelData
            required property int index
            studio: root.studio; densityScale: root.densityScale
            visible: root.canEdit
            enabled: root.canEdit
            pointAt: root.qn(modelData.at); value: Number(modelData.value)
            automationId: root.lane.id
            minValue: Number(root.targetSpec?.min ?? 0)
            maxValue: Number(root.targetSpec?.max ?? 1)
            unit: root.targetSpec?.unit ?? ""
            stepped: root.isStepped(root.targetSpec)
            logarithmic: root.logarithmic
            timeOrigin: root.timeOrigin
            visibleStartQuarterNotes: root.visibleStartQuarterNotes
            pixelsPerQuarter: root.pixelsPerQuarter
            snapQuarterNotes: root.snapQuarterNotes
            laneTop: curve.laneTop; laneHeight: curve.laneHeight
            selected: Math.abs(root.selectedPointAt - root.qn(modelData.at)) < 1e-8
            onSelectedPoint: root.selectedPointAt = root.qn(modelData.at)
            onMoved: (oldAt, newAt, value, expectedHead, branch, cancelled) =>
                root.editPoint(oldAt, newAt, value, expectedHead, branch, cancelled)
        }
    }
    Item {
        x: root.timeOrigin + 6; y: curve.laneTop + 3
        width: Math.max(0, Math.min(130, root.width - root.timeOrigin - 12))
        height: Math.max(0, curve.laneHeight - 6)
        z: 2
        visible: !!root.targetSpec
        Ink {
            width: parent.width; height: 15
            text: S.fmt(root.targetSpec?.max, root.targetSpec?.unit)
            color: S.sub; font.pixelSize: 9; numeric: true
        }
        Ink {
            anchors.bottom: parent.bottom
            width: parent.width; height: 15
            text: S.fmt(root.targetSpec?.min, root.targetSpec?.unit)
            color: S.sub; font.pixelSize: 9; numeric: true
        }
    }

    Rectangle {
        id: leftDock
        x: 0; y: 42; width: root.selectorWidth; height: parent.height - y
        color: "#20242a"
        border.color: S.line
        z: 5
        Flickable {
            anchors.fill: parent
            anchors.margins: 8
            contentWidth: width; contentHeight: controls.height + 2
            clip: true; boundsBehavior: Flickable.StopAtBounds
            ScrollBar.vertical: ScrollBar { width: 6; policy: controlScroll.contentHeight > controlScroll.height ? ScrollBar.AsNeeded : ScrollBar.AlwaysOff }
            Column {
                id: controls
                width: parent.width; spacing: 5
                RoutePicker {
                    width: controls.width; height: 29
                    studio: root.studio; densityScale: root.densityScale
                    options: root.laneOptions()
                    value: root.selectedAutomationId
                    placeholder: root.lanes.length ? "选择自动化曲线" : "还没有自动化曲线"
                    onChosen: (value, option) => {
                        root.selectedAutomationId = value
                        root.selectedPointAt = -1
                        root.feedback = ""
                    }
                }
                RoutePicker {
                    width: controls.width; height: 29
                    studio: root.studio; densityScale: root.densityScale
                    options: root.lane ? root.targetsForLane(root.lane) : root.allTargets()
                    value: root.lane ? root.targetAddress : root.newTargetAddress
                    placeholder: root.lane ? "自动化目标已失效" : "选择可自动化参数"
                    onChosen: (value, option) => {
                        if (root.lane) {
                            const fields = {target: value, unit: option.unit}
                            if (root.isStepped(option)) fields.interpolation = "step"
                            root.studio.dispatchOperation("automation.update", {
                                automation_id: root.lane.id, fields: fields
                            })
                        } else root.newTargetAddress = value
                    }
                }
                Row {
                    width: controls.width; height: 27; spacing: 4
                    Pad {
                        id: automationWritePad
                        objectName: "automation.writeToggle"
                        width: Math.min(102, Math.floor((parent.width - 4) * 0.48))
                        height: parent.height
                        label: root.writeTargetArmed ? "已武装"
                            : root.studio.automationWriteArmed ? "切换目标" : "写入"
                        icon: "pen"; checked: root.writeTargetArmed
                        enabled: root.writeTargetArmed || root.canArmAutomationWrite
                        accent: S.amber; pixels: 10
                        hint: root.automationWriteStatus
                        onClicked: root.studio.setAutomationWriteArmed(
                            !root.writeTargetArmed,
                            root.writeTargetArmed ? "" : root.previewTargetAddress)
                    }
                    Ink {
                        width: parent.width - automationWritePad.width - parent.spacing
                        height: parent.height; font.pixelSize: 9
                        color: root.writeTargetArmed ? S.amber : S.sub
                        text: root.automationWriteStatus
                        elide: Text.ElideRight
                    }
                }
                Pad {
                    objectName: "automation.create"
                    width: controls.width; height: 29
                    label: "创建曲线"; icon: "plus"
                    enabled: root.allTargets().length > 0
                    accent: root.accent; pixels: 11
                    hint: "在当前游标附近创建两点曲线，一次工程操作"
                    onClicked: root.addLane()
                }
                Row {
                    width: controls.width; height: 28; spacing: 4
                    Pad {
                        width: Math.floor(parent.width * 0.55); height: parent.height
                        label: root.lane ? root.interpolationLabel(root.lane.interpolation) : "插值"
                        enabled: !!root.lane && !(root.isStepped(root.targetSpec) && root.lane.interpolation === "step")
                        accent: S.lilac; pixels: 11
                        hint: root.isStepped(root.targetSpec) ? "离散目标仅使用阶梯插值" : "切换阶梯、线性、平滑立方插值"
                        onClicked: {
                            const kinds = root.isStepped(root.targetSpec) ? ["step"] : ["step", "linear", "cubic"]
                            const current = kinds.indexOf(root.lane.interpolation)
                            const next = kinds[(current + 1 + kinds.length) % kinds.length]
                            root.studio.dispatchOperation("automation.update", {
                                automation_id: root.lane.id, fields: {interpolation: next}
                            })
                        }
                    }
                    Pad {
                        width: parent.width - x - 4; height: parent.height
                        label: "− 点"; icon: "delete"
                        enabled: root.selectedPointAt >= 0 && !!root.lane
                        tint: S.red; pixels: 11
                        hint: "移除选中的曲线点"
                        onClicked: root.removePoint()
                    }
                }
                Pad {
                    objectName: "automation.addPoint"
                    width: controls.width; height: 28
                    label: "游标处加点"; icon: "plus"
                    enabled: root.canEdit
                    accent: S.mint; pixels: 11
                    hint: "在当前播放头位置加入一个吸附点"
                    onClicked: root.addPoint(root.studio.playheadQuarterNotes, curve.valueAt(root.studio.playheadQuarterNotes))
                }
                Pad {
                    width: controls.width; height: 28
                    label: "删除整条曲线"; icon: "delete"
                    enabled: !!root.lane
                    tint: S.red; pixels: 11
                    hint: "删除当前自动化曲线"
                    onClicked: root.removeLane()
                }
                Ink {
                    width: controls.width; height: 34
                    text: root.targetSpec ? "范围  " + S.fmt(root.targetSpec.min, root.targetSpec.unit) + " — " + S.fmt(root.targetSpec.max, root.targetSpec.unit)
                        : "只允许公开、可写且支持自动化的参数"
                    color: S.dim; font.pixelSize: 10; wrapMode: Text.WordWrap
                }
            }
            id: controlScroll
        }
    }

    Rectangle {
        x: root.timeOrigin; y: 42; width: 1; height: parent.height - y
        color: "#68717d"; opacity: 0.65; z: 4
    }

    Row {
        id: header
        x: 12; y: 4; height: 32; spacing: 7
        Glyph { icon: "arrange"; width: 17; height: 17; tint: root.accent; anchors.verticalCenter: parent.verticalCenter }
        Ink { text: "自动化"; height: parent.height; color: S.ink; font.pixelSize: 14; font.weight: Font.DemiBold }
        Ink {
            width: 120; height: parent.height
            text: root.track?.name ? S.title(root.track.name) : "全工程"
            color: S.sub; font.pixelSize: 10; elide: Text.ElideRight
        }
        Ink {
            width: Math.max(100, Math.min(200, root.width - root.timeOrigin - 450)); height: parent.height
            text: root.targetSpec ? root.targetSpec.name + "  ·  " + root.targetSpec.unit : "请选择自动化参数"
            color: S.sub; font.pixelSize: 11; elide: Text.ElideRight
        }
        Pad { objectName: "automation.panLeft"; width: 28; height: 28; icon: "left"; hint: "向左平移视口"; flat: true; onClicked: root.pan(-1) }
        Pad { objectName: "automation.zoomOut"; width: 28; height: 28; icon: "minus"; hint: "缩小时间比例"; flat: true; onClicked: root.requestZoom(0.8) }
        Ink {
            width: 112; height: parent.height; horizontalAlignment: Text.AlignHCenter
            text: "游标  " + Number(root.studio.playheadQuarterNotes).toFixed(3) + " QN"
            color: S.amber; numeric: true; font.pixelSize: 11
        }
        Pad { objectName: "automation.zoomIn"; width: 28; height: 28; icon: "plus"; hint: "放大时间比例"; flat: true; onClicked: root.requestZoom(1.25) }
        Pad { objectName: "automation.panRight"; width: 28; height: 28; icon: "right"; hint: "向右平移视口"; flat: true; onClicked: root.pan(1) }
    }

    Ink {
        x: root.timeOrigin + 8; y: 45; width: Math.max(0, root.width - x - 7); height: 18
        text: root.snapQuarterNotes > 0 ? "QN  ·  网格 " + Number(root.snapQuarterNotes).toFixed(3) : "QN  ·  吸附关闭（时间精度 1/960 QN）"
        color: S.dim; font.pixelSize: 10; numeric: true; z: 2
    }
    Ink {
        visible: root.stagedPreviewText.length > 0
        x: Math.max(8, Math.min(root.timeOrigin + 8, root.width * 0.30)); y: root.height - 24
        width: Math.max(0, root.width - x - 10); height: 17
        text: root.stagedPreviewText + "  ·  实线当前 / 虚线待合并"
        color: "#d7c3f2"; font.pixelSize: Math.max(9, 10 * root.densityScale)
        elide: Text.ElideMiddle; z: 3
    }


    Ink {
        visible: !!root.feedback || !!root.studio.errorText
        x: 8; y: root.height - 26; width: Math.max(0, root.selectorWidth - 16); height: 22
        text: root.studio.errorText || root.feedback
        color: root.studio.errorText ? S.red : S.mint
        font.pixelSize: 10; elide: Text.ElideRight; z: 7
        ToolTip.visible: statusHover.hovered
        ToolTip.text: root.studio.errorText || root.feedback
        HoverHandler { id: statusHover }
    }
}
