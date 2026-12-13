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
    readonly property var specs: (studio.deviceCatalog[device?.kind] || []).filter(p => !p.read_only && !p.readOnly)
    readonly property var spec: specs[selectedParam] || specs[0]
    readonly property string address: spec && device ? device.id + '/' + spec.key : ''
    readonly property var readout: studio.parameterReadouts[address] || {}
    readonly property var links: (studio.project.modulations || []).filter(m => m.target.device_id + '/' + m.target.key === address)
    readonly property bool automated: (studio.project.automation || []).some(a => a.target.device_id + '/' + a.target.key === address)
    readonly property var activeDial: knobs.count ? knobs.itemAt(Math.min(selectedParam, knobs.count - 1)) : null
    readonly property bool tight: height < 180
    readonly property int chainWidth: width < 1100 ? 156 : Math.min(280, Math.round(width * 0.15))
    readonly property int modWidth: width < 1200 ? 235 : Math.min(418, Math.round(width * 0.22))
    readonly property int heading: tight ? 27 : Math.round(34 * densityScale)
    signal navigate(string trackId, string deviceId)
    color: S.panel
    clip: true
    // Project the parameter's reachable target range, not a measured peak or RMS.
    function modulationRange() {
        let low = automated && !activeDial?.dragging ? readout.automation : activeDial?.value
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
        return dial?.value ?? device?.parameters[key] ?? specs[idx].defaultValue
    }
    onDeviceChanged: if (device?.id !== oldDevice) {
        oldDevice = device?.id || ''
        selectedParam = 0
        if (dials) dials.contentX = 0
    }
    property string oldDevice: ''
    Rectangle {
        id: chain
        width: root.chainWidth
        height: parent.height
        color: '#1e2228'
        Row {
            x: 12; height: root.heading; spacing: 8
            Glyph { icon: 'route'; tint: root.trackColor; anchors.verticalCenter: parent.verticalCenter }
            Ink { text: '设备链'; height: parent.height; color: S.sub; font.pixelSize: 12 }
            Ink { text: S.pad(root.devices.length); color: S.dim; height: parent.height; numeric: true; font.pixelSize: 11 }
        }
        ListView {
            x: 7; y: root.heading
            width: parent.width - 14; height: parent.height - y - 4
            clip: true; spacing: 3
            model: root.devices
            ScrollBar.vertical: ScrollBar { width: 6 }
            delegate: Pad {
                required property var modelData
                required property int index
                width: ListView.view.width
                height: root.tight ? 29 : Math.round(35 * root.densityScale)
                checked: root.device?.id === modelData.id
                alignLeft: true; flat: true
                accent: root.trackColor
                label: S.pad(index + 1) + '   ' + S.deviceName(modelData.kind)
                hint: modelData.id
                onClicked: root.choose(modelData.id)
                Glyph {
                    visible: parent.checked
                    anchors.right: parent.right; anchors.rightMargin: 7
                    anchors.verticalCenter: parent.verticalCenter
                    icon: 'right'; width: 14; tint: root.trackColor
                }
            }
        }
    }
    Ink {
        visible: !root.device
        anchors.centerIn: parent
        text: root.track ? '当前轨道没有设备' : '选择轨道以编辑设备'
        color: S.sub
    }
    Item {
        id: editor
        visible: !!root.device
        x: chain.width + 1; width: parent.width - x - root.modWidth - 1
        readonly property bool stacked: height >= 398 && (plot.visible || envelope.visible)
        height: parent.height
        Ink {
            x: 14; height: root.heading
            text: root.device ? S.deviceName(root.device.kind) + '    /    ' + root.device.kind.toUpperCase() : ''
            font.pixelSize: 13; font.weight: Font.DemiBold
        }
        Ink {
            height: root.heading; width: Math.max(0, parent.width - 200 - flip.width)
            anchors.right: flip.left; anchors.rightMargin: 12
            text: root.device?.id || ''; numeric: true; font.pixelSize: 11; color: S.dim
            horizontalAlignment: Text.AlignRight
        }
        Row {
            id: flip
            anchors.right: parent.right
            width: visible ? implicitWidth : 0
            y: Math.floor((root.heading - height) / 2); spacing: 2
            visible: dials.contentWidth > dials.width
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
            x: (plot.visible || envelope.visible) && !editor.stacked ? plot.x + plot.width + 6 : 8
            y: editor.stacked ? plot.y + plot.height + 6 : root.heading
            width: parent.width - x - 8; height: parent.height - y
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
                    model: root.specs.length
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
    }
    Rectangle {
        id: modulation
        visible: !!root.spec
        anchors.right: parent.right
        width: root.modWidth; height: parent.height
        color: '#1d2127'
        Row {
            x: 12; height: root.heading; spacing: 8
            Glyph { icon: 'scope'; tint: S.mint; anchors.verticalCenter: parent.verticalCenter }
            Ink { height: parent.height; text: '参数监视'; font.pixelSize: 12 }
            Ink { height: parent.height; width: modulation.width - 118; text: root.spec?.name || ''; color: S.amber; font.pixelSize: 12 }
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
                    readonly property var value: index === 0 ? root.activeDial?.value : index === 1 ? root.readout.automation : root.readout.effective
                    readonly property color ink: index === 0 ? S.amber : index === 1 ? S.sub : S.mint
                    Ink { height: parent.height; text: reading.modelData; color: S.sub; font.pixelSize: 12 }
                    Rectangle {
                        x: 47; width: parent.width - 154; height: 4; radius: 2
                        color: S.edge; anchors.verticalCenter: parent.verticalCenter
                        Rectangle {
                            width: parent.width * (root.activeDial && Number.isFinite(reading.value)
                                && (reading.index !== 1 || root.automated) ? root.activeDial.fractionOf(reading.value) : 0)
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
                    color: S.mint; font.pixelSize: 12
                }
                Ink {
                    x: parent.width - 90; width: 82; height: parent.height / 2; horizontalAlignment: Text.AlignRight
                    text: S.fmt(link.modelData.amount, link.modelData.mapping.startsWith('octave') ? 'oct' : link.modelData.mapping)
                    numeric: true; font.pixelSize: 12
                }
                Ink {
                    x: 8; y: parent.height / 2; height: y; width: parent.width - 32
                    readonly property var env: S.sourceValue(root.readout.source, link.modelData.source_device_id)
                    readonly property real depth: Number.isFinite(env) ? (link.modelData.bipolar ? 2 * env - 1 : env) * link.modelData.amount : 0
                    text: '调制源  ' + S.fmt(env, '') + (Number.isFinite(env)
                        ? '    ' + S.fmt(depth, link.modelData.mapping.startsWith('octave') ? 'oct' : root.spec?.unit)
                        : (link.modelData.bipolar ? '    双极' : '    单极'))
                    font.pixelSize: 11; color: S.sub
                }
                Glyph { x: parent.width - 20; y: parent.height - 19; icon: 'right'; width: 14 }
                HoverHandler { id: hover; cursorShape: Qt.PointingHandCursor }
                TapHandler { onTapped: if (link.host) root.navigate(link.host.id, link.source.id) }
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
                    knobs.itemAt(index)?.forceActiveFocus()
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
}
