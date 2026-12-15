pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import "Style.js" as S

Rectangle {
    id: root
    objectName: 'mastering.editor'
    required property var studio
    required property var track
    required property var device
    required property color accent
    required property real densityScale
    property bool readOnly: false
    property var draftValues: ({})
    property var baseValues: ({})
    property var applyingValues: null
    property string applyRequestId: ''
    property bool applyAccepted: false
    property string errorText: ''
    property bool applying: false
    property string baseProjectId: ''
    property string baseBranch: ''
    property string baseRevision: ''
    property string baseDeviceId: ''
    property var baseEpoch: 0
    readonly property var specs: (studio?.deviceCatalog?.mastering || []).filter(p => !p.read_only && !p.readOnly)
    readonly property string stateCode: !dirty ? 'committed' : applying ? 'applying'
        : identityMatches() ? 'draft' : 'stale'
    readonly property bool stale: dirty && !identityMatches()
    readonly property var changedKeys: specs.filter(p =>
        Number(valueFor(p.key)) !== Number(baseValues?.[p.key] ?? p.defaultValue)).map(p => p.key)
    readonly property bool dirty: changedKeys.length > 0
    readonly property real uiScale: S.clamp(Number(densityScale) || 1,0.9,1.35)
    readonly property int rowHeight: Math.round(45 * uiScale)
    color: 'transparent'

    function specFor(key) { return specs.find(p => p.key === key) || null }
    function committedValue(key) {
        const spec = specFor(key)
        if (!spec) return 0
        return Number(device?.parameters?.[key] ?? spec.defaultValue ?? 0)
    }
    function valueFor(key) {
        const spec = specFor(key)
        if (!spec) return 0
        return Number(draftValues?.[key] ?? committedValue(key))
    }
    function format(key,value) {
        const spec = specFor(key)
        if (!spec) return '—'
        if (spec.unit === 'bool') return Number(value) >= 0.5 ? '开' : '关'
        return S.fmt(Number(value),spec.unit)
    }
    function labelFor(key) {
        const labels = ({width:'立体声宽度',low_mono_amount:'低频转单声道',low_mono_hz:'低频转折',
            threshold_dbfs:'阈值',ratio:'压缩比',attack_ms:'起音',release_ms:'释放',
            maximum_reduction_db:'最大衰减',bypass:'旁路'})
        if (labels[key]) return labels[key]
        const match = /^band([1-3])_(.*)$/.exec(key)
        if (!match) return key
        const suffix = ({enabled:'启用',center_hz:'中心频率',gain_db:'静态增益',q:'带宽 Q',
            threshold_dbfs:'动态阈值',dynamic_range_db:'动态范围'})[match[2]] || match[2]
        return '频段 ' + match[1] + ' · ' + suffix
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
            (studio.project?.devices || []).some(d => d.id === baseDeviceId && d.kind === 'mastering')
    }
    function resetFromCommitted() {
        applying = false
        applyAccepted = false
        applyingValues = null
        applyRequestId = ''
        const next = {}
        for (const spec of specs) next[spec.key] = committedValue(spec.key)
        baseValues = Object.assign({},next)
        draftValues = Object.assign({},next)
        captureIdentity()
        errorText = ''
    }
    function refreshGuard() {
        if (applying) return
        if (dirty && !identityMatches()) {
            if (!errorText) errorText = '工程版本已变化；草稿已过期，请丢弃后从当前设备重新编辑。'
        } else if (!dirty) resetFromCommitted()
    }
    function applyIdentityMatches() {
        return !!studio && !!device &&
            baseProjectId === String(studio.project?.id || '') &&
            baseBranch === String(studio.branchName || '') &&
            Number(baseEpoch) === Number(studio.projectEpoch ?? 0) &&
            baseDeviceId === String(device.id || '') &&
            (studio.project?.devices || []).some(d => d.id === baseDeviceId && d.kind === 'mastering')
    }
    function applyingSnapshotMatches() {
        if (applyingValues === null || !applyIdentityMatches()) return false
        for (const key of Object.keys(applyingValues))
            if (!parameterValuesMatch(committedValue(key), applyingValues[key])) return false
        return true
    }
    function parameterValuesMatch(left, right) {
        const a = Number(left), b = Number(right)
        if (!Number.isFinite(a) || !Number.isFinite(b)) return false
        const floatA = Math.fround(a), floatB = Math.fround(b)
        return Number.isFinite(floatA) && floatA === floatB
    }
    function completeApplyIfReady() {
        if (!applying || !applyAccepted) return
        if (!applyIdentityMatches()) {
            applying = false
            applyAccepted = false
            applyingValues = null
            applyRequestId = ''
            errorText = '参数提交时工程、分支或设备已切换；请重新检查当前设备。'
        } else if (applyingSnapshotMatches()) resetFromCommitted()
    }
    function setDraft(key,value) {
        const spec = specFor(key), number = Number(value)
        if (readOnly || stale || applying || !spec || !Number.isFinite(number)) return false
        if (number < Number(spec.min) || number > Number(spec.max)) {
            errorText = '数值超出设备目录范围：' + S.fmt(Number(spec.min),spec.unit) + ' – ' + S.fmt(Number(spec.max),spec.unit)
            return false
        }
        const next = Object.assign({},draftValues || {})
        next[key] = number
        draftValues = next
        errorText = ''
        return true
    }
    function sliderFraction(key,value) {
        const spec = specFor(key)
        if (!spec || Number(spec.max) <= Number(spec.min)) return 0
        const low = Number(spec.min), high = Number(spec.max), clamped = S.clamp(Number(value),low,high)
        if (key.endsWith('_hz') && low > 0) return S.clamp(Math.log(clamped / low) / Math.log(high / low),0,1)
        return S.clamp((clamped - low) / (high - low),0,1)
    }
    function sliderValue(key,fraction) {
        const spec = specFor(key)
        if (!spec) return 0
        const low = Number(spec.min), high = Number(spec.max), t = S.clamp(Number(fraction),0,1)
        if (key.endsWith('_hz') && low > 0) return low * Math.pow(high / low,t)
        return low + (high - low) * t
    }
    function setSliderStep(key,direction,fine) {
        const fraction = sliderFraction(key,valueFor(key)) + direction * (fine ? 0.001 : 0.01)
        return setDraft(key,sliderValue(key,fraction))
    }
    function groupKeys(name) {
        if (name === 'lowMono') return ['low_mono_amount','low_mono_hz']
        if (name === 'stereoWidth') return ['width']
        if (name === 'crestControl') return ['threshold_dbfs','ratio','attack_ms','release_ms','maximum_reduction_db']
        return []
    }
    function applyPreset(name) {
        if (readOnly || stale || applying) return
        const preset = name === 'Clean Bus'
            ? {width:1.0,low_mono_amount:0.7,low_mono_hz:120,threshold_dbfs:-8,ratio:1.6,attack_ms:8,release_ms:130,maximum_reduction_db:2}
            : name === 'Wide Air'
            ? {width:1.28,low_mono_amount:0.8,low_mono_hz:140,threshold_dbfs:-10,ratio:1.25,attack_ms:12,release_ms:180,maximum_reduction_db:1,
               band3_enabled:1,band3_center_hz:6200,band3_gain_db:1.2,band3_q:0.8,band3_threshold_dbfs:-26,band3_dynamic_range_db:-1}
            : {width:1.05,low_mono_amount:1,low_mono_hz:110,threshold_dbfs:-10,ratio:3,attack_ms:28,release_ms:120,maximum_reduction_db:4,
               band2_enabled:1,band2_center_hz:220,band2_gain_db:-0.7,band2_q:1.1,band2_threshold_dbfs:-20,band2_dynamic_range_db:-1.5}
        const next = Object.assign({},draftValues || {})
        let count = 0
        for (const key of Object.keys(preset)) {
            const spec = specFor(key), value = Number(preset[key])
            if (spec && value >= Number(spec.min) && value <= Number(spec.max)) { next[key] = value; ++count }
        }
        if (!count) { errorText = '母带参数目录尚未就绪，无法载入此预设。'; return }
        draftValues = next
        errorText = ''
    }
    function applyDraft() {
        if (readOnly || applying || !dirty) return
        if (!identityMatches()) { errorText = '工程版本已变化；草稿不会自动重基。请丢弃后重新编辑。'; return }
        const operations = []
        const targetValues = {}
        for (const key of changedKeys) {
            const spec = specFor(key), value = valueFor(key)
            operations.push({op:'parameter.set',target:baseDeviceId + '/' + key,
                value:value,unit:String(spec.unit || '')})
            targetValues[key] = value
        }
        if (!operations.length) return
        applyingValues = targetValues
        applyAccepted = false
        applying = true
        errorText = ''
        applyRequestId = studio.dispatchBatchWithId(operations,'编辑母带处理器',baseRevision,baseBranch)
    }
    function discardDraft() { resetFromCommitted() }
    function acceptApplyResult(requestId, ok, error) {
        if (!applying || String(requestId) !== applyRequestId) return false
        if (!ok) {
            applying = false
            applyAccepted = false
            applyingValues = null
            applyRequestId = ''
            errorText = error || '母带参数提交失败；已提交参数保持不变。'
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
        applyingValues = null
        applyRequestId = ''
        errorText = '母带参数提交超时；草稿仍保留，可重试或丢弃。'
        return true
    }
    function onProjectUpdated() {
        if (applying) {
            if (!applyIdentityMatches()) {
                if (applyAccepted) completeApplyIfReady()
                return
            }
            if (applyingSnapshotMatches()) {
                completeApplyIfReady()
                return
            }
            if (applyAccepted) {
                applying = false
                applyAccepted = false
                applyingValues = null
                applyRequestId = ''
                errorText = '提交已返回成功，但当前设备参数与草稿不同；草稿已过期。'
            }
            return
        }
        if (!dirty) resetFromCommitted()
        else if (!identityMatches())
            errorText = '工程版本已变化；当前草稿已过期，尚未写入工程。'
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
        objectName: 'mastering.applyTimeout'
        interval: 30000
        running: root.applying
        repeat: false
        onTriggered: root.expireApply(root.applyRequestId)
    }

    component ParameterRow: Item {
        id: row
        required property string parameterKey
        readonly property var spec: root.specFor(parameterKey)
        readonly property bool toggle: spec && (spec.unit === 'bool' || spec.value_type === 'toggle' || spec.valueType === 'toggle')
        objectName: 'mastering.parameterRow:' + parameterKey
        width: parent ? parent.width : 0; height: root.rowHeight
        visible: !!spec
        Ink {
            x: 0; width: 86; height: parent.height
            text: root.labelFor(row.parameterKey); color: S.sub; font.pixelSize: 10; elide: Text.ElideRight
            ToolTip.visible: labelHover.hovered; ToolTip.text: row.parameterKey
            HoverHandler { id: labelHover }
        }
        Slider {
            visible: !!row.spec && !row.toggle
            x: 88; width: Math.max(45,parent.width - 252); height: parent.height
            from: 0; to: 1; stepSize: 0.001
            value: root.sliderFraction(row.parameterKey,root.valueFor(row.parameterKey))
            enabled: !root.readOnly && !root.stale && !root.applying
            objectName: 'mastering.parameter:' + row.parameterKey
            onMoved: root.setDraft(row.parameterKey,root.sliderValue(row.parameterKey,value))
            Keys.onLeftPressed: event => { root.setSliderStep(row.parameterKey,-1,!!(event.modifiers & Qt.ShiftModifier)); event.accepted = true }
            Keys.onDownPressed: event => { root.setSliderStep(row.parameterKey,-1,!!(event.modifiers & Qt.ShiftModifier)); event.accepted = true }
            Keys.onRightPressed: event => { root.setSliderStep(row.parameterKey,1,!!(event.modifiers & Qt.ShiftModifier)); event.accepted = true }
            Keys.onUpPressed: event => { root.setSliderStep(row.parameterKey,1,!!(event.modifiers & Qt.ShiftModifier)); event.accepted = true }
        }
        Entry {
            visible: !!row.spec && !row.toggle
            x: parent.width - 158; width: 69; height: Math.round(26 * root.uiScale); anchors.verticalCenter: parent.verticalCenter
            numeric: true; pixels: Math.round(10 * root.uiScale)
            objectName: 'mastering.parameterValue:' + row.parameterKey
            value: String(root.valueFor(row.parameterKey)); display: root.format(row.parameterKey,root.valueFor(row.parameterKey))
            enabled: !root.readOnly && !root.stale && !root.applying
            hint: '双击输入物理数值，回车后仍须明确应用草稿'
            onCommit: text => root.setDraft(row.parameterKey,Number(text))
        }
        Switch {
            visible: !!row.spec && row.toggle
            x: 89; width: 61; height: Math.round(29 * root.uiScale); anchors.verticalCenter: parent.verticalCenter
            objectName: 'mastering.parameterValue:' + row.parameterKey
            checked: root.valueFor(row.parameterKey) >= 0.5
            enabled: !root.readOnly && !root.stale && !root.applying
            onToggled: root.setDraft(row.parameterKey,checked ? 1 : 0)
        }
        Ink {
            objectName: 'mastering.committedValue:' + row.parameterKey
            anchors.right: parent.right; width: 84; height: parent.height; horizontalAlignment: Text.AlignRight
            text: '已提交 ' + root.format(row.parameterKey,root.committedValue(row.parameterKey))
            color: Number(root.valueFor(row.parameterKey)) === Number(root.committedValue(row.parameterKey)) ? S.dim : S.amber
            font.pixelSize: 9; numeric: true; elide: Text.ElideLeft
        }
    }
    Row {
        id: toolbar
        x: 8; y: 4; width: parent.width - 16; height: 30; spacing: 4
        Ink {
            id: toolbarTitle
            width: root.width < 740 ? 55 : 80; height: parent.height
            text: '母带总线'; color: S.sub; font.pixelSize: 12
        }
        Pad {
            id: cleanPreset
            objectName: 'mastering.preset:Clean Bus'
            width: root.width < 740 ? 74 : 91; height: 26; flat: true; pixels: 10
            label: 'Clean Bus'; hint: '清洁总线 · 载入草稿，不会自动提交'
            enabled: !root.readOnly && !root.stale && !root.applying
            onClicked: root.applyPreset('Clean Bus')
        }
        Pad {
            id: widePreset
            objectName: 'mastering.preset:Wide Air'
            width: root.width < 740 ? 68 : 82; height: 26; flat: true; pixels: 10
            label: 'Wide Air'; hint: '低频居中、空气感宽度 · 载入草稿'
            enabled: !root.readOnly && !root.stale && !root.applying
            onClicked: root.applyPreset('Wide Air')
        }
        Pad {
            id: punchPreset
            objectName: 'mastering.preset:Punch Control'
            width: root.width < 740 ? 94 : 105; height: 26; flat: true; pixels: 10
            label: 'Punch Control'; hint: '稳健 M/S 独立峰值控制 · 载入草稿'
            enabled: !root.readOnly && !root.stale && !root.applying
            onClicked: root.applyPreset('Punch Control')
        }
        Item {
            width: Math.max(0,parent.width - toolbarTitle.width - cleanPreset.width - widePreset.width -
                punchPreset.width - 7 * toolbar.spacing - bypass.width - discard.width - apply.width)
            height: 1
        }
        Switch {
            id: bypass
            objectName: 'mastering.parameter:bypass'
            Accessible.name: '母带旁路'
            Accessible.description: '切换母带处理旁路；须按“应用参数”提交草稿。'
            text: '旁路'
            width: root.width < 740 ? 76 : 80; height: 28
            visible: !!root.specFor('bypass')
            checked: root.valueFor('bypass') >= 0.5
            enabled: !root.readOnly && !root.stale && !root.applying
            leftPadding: 33; rightPadding: 0
            contentItem: Ink {
                text: '旁路'; color: bypass.checked ? S.amber : S.sub; font.pixelSize: 10
                horizontalAlignment: Text.AlignLeft; verticalAlignment: Text.AlignVCenter
            }
            indicator: Rectangle {
                x: 1; y: Math.floor((bypass.height - height) / 2)
                width: 26; height: 16; radius: 8
                color: bypass.checked ? S.amber : S.light
                border.color: bypass.activeFocus ? S.amber : S.line
                Rectangle {
                    x: bypass.checked ? parent.width - width - 2 : 2; y: 2
                    width: 12; height: 12; radius: 6
                    color: bypass.checked ? S.edge : S.sub
                }
            }
            ToolTip.visible: hover.hovered; ToolTip.text: '旁路母带处理草稿，须按“应用参数”提交'
            HoverHandler { id: hover }
            onToggled: root.setDraft('bypass',checked ? 1 : 0)
        }
        Pad { id: discard
            objectName: 'mastering.discard'; width: root.width < 740 ? 54 : 58
            height: 25; flat: true; label: '丢弃'
            enabled: root.dirty && !root.applying
            onClicked: root.discardDraft()
        }
        Pad { id: apply
            objectName: 'mastering.apply'; width: root.width < 740 ? 76 : 82
            height: 25; label: root.applying ? '提交中…' : '应用参数'
            checked: true; solid: true; accent: S.amber
            enabled: root.dirty && !root.stale && !root.readOnly && !root.applying
            onClicked: root.applyDraft()
        }
    }
    Row {
        id: statusRow
        x: 8; y: 35; width: parent.width - 16; height: 24; spacing: 8
        Ink {
            objectName: 'mastering.draftState'
            width: 94; height: parent.height; color: stateCode === 'stale' ? S.red : stateCode === 'draft' ? S.amber : S.mint
            readonly property string stateCode: root.stateCode
            text: stateCode === 'stale' ? '版本已过期' : stateCode === 'draft' ? '有未提交改动'
                : stateCode === 'applying' ? '正在应用' : '已提交'
            font.pixelSize: 11
        }
        Ink {
            width: parent.width - 103; height: parent.height; color: S.dim; font.pixelSize: 10
            text: root.readOnly ? '冻结来源 · 只读' : 'M/S 峰值独立 · EQ 取最大 L/R · 低频单声道可选'
            elide: Text.ElideRight
            HoverHandler { id: infoHover; cursorShape: Qt.PointingHandCursor }
            ToolTip.visible: infoHover.hovered; ToolTip.text: 'M/S 中侧分别进行峰值控制；动态 EQ 检测器取最大 L/R；低频转单声道为可选处理。'
        }
    }
    Ink {
        objectName: 'mastering.error'
        x: 8; y: 60; width: parent.width - 16; height: visible ? 28 : 0
        visible: !!root.errorText; text: root.errorText; color: S.red; font.pixelSize: 11; elide: Text.ElideRight
        HoverHandler { id: errorHover; cursorShape: Qt.PointingHandCursor }
        ToolTip.visible: errorHover.hovered && visible; ToolTip.text: text
    }
    Flickable {
        id: viewport
        x: 8; y: 62 + (root.errorText ? 30 : 0); width: parent.width - 16
        height: Math.max(0,parent.height - y - 5)
        contentWidth: width; contentHeight: Math.max(height,content.height + 8)
        clip: true; boundsBehavior: Flickable.StopAtBounds
        ScrollBar.vertical: ScrollBar { width: 7 }
        Column {
            id: content
            width: viewport.width; spacing: 7
            Grid {
                id: topGroups
                width: parent.width; columns: width >= 820 ? 2 : 1; spacing: 7
                Rectangle {
                    objectName: 'mastering.group:lowMono'
                    width: topGroups.columns === 2 ? Math.floor((topGroups.width - topGroups.spacing)/2) : topGroups.width
                    height: 38 + root.groupKeys('lowMono').filter(k => !!root.specFor(k)).length * (root.rowHeight + 1)
                    radius: 5; color: S.panel; border.color: S.line
                    Ink { x: 9; y: 3; height: 26; text: '低频单声道保护'; color: S.mint; font.pixelSize: 12; font.weight: Font.DemiBold }
                    Column {
                        x: 8; y: 31; width: parent.width - 16; spacing: 1
                        Repeater { model: root.groupKeys('lowMono'); delegate: ParameterRow { required property string modelData; parameterKey: modelData } }
                    }
                }
                Rectangle {
                    objectName: 'mastering.group:stereoWidth'
                    width: topGroups.columns === 2 ? Math.floor((topGroups.width - topGroups.spacing)/2) : topGroups.width
                    height: 38 + root.groupKeys('stereoWidth').filter(k => !!root.specFor(k)).length * (root.rowHeight + 1)
                    radius: 5; color: S.panel; border.color: S.line
                    Ink { x: 9; y: 3; height: 26; text: '立体声宽度'; color: S.mint; font.pixelSize: 12; font.weight: Font.DemiBold }
                    Column {
                        x: 8; y: 31; width: parent.width - 16; spacing: 1
                        Repeater { model: root.groupKeys('stereoWidth'); delegate: ParameterRow { required property string modelData; parameterKey: modelData } }
                    }
                }
                Rectangle {
                    objectName: 'mastering.group:crestControl'
                    width: topGroups.columns === 2 ? Math.floor((topGroups.width - topGroups.spacing)/2) : topGroups.width
                    height: 38 + root.groupKeys('crestControl').filter(k => !!root.specFor(k)).length * (root.rowHeight + 1)
                    radius: 5; color: S.panel; border.color: S.line
                    Ink { x: 9; y: 3; height: 26; text: 'M/S 独立峰值控制'; color: S.amber; font.pixelSize: 12; font.weight: Font.DemiBold }
                    Column {
                        x: 8; y: 31; width: parent.width - 16; spacing: 1
                        Repeater { model: root.groupKeys('crestControl'); delegate: ParameterRow { required property string modelData; parameterKey: modelData } }
                    }
                }
            }
            Rectangle {
                objectName: 'mastering.group:dynamicEQ'
                width: parent.width
                readonly property int columns: width >= 820 ? 2 : 1
                readonly property int bandRows: Math.ceil(3 / columns)
                height: 38 + bandRows * (34 + 6 * (root.rowHeight + 1) + 8) + 8
                radius: 5; color: S.panel; border.color: S.line
                Ink { x: 9; y: 4; height: 26; text: '动态均衡 · 三段钟形修正'; color: S.lilac; font.pixelSize: 12; font.weight: Font.DemiBold }
                Grid {
                    id: bandGrid
                    x: 8; y: 32; width: parent.width - 16; columns: parent.columns; spacing: 7
                    Repeater {
                        model: [1,2,3]
                        delegate: Rectangle {
                            id: bandCard
                            required property int modelData
                            readonly property string prefix: 'band' + modelData + '_'
                            readonly property var keys: [prefix+'enabled',prefix+'center_hz',prefix+'gain_db',prefix+'q',prefix+'threshold_dbfs',prefix+'dynamic_range_db']
                            width: bandGrid.columns === 2 ? Math.floor((bandGrid.width - bandGrid.spacing)/2) : bandGrid.width
                            height: 34 + keys.filter(k => !!root.specFor(k)).length * (root.rowHeight + 1)
                            radius: 4; color: S.recess; border.color: S.line
                            Ink {
                                x: 8; y: 2; width: parent.width - 16; height: 28
                                text: 'BAND ' + bandCard.modelData + (root.valueFor(bandCard.prefix+'enabled') >= 0.5 ? ' · 已启用' : ' · 旁路')
                                color: root.valueFor(bandCard.prefix+'enabled') >= 0.5 ? S.lilac : S.dim
                                font.pixelSize: 10; font.weight: Font.DemiBold
                            }
                            Column {
                                x: 7; y: 29; width: parent.width - 14; spacing: 1
                                Repeater { model: bandCard.keys; delegate: ParameterRow { required property string modelData; parameterKey: modelData } }
                            }
                        }
                    }
                }
            }
            Ink {
                width: parent.width; height: 22; text: '母带处理位于总线汇总后、最终限幅器前；不增加延迟，也不替代 True Peak 限幅器。'
                color: S.dim; font.pixelSize: 10; wrapMode: Text.Wrap
            }
        }
    }
    Rectangle {
        visible: root.readOnly
        anchors.fill: parent; color: Qt.alpha(S.edge,0.42); z: 20
        Ink { anchors.right: parent.right; anchors.top: parent.top; anchors.margins: 9; text: '冻结来源 · 只读'; color: '#e7c99d'; font.pixelSize: 10 }
    }
}
