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
    signal navigate(string trackId, string deviceId)

    color: S.panel
    clip: true
    objectName: "routingPanel"

    readonly property var project: studio.project || ({})
    readonly property var tracks: project.tracks || []
    readonly property var devices: project.devices || []
    readonly property var modulations: project.modulations || []
    readonly property var parameters: studio.deviceCatalog || ({})
    readonly property var sourceCatalog: studio.modulationSourceCatalog || ({})
    readonly property string projectContextKey: JSON.stringify([
        String(project.id || ""), Number(studio.projectEpoch || 0),
        String(track?.id || ""), String(device?.id || "")
    ])
    property string feedback: ""
    property string newSendTargetId: ""
    property string newModSourceAddress: ""
    property string newModTargetAddress: ""
    onProjectContextKeyChanged: {
        feedback = ""
        newSendTargetId = ""
        newModSourceAddress = ""
        newModTargetAddress = ""
        initializeChoices()
    }
    function ownerTrack(deviceId) {
        return tracks.find(t => (t.device_ids || []).includes(deviceId)) || null
    }
    function pathExists(start, end, edges, visited) {
        if (start === end) return true
        if (visited.includes(start)) return false
        visited.push(start)
        const node = edges.find(edge => edge.id === start)
        if (!node) return false
        for (const next of node.to) if (pathExists(next, end, edges, visited)) return true
        return false
    }
    function routeWouldCycle(from, to, excludedKind, excludedId) {
        if (!from || !to) return false
        const edges = tracks.map(t => ({id: t.id, to: []}))
        const add = (a, b) => {
            const node = edges.find(edge => edge.id === a)
            if (node && b) node.to.push(b)
        }
        for (const t of tracks) {
            if (t.output_id && !(excludedKind === "output" && t.id === excludedId)) add(t.id, t.output_id)
            for (const send of (t.sends || [])) {
                const omit = excludedKind === "send" && send.id === excludedId && t.id === root.track?.id
                if (!omit) add(t.id, send.target_track_id)
            }
            for (const deviceId of (t.device_ids || [])) {
                const dev = devices.find(item => item.id === deviceId)
                for (const pad of (dev?.pads || [])) if (pad.output_track_id) add(t.id, pad.output_track_id)
            }
        }
        for (const dev of devices) {
            if (!dev.sidechain_track_id || (excludedKind === "device" && dev.id === excludedId)) continue
            const owner = ownerTrack(dev.id)
            if (owner) add(dev.sidechain_track_id, owner.id)
        }
        return pathExists(to, from, edges, [])
    }
    function modulationWouldCycle(sourceDeviceId, targetDeviceId, excludedId) {
        if (!sourceDeviceId || !targetDeviceId) return false
        const edges = devices.map(d => ({id: d.id, to: []}))
        for (const link of modulations) {
            if (link.id === excludedId) continue
            const node = edges.find(edge => edge.id === link.source_device_id)
            if (node) node.to.push(link.target?.device_id || "")
        }
        const node = edges.find(edge => edge.id === sourceDeviceId)
        if (node) node.to.push(targetDeviceId)
        return pathExists(targetDeviceId, sourceDeviceId, edges, [])
    }
    function outputOptions() {
        if (!track || track.kind === "reference") return []
        if (track.kind === "master") {
            return [{value: "", label: "默认立体声输出"}].concat((project.outputs || []).map(output => ({
                value: output.id, label: output.name + " · " + output.channels + " ch"
            })))
        }
        const options = []
        if (tracks.some(t => t.kind === "master")) options.push({value: "", label: "Master（默认）"})
        for (const dest of tracks) {
            if (!["bus", "master"].includes(dest.kind) || dest.id === track.id) continue
            if (dest.id !== track.output_id && routeWouldCycle(track.id, dest.id, "output", track.id)) continue
            options.push({value: dest.id, label: (dest.kind === "bus" ? "总线 · " : "Master · ") + S.title(dest.name)})
        }
        return options
    }
    function sendOptions(excludedSendId) {
        if (!track || track.kind === "reference") return []
        const current = (track.sends || []).find(s => s.id === excludedSendId)?.target_track_id || ""
        return tracks.filter(dest => ["bus", "master"].includes(dest.kind) && dest.id !== track.id &&
                (dest.id === current || !routeWouldCycle(track.id, dest.id, "send", excludedSendId)))
            .sort((a, b) => (a.kind === "bus" ? 0 : 1) - (b.kind === "bus" ? 0 : 1) ||
                Number(a.order || 0) - Number(b.order || 0))
            .map(dest => ({value: dest.id, label: (dest.kind === "bus" ? "FX Return / Bus · " : "Master · ") + S.title(dest.name)}))
    }
    function detectorOptions(deviceId) {
        const owner = ownerTrack(deviceId)
        const options = [{value: "", label: "关闭外部检测"}]
        if (!owner) return options
        const current = devices.find(d => d.id === deviceId)?.sidechain_track_id || ""
        for (const source of tracks) {
            if (source.kind === "reference" || source.id === owner.id) continue
            if (source.id !== current && routeWouldCycle(source.id, owner.id, "device", deviceId)) continue
            options.push({value: source.id, label: S.title(source.name) + " · " + (S.kinds[source.kind] || source.kind)})
        }
        return options
    }
    function sourceOptions() {
        const result = []
        for (const host of tracks) {
            for (const id of (host.device_ids || [])) {
                const dev = devices.find(item => item.id === id)
                if (!dev) continue
                for (const source of (sourceCatalog[dev.kind] || [])) {
                    if (source.scope !== "global") continue
                    const port = source.port || source.key
                    result.push({
                        value: dev.id + "/" + port,
                        label: S.title(host.name) + "  ›  " + S.deviceName(dev.kind) + "  ·  " + source.name,
                        hint: dev.id + "/" + port + " · " + source.unit,
                        deviceId: dev.id, port: port, unit: source.unit
                    })
                }
            }
        }
        return result
    }
    function targetOptions(excludedLinkId, sourceDeviceId) {
        const result = []
        for (const dev of devices) {
            const host = ownerTrack(dev.id)
            if (!host) continue
            for (const spec of (parameters[dev.kind] || [])) {
                if (!spec.automatable || spec.read_only || spec.readOnly) continue
                if (sourceDeviceId && modulationWouldCycle(sourceDeviceId, dev.id, excludedLinkId)) continue
                result.push({
                    value: dev.id + "/" + spec.key,
                    label: S.title(host.name) + "  ›  " + S.deviceName(dev.kind) + "  ·  " + spec.name,
                    hint: dev.id + "/" + spec.key + "  ·  " + spec.unit,
                    deviceId: dev.id, trackId: host.id, key: spec.key, unit: spec.unit, min: spec.min, max: spec.max
                })
            }
        }
        return result
    }
    function linksForTrack() {
        const ids = track?.device_ids || []
        return modulations.filter(link => ids.includes(link.target?.device_id) || ids.includes(link.source_device_id))
    }
    function sourcesForLink(link) {
        return sourceOptions().filter(source => source.deviceId === link.source_device_id ||
            !modulationWouldCycle(source.deviceId, link.target?.device_id || "", link.id))
    }
    function optionsForLink(link) { return targetOptions(link.id, link.source_device_id) }
    function allSidechainDevices() {
        return (track?.device_ids || []).map(id => devices.find(d => d.id === id)).filter(dev =>
            !!dev && !["synth", "sampler", "drums", "lfo", "macro"].includes(dev.kind))
    }
    function makeId(prefix) { return studio.newEntityId(prefix) }
    function initializeChoices() {
        const sends = sendOptions("")
        if (!sends.some(item => item.value === newSendTargetId)) newSendTargetId = sends[0]?.value || ""
        const sources = sourceOptions()
        if (!sources.some(item => item.value === newModSourceAddress)) newModSourceAddress = sources[0]?.value || ""
        const targets = targetOptions("", newModSourceAddress.split("/")[0])
        if (!targets.some(item => item.value === newModTargetAddress)) newModTargetAddress = targets[0]?.value || ""
    }
    function addSend() {
        const options = sendOptions("")
        const targetId = options.some(item => item.value === newSendTargetId) ? newSendTargetId : (options[0]?.value || "")
        if (!track || !targetId) { feedback = "没有可用的无反馈 FX Return / 总线目标"; return }
        studio.dispatchOperation("routing.send.add", {
            track_id: track.id, id: makeId("send"), target_track_id: targetId,
            gain: 1, pre_fader: false, sidechain: false
        })
    }
    function addModulation() {
        const source = sourceOptions().find(item => item.value === newModSourceAddress)
        const targets = targetOptions("", source?.deviceId || "")
        const target = targets.find(item => item.value === newModTargetAddress) || targets[0]
        if (!source || !target) { feedback = "请选择实际的全局调制端口与无环目标"; return }
        studio.dispatchOperation("modulation.connect", {
            id: makeId("mod"), source: source.value, target: target.value,
            depth: 0, unit: target.unit === "Hz" ? "octave" : target.unit, bipolar: true
        })
    }
    function updateDetector(dev, fields) {
        studio.dispatchOperation("device.sidechain.set", {device_id: dev.id, fields: fields})
    }
    function addLinkLabel() { return Object.keys(sourceCatalog).length ? "选择全局源端口" : "等待全局源目录" }

    Component.onCompleted: initializeChoices()
    onSourceCatalogChanged: initializeChoices()
    onTrackChanged: { feedback = ""; initializeChoices() }
    Connections {
        target: root.studio
        function onOperationFinished(ok, error) {
            if (!root.visible) return
            root.feedback = ok ? "操作已通过工程验证并提交" : (error || "操作失败")
        }
        function onProjectChanged() {
            root.feedback = ""
            root.initializeChoices()
        }
    }

    Row {
        id: header
        x: 12; y: 4; height: Math.round(31 * root.densityScale); spacing: 8
        Glyph { icon: "route"; width: 18; height: 18; tint: root.accent; anchors.verticalCenter: parent.verticalCenter }
        Ink { text: "路由与调制"; color: S.ink; font.pixelSize: 14; font.weight: Font.DemiBold; height: parent.height }
        RoutePicker {
            width: Math.min(265, Math.max(165, root.width * 0.19))
            height: parent.height
            studio: root.studio; densityScale: root.densityScale
            options: root.tracks.filter(t => t.kind !== "reference").map(t => ({value:t.id,label:S.title(t.name) + " · " + (S.kinds[t.kind] || t.kind)}))
            value: root.track?.id || ""
            placeholder: "选择轨道"
            onChosen: (value, option) => root.studio.selectTrack(value)
        }
    }

    Flickable {
        id: scroller
        x: 0; y: header.y + header.height + 2
        width: parent.width; height: parent.height - y
        contentWidth: width; contentHeight: sections.height + 12
        clip: true; boundsBehavior: Flickable.StopAtBounds
        ScrollBar.vertical: ScrollBar { width: 7; policy: scroller.contentHeight > scroller.height ? ScrollBar.AsNeeded : ScrollBar.AlwaysOff }

        Column {
            id: sections
            x: 10; y: 4; width: scroller.width - 20; spacing: 7

            Rectangle {
                width: sections.width; height: 83; radius: 6; color: S.recess; border.color: S.line
                Row {
                    x: 10; y: 8; height: 22; spacing: 7
                    Glyph { icon: "route"; width: 15; height: 15; tint: S.amber; anchors.verticalCenter: parent.verticalCenter }
                    Ink { text: "主输出"; height: parent.height; font.pixelSize: 12; color: S.sub }
                    Ink {
                        text: root.track?.kind === "reference" ? "参考轨不参与路由" :
                            root.track?.kind === "master" ? "选择实际输出端口" : "选择 Bus / Master；反馈路径会被图校验拒绝"
                        height: parent.height; font.pixelSize: 11; color: S.dim
                    }
                }
                RoutePicker {
                    x: 10; y: 38; width: Math.min(parent.width - 20, 410); height: 30
                    studio: root.studio; densityScale: root.densityScale
                    options: root.outputOptions()
                    value: root.track?.output_id || ""
                    placeholder: root.track?.kind === "master" ? "默认立体声输出" : "Master（默认）"
                    enabled: !!root.track && root.track.kind !== "reference"
                    onChosen: (value, option) => root.studio.dispatchOperation("routing.output.set", {
                        track_id: root.track.id, output_id: value
                    })
                }
            }

            Rectangle {
                width: sections.width
                height: 70 + Math.max(22, (root.track?.sends || []).length * Math.round(48 * root.densityScale))
                radius: 6; color: S.recess; border.color: S.line
                Column {
                    id: sendColumn
                    x: 8; y: 5; width: parent.width - 16; spacing: 4
                    Row {
                        width: parent.width; height: 25; spacing: 6
                        Glyph { icon: "mix"; width: 15; height: 15; tint: S.lilac; anchors.verticalCenter: parent.verticalCenter }
                        Ink { text: "FX Return 发送"; height: parent.height; font.pixelSize: 12; color: S.sub }
                        Ink {
                            width: Math.max(80, parent.width - 290); height: parent.height
                            visible: parent.width > 760
                            text: "音频发送可叠加；侧链发送仅供检测器"
                            font.pixelSize: 10; color: S.dim
                        }
                    }
                    Row {
                        width: parent.width; height: 28; spacing: 6
                        RoutePicker {
                            objectName: "routing.sendTarget"
                            width: Math.min(245, Math.max(150, parent.width - 100)); height: parent.height
                            studio: root.studio; densityScale: root.densityScale
                            options: root.sendOptions("")
                            value: root.newSendTargetId
                            placeholder: "选择 FX Return / Bus"
                            onChosen: (value, option) => root.newSendTargetId = value
                        }
                        Pad {
                            width: 85; height: parent.height; label: "新增发送"; icon: "plus"
                            enabled: root.sendOptions("").length > 0 && !!root.track && root.track.kind !== "reference"
                            pixels: 11; hint: "添加一条经过反馈检查的发送"
                            onClicked: root.addSend()
                        }
                    }
                    Repeater {
                        model: root.track?.sends || []
                        delegate: RouteSend {
                            required property var modelData
                            required property int index
                            width: sendColumn.width; height: Math.round(48 * root.densityScale)
                            studio: root.studio; densityScale: root.densityScale
                            track: root.track; send: modelData
                            targets: root.sendOptions(modelData.id)
                            onRejected: message => root.feedback = message
                        }
                    }
                    Ink {
                        visible: (root.track?.sends || []).length === 0
                        x: 6; width: sendColumn.width - 12; height: 20
                        text: "尚无发送。添加时默认选择一个无反馈 Bus / FX Return。"
                        color: S.dim; font.pixelSize: 11
                    }
                }
            }

            Rectangle {
                width: sections.width
                height: 43 + Math.max(30, root.allSidechainDevices().length * Math.round(39 * root.densityScale))
                radius: 6; color: S.recess; border.color: S.line
                Column {
                    id: detectorColumn
                    x: 8; y: 5; width: parent.width - 16; spacing: 3
                    Row {
                        width: parent.width; height: 30; spacing: 7
                        Glyph { icon: "scope"; width: 15; height: 15; tint: S.mint; anchors.verticalCenter: parent.verticalCenter }
                        Ink { text: "设备检测器来源"; height: parent.height; font.pixelSize: 12; color: S.sub }
                        Ink {
                            text: "设备侧链 + send.sidechain 共用反馈图校验"
                            height: parent.height; font.pixelSize: 10; color: S.dim
                        }
                    }
                    Repeater {
                        model: root.allSidechainDevices()
                        delegate: Item {
                            required property var modelData
                            required property int index
                            width: detectorColumn.width; height: Math.round(39 * root.densityScale)
                            readonly property var detectorTracks: root.detectorOptions(modelData.id)
                            Ink {
                                x: 4; width: Math.max(105, parent.width * 0.24); height: parent.height
                                text: S.deviceName(modelData.kind) + "  ·  " + modelData.id
                                color: root.device?.id === modelData.id ? root.accent : S.ink
                                font.pixelSize: 11; elide: Text.ElideRight
                                HoverHandler { id: deviceHover; cursorShape: Qt.PointingHandCursor }
                                TapHandler { onTapped: if (root.track) root.navigate(root.track.id, modelData.id) }
                                ToolTip.visible: deviceHover.hovered
                                ToolTip.text: "打开设备控制  ·  " + modelData.id
                            }
                            RoutePicker {
                                x: Math.max(112, parent.width * 0.24); y: 4
                                width: Math.max(140, parent.width * 0.45); height: parent.height - 8
                                studio: root.studio; densityScale: root.densityScale
                                options: parent.detectorTracks
                                value: modelData.sidechain_track_id || ""
                                placeholder: "关闭检测器来源"
                                onChosen: (value, option) => root.updateDetector(modelData, {
                                    source_track_id: value || null, pre_fader: modelData.sidechain_pre_fader !== false
                                })
                            }
                            Pad {
                                x: parent.width - width - 4; y: 4; width: 105; height: parent.height - 8
                                label: modelData.sidechain_pre_fader === false ? "Post-fader" : "Pre-fader"
                                checked: modelData.sidechain_pre_fader !== false
                                accent: S.lilac; pixels: 10
                                hint: "检测器取源轨推子前 / 后信号"
                                enabled: !!modelData.sidechain_track_id
                                onClicked: root.updateDetector(modelData, {
                                    source_track_id: modelData.sidechain_track_id || null,
                                    pre_fader: modelData.sidechain_pre_fader === false
                                })
                            }
                        }
                    }
                    Ink {
                        visible: root.allSidechainDevices().length === 0
                        x: 6; width: detectorColumn.width - 12; height: 20
                        text: root.track?.device_ids?.length ? "此设备链没有可用的外部检测器输入" : "当前轨道没有设备"
                        color: S.dim; font.pixelSize: 11
                    }
                }
            }

            Rectangle {
                width: sections.width
                height: 77 + Math.max(22, root.linksForTrack().length * Math.round(82 * root.densityScale))
                radius: 6; color: S.recess; border.color: S.line
                Column {
                    id: modColumn
                    x: 8; y: 5; width: parent.width - 16; spacing: 4
                    Row {
                        width: parent.width; height: 25; spacing: 6
                        Glyph { icon: "link"; width: 15; height: 15; tint: S.lilac; anchors.verticalCenter: parent.verticalCenter }
                        Ink { text: "全局调制连线"; height: parent.height; font.pixelSize: 12; color: S.sub }
                        Ink {
                            width: Math.max(80, parent.width - 190); height: parent.height
                            visible: parent.width > 760
                            text: "仅使用公开全局端口；不含声部内部源"
                            font.pixelSize: 10; color: S.dim
                        }
                    }
                    Row {
                        width: parent.width; height: 28; spacing: 6
                        RoutePicker {
                            width: Math.min(245, Math.max(155, (parent.width - 97) / 2)); height: parent.height
                            studio: root.studio; densityScale: root.densityScale
                            options: root.sourceOptions()
                            value: root.newModSourceAddress
                            placeholder: root.addLinkLabel()
                            onChosen: (value, option) => root.newModSourceAddress = value
                        }
                        RoutePicker {
                            width: Math.min(245, Math.max(155, (parent.width - 97) / 2)); height: parent.height
                            studio: root.studio; densityScale: root.densityScale
                            options: root.targetOptions("", root.newModSourceAddress.split("/")[0])
                            value: root.newModTargetAddress
                            placeholder: "选择参数目标"
                            onChosen: (value, option) => root.newModTargetAddress = value
                        }
                        Pad {
                            width: 85; height: parent.height; label: "添加连线"; icon: "plus"
                            enabled: root.sourceOptions().length > 0 && root.targetOptions("", root.newModSourceAddress.split("/")[0]).length > 0
                            pixels: 11; hint: "创建无调制反馈的全局链接"
                            onClicked: root.addModulation()
                        }
                    }
                    Repeater {
                        model: root.linksForTrack()
                        delegate: ModulationLink {
                            required property var modelData
                            required property int index
                            width: modColumn.width; height: Math.round(82 * root.densityScale)
                            studio: root.studio; densityScale: root.densityScale
                            modulation: modelData
                            sourceOptions: root.sourcesForLink(modelData)
                            targetOptions: root.optionsForLink(modelData)
                            readout: root.studio.parameterReadouts[
                                (modelData.target?.device_id || "") + "/" + (modelData.target?.key || "")] || ({})
                            onRejected: message => root.feedback = message
                            onInspectRequested: deviceId => {
                                const host = root.ownerTrack(deviceId)
                                if (host) {
                                    root.studio.selectTrack(host.id)
                                    root.navigate(host.id, deviceId)
                                }
                            }
                        }
                    }
                    Ink {
                        visible: root.linksForTrack().length === 0
                        x: 6; width: modColumn.width - 12; height: 20
                        text: root.sourceOptions().length
                            ? "本轨道目标暂无调制连线；选择实际来源与参数目标后可创建。"
                            : "暂无已暴露的全局源端口；不能猜测或使用声部内部源。"
                        color: S.dim; font.pixelSize: 11
                    }
                }
            }

            Ink {
                visible: !!root.feedback || !!root.studio.errorText
                width: sections.width; height: 24
                text: root.studio.errorText || root.feedback
                color: root.studio.errorText ? S.red : S.mint
                font.pixelSize: 11; elide: Text.ElideRight
            }
        }
    }
}
