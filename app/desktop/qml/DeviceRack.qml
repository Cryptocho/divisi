pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import "Style.js" as S

Rectangle {
    id: root
    required property var studio
    required property var track
    required property color trackColor
    property real densityScale: 1
    property string selectedId: ''
    property int selectedParam: 0
    readonly property var devices: (track?.device_ids || []).map(id => S.byId(studio.project.devices, id)).filter(Boolean)
    readonly property var device: S.byId(devices, selectedId) || devices.find(d => d.kind === 'filter') || devices[0]
    readonly property bool isFilter: device?.kind === 'filter'
    readonly property bool dedicated: S.instrument(device?.kind) || ['lfo', 'mastering'].includes(device?.kind)
    readonly property bool collapsible: dedicated && width < 1020
    readonly property bool sourceFrozen: !!track?.pre_fader_freeze
    readonly property bool missingExternal: device?.kind === 'external'
    readonly property var externalBinding: missingExternal ? (device?.external || ({})) : ({})
    readonly property bool externalFrozenFallbackAllowed:
        externalBinding.fallback_policy === 'frozen_only'
    readonly property var externalTrackImpact:
        (studio.externalRecoveryStatus?.tracks || []).find(item => item.track_id === track?.id) || ({})
    readonly property var externalParameters: externalBinding.parameters || []
    readonly property var externalParameterRows: externalParameters.map(p => ({
        key:p.key, name:p.name || p.key, minimum:p.minimum, maximum:p.maximum,
        value:device?.parameters?.[p.key] ?? p.default_value, unit:p.unit || '',
        defaultValue:p.default_value, automatable:!!p.automatable
    }))
    readonly property string externalStateHash: String(externalBinding.state_hash || '')
    readonly property string externalStateStatus:
        String(studio.delivery?.pluginStateStatuses?.[externalStateHash] || '')
    readonly property string externalStateLabel: {
        if (!externalStateHash) return '没有保存的原生状态'
        if (externalStateStatus === 'available') return '原生状态已保留并通过 SHA-256 校验'
        if (externalStateStatus === 'missing') return '状态哈希仍在工程中，但状态数据缺失'
        if (externalStateStatus === 'corrupt') return '状态数据校验失败；原有引用未修改'
        return '正在检查保存的原生状态…'
    }
    readonly property string externalFreezeLabel: {
        if (!externalFrozenFallbackAllowed)
            return '工程策略为“拒绝冻结回退”；此设备不可用于离线导出'
        if (!sourceFrozen)
            return '没有冻结绑定；缺失设备轨道不可离线导出'
        if (externalTrackImpact.freeze_binding_current)
            return '冻结依赖与资产元数据当前；导出仍须校验 PCM 字节'
        return '冻结绑定无效或过期：' +
            String(externalTrackImpact.freeze_reason || '尚未通过依赖校验')
    }
    property bool showInspector: false
    readonly property var specs: missingExternal ? [] : (studio.deviceCatalog[device?.kind] || [])
        .filter(p => !p.read_only && !p.readOnly &&
            !(device?.kind === 'limiter' && p.key === 'lookahead_frames'))
        .map(p => sourceFrozen ? Object.assign({}, p, {
            read_only: true, readOnly: true, automatable: false, modulatable: false
        }) : p)
    readonly property var spec: specs[selectedParam] || specs[0]
    readonly property string address: spec && device ? device.id + '/' + spec.key : ''
    readonly property var activeDial: knobs.count
        ? knobs.itemAt(Math.min(selectedParam,knobs.count - 1)) : null
    readonly property string automationWriteTargetLabel: {
        const address = String(studio.automationWriteTarget || '')
        const separator = address.indexOf('/')
        if (separator <= 0) return address
        const deviceId = address.slice(0, separator)
        const key = address.slice(separator + 1)
        const targetDevice = S.byId(studio.project.devices, deviceId)
        const host = (studio.project.tracks || []).find(item =>
            (item.device_ids || []).includes(deviceId))
        const targetParameter = (studio.deviceCatalog[targetDevice?.kind] || [])
            .find(item => item.key === key)
        return [host?.name ? S.title(host.name) : '', targetDevice ? S.deviceName(targetDevice.kind) : '',
                targetParameter?.name || key].filter(Boolean).join(' · ')
    }
    readonly property var readout: studio.parameterReadouts[address] || {}
    readonly property var links: (studio.project.modulations || []).filter(m => m.target.device_id + '/' + m.target.key === address)
    readonly property bool automated: (studio.project.automation || []).some(a => a.target.device_id + '/' + a.target.key === address)
    readonly property var automationLanes: (studio.project.automation || [])
        .filter(a => a.target.device_id + '/' + a.target.key === address)
    readonly property bool automationWriteInterpolationSupported:
        automationLanes.length === 1 && ['linear', 'step'].includes(automationLanes[0].interpolation)
    readonly property var automationSpanStart: automationLanes.length === 1 &&
        automationLanes[0].points?.length ? S.time(automationLanes[0].points[0].at) : NaN
    readonly property var automationSpanEnd: automationLanes.length === 1 &&
        automationLanes[0].points?.length ? S.time(automationLanes[0].points[automationLanes[0].points.length - 1].at) : NaN
    readonly property bool automationPlayheadInSpan: Number.isFinite(automationSpanStart) &&
        Number.isFinite(automationSpanEnd) && studio.playheadQuarterNotes >= automationSpanStart &&
        studio.playheadQuarterNotes < automationSpanEnd
    readonly property bool targetWriteArmed: studio.automationWriteArmed &&
        studio.automationWriteTarget === address
    readonly property bool automationReadHeadAvailable: Number.isFinite(readout.automation)
    readonly property bool canArmAutomation: !!spec?.automatable &&
        automationWriteInterpolationSupported && automationReadHeadAvailable &&
        automationPlayheadInSpan && !!studio.playing
    readonly property string automationWriteHint:
        studio.automationWriteArmed && !targetWriteArmed
            ? '写入目标：' + automationWriteTargetLabel
            : !spec?.automatable ? '此参数不支持自动化'
        : automationLanes.length === 0 ? '读取模式：先为此参数创建自动化曲线'
        : automationLanes.length > 1 ? '存在多条同目标曲线，无法安全写入'
        : automationLanes[0].interpolation === 'cubic' ? '平滑立方曲线暂不支持保形写入'
        : targetWriteArmed && !studio.playing ? '写入已锁定；播放期间才会录制'
        : !studio.playing ? '读取模式：播放后可武装写入'
        : !automationPlayheadInSpan ? '游标在曲线区间外；不会填补曲线空白'
        : !automationReadHeadAvailable ? '自动化实时值暂不可用；不会写入基础值'
        : targetWriteArmed ? '写入已锁定到此参数；手势松开后恢复曲线读取'
        : studio.automationWriteArmed ? '写入目标：' + automationWriteTargetLabel
        : '读取模式：手调后回到自动化曲线'
    readonly property var baseValue: targetWriteArmed
        ? activeDial?.baseValue ?? readout.base ?? S.parameterBase(device?.parameters,spec)
        : activeDial?.value ?? readout.base ?? S.parameterBase(device?.parameters,spec)
    readonly property bool tight: height < 180
    readonly property int chainWidth: width < 1100 ? 156 : Math.min(280, Math.round(width * 0.15))
    readonly property int modWidth: width < 1200 ? 235 : Math.min(418, Math.round(width * 0.22))
    readonly property int heading: tight ? 27 : Math.round(34 * densityScale)
    signal navigate(string trackId, string deviceId)
    signal addKind(string kind)
    signal requestRemoval(string id, string kind)
    signal openEditor(string editor)
    function inspect(key) {
        const idx = specs.findIndex(p => p.key === key)
        if (idx >= 0) selectedParam = idx
    }
    function inspectExternalState() {
        if (externalStateHash && studio.delivery &&
            typeof studio.delivery.inspectPluginState === 'function')
            studio.delivery.inspectPluginState(externalStateHash)
    }
    function fraction(value) {
        if (!spec || !Number.isFinite(value) || spec.max <= spec.min) return 0
        if (activeDial) return activeDial.fractionOf(value)
        return S.clamp((value - spec.min) / (spec.max - spec.min),0,1)
    }
    color: S.panel
    clip: true
    // Project the parameter's reachable target range, not a measured peak or RMS.
    function modulationRange() {
        let low = automated && !activeDial?.dragging && Number.isFinite(readout.automation) ? readout.automation : baseValue
        if (!Number.isFinite(low) || !spec || !links.length) return ''
        let high = low
        for (const m of links) {
            const a = m.bipolar ? -m.amount : 0
            const b = m.amount
            if (['octave', 'octaves', 'exponential'].includes(m.mapping)) {
                if (low < 0) return ''
                low *= Math.pow(2, Math.min(a,b))
                high *= Math.pow(2, Math.max(a,b))
            } else {
                low += Math.min(a,b)
                high += Math.max(a,b)
            }
        }
        return S.fmt(S.clamp(low,spec.min,spec.max),spec.unit === '%' ? '%' : '') + ' – ' + S.fmt(S.clamp(high,spec.min,spec.max),spec.unit)
    }
    function choose(id) { selectedId = id; selectedParam = 0; dials.contentX = 0 }
    function param(key, fallback) {
        const idx = specs.findIndex(p => p.key === key)
        if (idx < 0) return device?.parameters[key] ?? fallback
        const dial = knobs.count > idx ? knobs.itemAt(idx) as Knob : null
        return dial?.value ?? S.parameterBase(device?.parameters,specs[idx])
    }
    function disarmFrozenSourceWrite() {
        if (!studio.automationWriteArmed) return
        const target = String(studio.automationWriteTarget || '').split('/')[0]
        const owner = (studio.project.tracks || []).find(item =>
            (item.device_ids || []).includes(target))
        if (target && owner?.pre_fader_freeze)
            studio.setAutomationWriteArmed(false, '')
    }
    onDeviceChanged: if (device?.id !== oldDevice) {
        oldDevice = device?.id || ''
        selectedParam = 0; showInspector = false
        if (dials) dials.contentX = 0
        inspectExternalState()
    }
    onExternalStateHashChanged: inspectExternalState()
    Component.onCompleted: inspectExternalState()
    onSourceFrozenChanged: {
        if (sourceFrozen && activeDial?.dragging) activeDial.finish(true)
        disarmFrozenSourceWrite()
        if (sourceFrozen && shelf.visible) shelf.close()
    }
    property string oldDevice: ''
    Connections {
        target: root.studio
        function onProjectEpochChanged() {
            root.selectedId = ''
            root.selectedParam = 0; root.showInspector = false
            if (dials) dials.contentX = 0
            if (root.studio.automationWriteArmed)
                root.studio.setAutomationWriteArmed(false, '')
            root.inspectExternalState()
        }
        function onProjectChanged() { root.disarmFrozenSourceWrite() }
    }
    DeviceChain {
        id: chain
        width: root.chainWidth; height: parent.height; heading: root.heading
        studio: root.studio; track: root.track; devices: root.devices; device: root.device
        accent: root.trackColor; densityScale: root.densityScale
        missingDevice: root.missingExternal; frozenSource: root.sourceFrozen
        readOnlyRecovery: root.studio.readOnlyRecovery
        onChoose: id => root.choose(id)
        onAddKind: kind => root.addKind(kind)
        onRequestRemoval: (id,kind) => root.requestRemoval(id,kind)
        presetsAvailable: !!root.spec && !root.missingExternal && !root.studio.readOnlyRecovery
        onShowPresets: shelf.open()
        onRouting: root.openEditor('routing')
    }
    PresetShelf {
        id: shelf
        studio: root.studio; device: root.device
        accent: root.trackColor; densityScale: root.densityScale
        enabled: !root.sourceFrozen && !root.missingExternal && !root.studio.readOnlyRecovery
    }
    Ink {
        visible: !root.track
        anchors.centerIn: parent; color: S.sub; text: '选择轨道以检查设备'
    }
    Pad {
        visible: !root.device && !!root.track
        enabled: !root.sourceFrozen && !root.studio.readOnlyRecovery
        anchors.centerIn: parent; icon: 'plus'; label: '添加设备'
        onClicked: chain.openCatalog()
    }
    Rectangle {
        id: missingInspector
        objectName: 'device.missingInspector'
        visible: root.missingExternal
        x: chain.width + 1; width: Math.max(0,parent.width - x); height: parent.height
        color: S.panel; clip: true
        Column {
            x: 12; y: 6; width: Math.max(0,parent.width - 24); spacing: 2
            Row {
                width: parent.width; height: 22; spacing: 8
                Ink { text: '缺失插件'; color: S.red; font.pixelSize: 13; font.weight: Font.DemiBold }
                Ink {
                    text: '仅检查 · 不会加载、执行或自动替换'
                    color: S.sub; font.pixelSize: 11
                }
            }
            Ink {
                objectName: 'device.missingIdentity'
                width: parent.width; height: 30; wrapMode: Text.Wrap
                text: [String(root.externalBinding.format || '未知格式').toUpperCase(),
                       String(root.externalBinding.class_id || '未知插件 ID'),
                       '版本 ' + String(root.externalBinding.version || '未知')].join('   ·   ')
                color: S.ink; font.pixelSize: 11
            }
            Ink {
                objectName: 'device.missingState'
                width: parent.width; height: 19; elide: Text.ElideRight
                text: root.externalStateLabel +
                    (root.externalStateHash ? '   ·   ' + root.externalStateHash.slice(0,12) : '')
                color: root.externalStateStatus === 'available' ? S.mint
                    : root.externalStateStatus === 'corrupt' ? S.red : S.sub
                font.pixelSize: 11
            }
            Ink {
                objectName: 'device.missingFreeze'
                width: parent.width; height: 19; elide: Text.ElideRight
                text: root.externalFreezeLabel
                color: root.sourceFrozen ? S.amber : S.sub; font.pixelSize: 11
            }
            Rectangle { width: parent.width; height: 1; color: S.line }
            Flickable {
                width: parent.width; height: Math.max(0, missingInspector.height - y - 6)
                clip: true; contentHeight: parameterColumn.implicitHeight
                Column {
                    id: parameterColumn
                    width: parent.width; spacing: 1
                    Repeater {
                        model: root.externalParameterRows
                        delegate: Row {
                            id: parameterRow
                            required property var modelData
                            objectName: 'device.missingParameter:' + modelData.key
                            width: parameterColumn.width; height: 20; spacing: 8
                            Ink {
                                width: Math.min(132,parent.width * 0.32); height: parent.height
                                text: parameterRow.modelData.name; color: S.sub; font.pixelSize: 11; elide: Text.ElideRight
                            }
                            Ink {
                                objectName: 'device.missingParameterValue:' + parameterRow.modelData.key
                                width: Math.max(0,parent.width - Math.min(132,parent.width * 0.32) - 8)
                                height: parent.height; color: S.ink; numeric: true; font.pixelSize: 11
                                text: S.fmt(Number(parameterRow.modelData.value), parameterRow.modelData.unit) +
                                    '   [' + S.fmt(Number(parameterRow.modelData.minimum), parameterRow.modelData.unit) +
                                    ' … ' + S.fmt(Number(parameterRow.modelData.maximum), parameterRow.modelData.unit) + ']'
                                elide: Text.ElideRight
                            }
                        }
                    }
                    Ink {
                        visible: root.externalParameterRows.length === 0
                        width: parent.width; height: 20; color: S.dim; font.pixelSize: 11
                        text: '无稳定参数描述；工程中保留的参数值不会被修改。'
                    }
                }
            }
        }
    }
    Item {
        id: editor
        visible: !!root.device && !root.missingExternal
        enabled: !root.sourceFrozen && !root.studio.readOnlyRecovery
        x: chain.width + 1; width: parent.width - x - (modulation.visible ? root.modWidth + 1 : 0)
        readonly property bool stacked: height >= 398 && (plot.visible || envelope.visible)
        height: parent.height
        Ink {
            x: 14; height: root.heading
            text: root.device ? S.deviceName(root.device.kind) + '    /    ' + root.device.kind.toUpperCase() : ''
            font.pixelSize: 13; font.weight: Font.DemiBold
        }
        Ink {
            height: root.heading; width: Math.max(0, parent.width - 200 - flip.width - reveal.width)
            anchors.right: reveal.left; anchors.rightMargin: 12
            text: root.device?.id || ''; numeric: true; font.pixelSize: 11; color: S.dim
            horizontalAlignment: Text.AlignRight
        }
        Pad {
            id: reveal
            anchors.right: flip.left
            y: (root.heading - height)/2; height: 25
            width: visible ? 32 : 0; visible: root.collapsible
            objectName: 'device.inspector'
            flat: true; icon: 'scope'; checked: root.showInspector; hint: '参数监视'
            onClicked: root.showInspector = !root.showInspector
        }
        Row {
            id: flip
            anchors.right: parent.right
            width: visible ? implicitWidth : 0
            y: Math.floor((root.heading - height) / 2); spacing: 2
            visible: !root.dedicated && dials.contentWidth > dials.width
            Pad {
                width: 26; height: 24; icon: 'left'; hint: '上一组参数'; flat: true
                enabled: dials.contentX > 0
                onClicked: dials.contentX = Math.max(0, dials.contentX - dials.width)
            }
            Pad {
                width: 26; height: 24; icon: 'right'; hint: '下一组参数'; flat: true
                enabled: dials.contentX < dials.contentWidth - dials.width
                onClicked: dials.contentX = Math.min(dials.contentWidth - dials.width, dials.contentX + dials.width)
            }
        }
        Rectangle { y: root.heading - 1; width: parent.width; height: 1; color: S.line }
        Flickable {
            id: panelViewport
            visible: root.dedicated
            y: root.heading; width: editor.width; height: Math.max(0,editor.height - y)
            contentWidth: Math.max(590,width); contentHeight: Math.max(205,height)
            clip: true; boundsBehavior: Flickable.StopAtBounds
            interactive: contentWidth > width || contentHeight > height
            ScrollBar.horizontal: ScrollBar { height: 8; policy: panelViewport.contentWidth > panelViewport.width ? ScrollBar.AlwaysOn : ScrollBar.AlwaysOff }
            ScrollBar.vertical: ScrollBar { width: 8 }
            Loader {
                width: panelViewport.contentWidth; height: panelViewport.contentHeight
                active: root.dedicated
                enabled: root.visible && root.dedicated
                sourceComponent: !root.dedicated ? null : root.device?.kind === 'synth' ? synthPanel
                    : root.device?.kind === 'lfo' ? lfoPanel
                    : root.device?.kind === 'sampler' || root.device?.kind === 'drums' ? samplerPanel
                    : root.device?.kind === 'modular' ? modularPanel
                    : root.device?.kind === 'mastering' ? masteringPanel : null
            }
            Component {
                id: synthPanel
                SynthPanel {
                    studio: root.studio; track: root.track; device: root.device
                    accent: root.trackColor; densityScale: root.densityScale
                    onInspect: key => root.inspect(key)
                }
            }
            Component {
                id: samplerPanel
                SamplerPanel {
                    studio: root.studio; track: root.track; device: root.device
                    accent: root.trackColor; densityScale: root.densityScale
                    onInspect: key => root.inspect(key)
                }
            }
            Component {
                id: lfoPanel
                LfoCurveEditor {
                    studio: root.studio; track: root.track; device: root.device
                    accent: root.trackColor; densityScale: root.densityScale
                    onInspect: key => root.inspect(key)
                }
            }
            Component {
                id: modularPanel
                ModularEditor {
                    studio: root.studio; track: root.track; device: root.device
                    accent: root.trackColor; densityScale: root.densityScale
                    readOnly: root.sourceFrozen
                }
            }
            Component {
                id: masteringPanel
                MasteringEditor {
                    studio: root.studio; track: root.track; device: root.device
                    accent: root.trackColor; densityScale: root.densityScale
                    readOnly: root.sourceFrozen
                }
            }
        }
        FilterResponse {
            id: plot
            visible: root.isFilter && editor.width >= 540
            x: 10; y: root.heading + 9
            width: editor.stacked ? editor.width - 20 : Math.min(660, Math.round(editor.width * (editor.width > 1300 ? 0.39 : 0.34)))
            height: editor.stacked ? Math.round(editor.height * 0.49) : editor.height - y - 9
            cutoff: root.param('cutoff', 0)
            resonance: root.param('resonance', 0.707)
            mode: root.param('mode', 0)
            effective: root.studio.parameterReadouts[root.device?.id + '/cutoff']?.effective || 0
            sampleRate: root.studio.project.sample_rate || 0
        }
        EnvelopeScope {
            id: envelope
            visible: root.device?.kind === 'envelope' && editor.width >= 540
            x: plot.x; y: plot.y; width: plot.width; height: plot.height
            studio: root.studio; device: root.device; track: root.track
            onNavigate: (trackId, deviceId) => root.navigate(trackId,deviceId)
        }
        Flickable {
            id: dials
            visible: !root.dedicated
            x: (plot.visible || envelope.visible) && !editor.stacked ? plot.x + plot.width + 6 : 8
            y: editor.stacked ? plot.y + plot.height + 6 : root.heading
            width: parent.width - x - 8
            height: Math.max(0, parent.height - y - (latency.visible ? latency.height + 6 : 0))
            contentWidth: cells.width; contentHeight: cells.height
            clip: true; boundsBehavior: Flickable.StopAtBounds
            ScrollBar.horizontal: ScrollBar { height: 8; policy: dials.contentWidth > dials.width ? ScrollBar.AlwaysOn : ScrollBar.AlwaysOff }
            ScrollBar.vertical: ScrollBar { width: 8 }
            readonly property int columns: Math.max(1, Math.min(root.specs.length,
                Math.floor(width / Math.max(81, Math.round((root.tight ? 81 : 96) * root.densityScale)))))
            Grid {
                id: cells
                columns: dials.height < 250 ? Math.max(1, root.specs.length) : dials.columns
                x: Math.max(0, Math.floor((dials.width - width) / 2))
                y: Math.max(0, Math.floor((dials.height - height) / 2))
                rowSpacing: 12
                Repeater {
                    id: knobs
                    model: root.visible && !root.dedicated ? root.specs.length : 0
                    delegate: Knob {
                        required property int index
                        width: Math.max(81, Math.min(Math.round(136 * root.densityScale), Math.floor(dials.width / dials.columns)))
                        height: Math.min(Math.round(139 * Math.max(0.91,root.densityScale)), dials.height - 10)
                        studio: root.studio
                        device: root.device
                        spec: root.specs[index]
                        accent: S.amber
                        selected: root.spec === spec || index === root.selectedParam
                        onInspected: root.selectedParam = index
                        onActiveFocusChanged: if (activeFocus) {
                            if (x < dials.contentX) dials.contentX = x
                            else if (x + width > dials.contentX + dials.width) dials.contentX = x + width - dials.width
                            if (y < dials.contentY) dials.contentY = y
                            else if (y + height > dials.contentY + dials.height) dials.contentY = y + height - dials.height
                        }
                    }
                }
            }
        }
        LatencyControl {
            id: latency
            objectPrefix: 'device.latency'
            visible: root.device?.kind === 'limiter' && !root.dedicated
            x: 8; y: parent.height - height - 6
            width: Math.max(0, parent.width - 16)
            studio: root.studio; track: root.track; device: root.device
            densityScale: root.densityScale; editable: true
        }
    }
    Rectangle {
        id: modulation
        visible: !!root.spec && !['modular', 'mastering'].includes(root.device?.kind) &&
            (!root.collapsible || root.showInspector)
        enabled: !root.sourceFrozen && !root.studio.readOnlyRecovery
        anchors.right: parent.right
        width: root.modWidth; height: parent.height
        color: '#1d2127'
        Row {
            x: 12; height: root.heading; spacing: 5
            Glyph { icon: 'scope'; tint: S.mint; anchors.verticalCenter: parent.verticalCenter }
            Ink {
                height: parent.height; width: 52
                text: '参数监视'; color: S.sub; font.pixelSize: 12
            }
            Ink {
                height: parent.height; width: Math.max(32, modulation.width - 228)
                text: root.spec?.name || ''; color: S.amber; font.pixelSize: 12
                elide: Text.ElideRight
            }
            Pad {
                objectName: 'device.automationWrite'
                width: 72; height: 24; glyphSize: 14; pixels: 11
                anchors.verticalCenter: parent.verticalCenter
                flat: true; icon: 'pen'
                checked: root.targetWriteArmed
                label: root.targetWriteArmed ? '已武装'
                    : root.studio.automationWriteArmed ? '切换' : '写入'
                hint: root.automationWriteHint
                enabled: root.targetWriteArmed || root.canArmAutomation
                onClicked: root.studio.setAutomationWriteArmed(
                    !root.targetWriteArmed, root.targetWriteArmed ? '' : root.address)
            }
            Pad {
                objectName: 'device.automation'
                width: 24; height: 23; glyphSize: 15; anchors.verticalCenter: parent.verticalCenter
                flat: true; icon: 'pen'; hint: '编辑此参数的自动化'
                enabled: !!root.spec?.automatable
                onClicked: root.openEditor('automation')
            }
        }
        Rectangle { y: root.heading - 1; width: parent.width; height: 1; color: S.line }
        Column {
            id: readings
            x: 12; y: root.heading + 2; width: parent.width - 24
            Repeater {
                model: ['基础值', '自动化', '有效值']
                delegate: Item {
                    id: reading
                    required property int index
                    required property string modelData
                    width: readings.width; height: root.tight ? 20 : 25
                    readonly property var value: index === 0 ? root.baseValue : index === 1 ? root.readout.automation : root.readout.effective
                    readonly property color ink: index === 0 ? S.amber : index === 1 ? S.sub : S.mint
                    Ink { height: parent.height; text: reading.modelData; color: S.sub; font.pixelSize: 12 }
                    Rectangle {
                        x: 47; width: parent.width - 154; height: 4; radius: 2
                        color: S.edge; anchors.verticalCenter: parent.verticalCenter
                        Rectangle {
                            width: parent.width * (reading.index !== 1 || root.automated ? root.fraction(reading.value) : 0)
                            height: parent.height; radius: 2; color: reading.ink
                        }
                    }
                    Ink {
                        anchors.right: parent.right; height: parent.height; width: 103
                        horizontalAlignment: Text.AlignRight
                        color: reading.ink; numeric: true; font.pixelSize: 12
                        text: reading.index === 1 && !root.automated ? '—' : S.fmt(reading.value, root.spec?.unit)
                    }
                }
            }
            Ink {
                width: parent.width; height: root.tight ? 17 : 19; font.pixelSize: 10
                color: root.targetWriteArmed ? S.amber : S.sub
                text: root.automationWriteHint
                elide: Text.ElideRight
                visible: (!!root.spec?.automatable || root.studio.automationWriteArmed) &&
                    root.height >= 120
            }
            Ink {
                width: parent.width; height: 23; font.pixelSize: 11
                visible: root.height >= 202 && !!text
                color: S.mint
                readonly property string rangeText: root.modulationRange()
                text: rangeText ? '调制范围   ' + rangeText : ''
                HoverHandler { cursorShape: Qt.PointingHandCursor }
                TapHandler {
                    onTapped: {
                        const id = root.links[0]?.source_device_id
                        const host = root.studio.project.tracks.find(t => t.device_ids.includes(id))
                        if (host) root.navigate(host.id,id)
                    }
                }
            }
        }
        ListView {
            id: routing
            x: 8; y: readings.y + readings.height + 4; width: parent.width - 16
            height: parameterTable.visible ? Math.min(106, Math.max(28,contentHeight)) : parent.height - y - 3
            clip: true; spacing: 3
            model: root.links
            ScrollBar.vertical: ScrollBar { width: 6 }
            delegate: Rectangle {
                id: link
                required property var modelData
                readonly property var source: S.byId(root.studio.project.devices, modelData.source_device_id)
                readonly property var side: S.byId(root.studio.project.tracks, source?.sidechain_track_id)
                readonly property var host: root.studio.project.tracks.find(t => t.device_ids.includes(modelData.source_device_id))
                width: ListView.view.width; height: root.tight ? 40 : 48; radius: 4
                color: hover.hovered ? S.hover : S.light
                Ink {
                    x: 8; width: parent.width - 99; height: parent.height / 2
                    text: (link.side ? S.title(link.side.name) + '  ›  ' : '') + S.deviceName(link.source?.kind || '')
                        + (link.modelData.source_port && link.modelData.source_port !== 'out' ? ' · ' + link.modelData.source_port : '')
                    color: S.mint; font.pixelSize: 12
                }
                Ink {
                    x: parent.width - 90; width: 82; height: parent.height / 2; horizontalAlignment: Text.AlignRight
                    text: S.fmt(link.modelData.amount, link.modelData.mapping.startsWith('octave') ? 'oct' : link.modelData.mapping)
                    numeric: true; font.pixelSize: 12
                }
                Ink {
                    x: 8; y: parent.height / 2; height: y; width: parent.width - 32
                    readonly property var env: S.sourceValue(root.readout.source,link.modelData.source_device_id,link.modelData.source_port || 'out')
                    readonly property real depth: Number.isFinite(env) ? (link.modelData.bipolar ? 2 * env - 1 : env) * link.modelData.amount : 0
                    text: '调制源  ' + S.fmt(env, '') + (Number.isFinite(env)
                        ? '    ' + S.fmt(depth, link.modelData.mapping.startsWith('octave') ? 'oct' : root.spec?.unit)
                        : (link.modelData.bipolar ? '    双极' : '    单极'))
                    font.pixelSize: 11; color: S.sub
                }
                Glyph { x: parent.width - 20; y: parent.height - 19; icon: 'right'; width: 14 }
                HoverHandler { id: hover; cursorShape: Qt.PointingHandCursor }
                TapHandler { onTapped: if (link.host && link.source) root.navigate(link.host.id, link.source.id) }
                ToolTip.visible: hover.hovered
                ToolTip.text: '追踪来源  ' + link.modelData.source_device_id
            }
            Ink { visible: !root.links.length; text: '无调制连线'; color: S.dim; x: 4; y: 2; font.pixelSize: 12 }
        }
        ListView {
            id: parameterTable
            visible: root.height >= 380
            x: 8; y: routing.y + routing.height + 10; width: parent.width - 16
            height: Math.max(0,parent.height - y - 6)
            model: visible ? root.specs : []
            clip: true; spacing: 1
            ScrollBar.vertical: ScrollBar { width: 6 }
            header: Ink { x: 5; height: 27; text: '设备参数'; color: S.sub; font.pixelSize: 12 }
            delegate: Pad {
                required property var modelData
                required property int index
                width: parameterTable.width - 6; height: Math.round(27 * root.densityScale)
                checked: root.selectedParam === index; flat: true
                hint: modelData.name
                onClicked: {
                    root.selectedParam = index
                    if (!root.dedicated) knobs.itemAt(index)?.forceActiveFocus()
                }
                Ink {
                    x: 6; width: parent.width - 115; height: parent.height
                    text: parent.modelData.name; font.pixelSize: 12
                }
                Ink {
                    anchors.right: parent.right; anchors.rightMargin: 6; width: 98; height: parent.height
                    horizontalAlignment: Text.AlignRight; color: parent.foreground
                    text: S.fmt(root.param(parent.modelData.key,parent.modelData.defaultValue), parent.modelData.unit)
                    font.pixelSize: 11; numeric: true
                }
            }
        }
    }
    Rectangle {
        objectName: 'device.frozenSourceNotice'
        visible: root.sourceFrozen
        z: 8
        x: 8; y: 3; width: Math.max(0, parent.width - 16); height: Math.round(28 * root.densityScale)
        radius: 4
        color: '#30271e'
        border.width: 1; border.color: '#745631'
        Ink {
            objectName: 'device.frozenSourceNotice.text'
            anchors.fill: parent; anchors.leftMargin: 9; anchors.rightMargin: 9
            text: '冻结来源已锁定 · 需编辑音源时，请在混音器该轨道选择「解冻」'
            color: '#e7c99d'; font.pixelSize: 11
            verticalAlignment: Text.AlignVCenter; elide: Text.ElideRight
        }
    }
}
