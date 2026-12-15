pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import "Style.js" as S

Item {
    id: root
    required property var studio
    required property var device
    required property var track
    required property color accent
    required property string source
    required property string destination
    property real densityScale: 1
    signal select(string from, string to)
    signal inspect(string key)
    objectName: 'synth.matrix'
    // This is the instrument-local source catalog, not the routing graph's
    // ports. Per-note envelope and expression sources never leave the synth.
    readonly property var sources: (studio?.synthModulationSourceCatalog || [])
        .filter(s => s.device_kind === 'synth' && s.graph_port === false)
        .map(s => {
            const scope = s.scope === 'per_note' ? '逐音' : '全局'
            const expression = {velocity:'力度', keytrack:'键位', pressure:'压力', timbre:'音色'}
            if (s.key.startsWith('env')) return [s.key, '包络 ' + s.key.slice(3), 1, scope]
            if (s.key.includes('lfo')) return [s.key, scope + ' LFO ' + s.key.split('lfo')[1], 2, scope]
            if (s.key.startsWith('macro')) return [s.key, '宏 ' + s.key.slice(5), 4, scope]
            return [s.key, expression[s.key] || s.name, 3, scope]
        })
    readonly property var destinations: [
        ['pitch_semitones','音高','半音'], ['filter_cutoff_octaves','截止','八度'],
        ['oscillator1_level','A 电平','线性'], ['oscillator2_level','B 电平','线性'], ['stereo_width','宽度','线性']
    ]
    readonly property int gap: Math.round(6 * densityScale)
    readonly property int bar: Math.max(23, Math.round(26 * densityScale))
    readonly property int rowHeight: Math.max(22, Math.round(25 * densityScale))
    readonly property var specs: {
        const result = {}
        for (const spec of studio?.deviceCatalog?.synth || []) if (spec.key.startsWith('mod_')) result[spec.key] = spec
        return result
    }
    property int group: 0
    property int column: -1
    readonly property var columns: column < 0 ? destinations : [destinations[column]]
    readonly property var rows: sources.filter(s => group === 0 || s[2] === group
        || (group === 5 && columns.some(d => value(address(s[0], d[0])) !== 0)))
    readonly property string key: address(source, destination)
    readonly property var target: destinations.find(d => d[0] === destination)
    readonly property var selectedSource: sources.find(s => s[0] === source)
    readonly property string origin: selectedSource?.[1] || ''
    readonly property int sourceWidth: Math.min(152, Math.max(78, Math.round(table.width * 0.17)))
    readonly property int cellWidth: Math.floor((table.width - sourceWidth - 9) / columns.length)
    function address(src, dest) { return 'mod_' + src + '_' + dest }
    function value(k) { return device?.parameters?.[k] ?? specs[k]?.defaultValue ?? 0 }
    function choose(src, dst) { select(src, dst); inspect(address(src, dst)) }
    function polarityHint(sourceId, destinationId) {
        if (!['pitch_semitones','filter_cutoff_octaves','stereo_width'].includes(destinationId)) return ''
        const modernUnipolar = ['env1','env2','velocity','pressure','timbre'].includes(sourceId)
        const legacyV1 = Number(device?.algorithm_version || 2) === 1
        const unipolar = legacyV1 ? false : modernUnipolar
        return (unipolar ? '单极 0…1' : '双极 −1…1') +
            (legacyV1 && modernUnipolar ? ' · 旧版 v1' : '')
    }
    function reveal(i) {
        if (i < 0 || !viewport) return
        const top = i * rowHeight
        if (top < viewport.contentY) viewport.contentY = top
        else if (top + rowHeight > viewport.contentY + viewport.height)
            viewport.contentY = Math.max(0, top + rowHeight - viewport.height)
    }
    function filter(groupIndex, destinationIndex) {
        group = groupIndex
        column = destinationIndex
        const first = rows.find(s => s[0] === source) || rows[0]
        if (first) {
            let d = column < 0 ? destination : destinations[column][0]
            if (group === 5 && !value(address(first[0], d))) d = columns.find(c => value(address(first[0], c[0])))[0]
            choose(first[0], d)
        }
        viewport.contentY = 0
        reveal(rows.findIndex(s => s[0] === source))
    }
    Component.onCompleted: reveal(rows.findIndex(s => s[0] === source))
    Row {
        spacing: 2
        Repeater {
            model: ['全部','包络','LFO','表情','宏','已用']
            delegate: Pad {
                required property string modelData
                required property int index
                objectName: 'synth.matrix.source.' + index
                label: modelData; height: root.bar; pixels: 12
                accent: root.accent; checked: root.group === index
                hint: index === 5 ? '只看所选目标中有非零深度的来源' : '来源：' + label
                onClicked: root.filter(index, root.column)
            }
        }
    }
    Row {
        anchors.right: parent.right; spacing: 2
        Repeater {
            model: ['全目标','音高','截止','A','B','宽度']
            delegate: Pad {
                required property string modelData
                required property int index
                objectName: 'synth.matrix.destination.' + index
                label: modelData; height: root.bar; pixels: 12
                accent: S.amber; checked: root.column === index - 1
                hint: '目标：' + (root.destinations[index - 1]?.[1] || '全部')
                onClicked: root.filter(root.group, index - 1)
            }
        }
    }
    Item {
        id: table
        y: root.bar + root.gap
        width: parent.width - detail.width - root.gap; height: parent.height - y
        Row {
            Ink {
                width: root.sourceWidth; height: root.rowHeight
                text: '  来源  /  ' + root.rows.length; font.pixelSize: 11; color: S.sub
            }
            Repeater {
                model: root.columns
                delegate: Ink {
                    required property var modelData
                    text: modelData[1] + (width > 90 ? ' · ' + modelData[2] : '')
                    horizontalAlignment: Text.AlignHCenter; font.pixelSize: 12
                    width: root.cellWidth; height: root.rowHeight
                    color: modelData[0] === root.destination ? S.amber : S.sub
                }
            }
        }
        Flickable {
            id: viewport
            y: root.rowHeight; width: parent.width; height: Math.max(1, parent.height - y)
            contentHeight: root.rows.length * root.rowHeight; contentWidth: width
            clip: true; boundsBehavior: Flickable.StopAtBounds
            ScrollBar.vertical: ScrollBar { width: 8 }
            Column {
                Repeater {
                    model: root.rows
                    delegate: Row {
                        id: sourceRow
                        required property var modelData
                        required property int index
                        readonly property string src: modelData[0]
                        Ink {
                            width: root.sourceWidth; height: root.rowHeight; leftPadding: 5
                            text: sourceRow.modelData[1]; font.pixelSize: 12
                            color: root.source === sourceRow.src ? root.accent : S.sub
                        }
                        Repeater {
                            model: root.columns
                            delegate: Rectangle {
                                id: cell
                                required property var modelData
                                readonly property string dest: modelData[0]
                                readonly property string key: root.address(sourceRow.src, dest)
                                readonly property var descriptor: root.specs[key]
                                readonly property bool chosen: root.key === key
                                readonly property real amount: chosen && dial.item ? (dial.item as Knob).value : root.value(key)
                                readonly property color tint: amount < 0 ? S.lilac : root.accent
                                objectName: 'synth.matrix.' + key
                                width: root.cellWidth; height: root.rowHeight
                                enabled: !!descriptor
                                color: chosen ? Qt.alpha(root.accent, 0.12) : area.containsMouse ? S.hover : S.recess
                                border.width: 1; border.color: activeFocus ? S.ink : chosen ? root.accent : S.panel
                                activeFocusOnTab: enabled
                                Accessible.role: Accessible.Button
                                Accessible.name: sourceRow.modelData[1] + ' 到 ' + modelData[1] + ' ' + S.fmt(amount, descriptor?.unit)
                                function activate() { forceActiveFocus(); root.choose(sourceRow.src, dest) }
                                onActiveFocusChanged: if (activeFocus) root.reveal(sourceRow.index)
                                Keys.onReturnPressed: activate()
                                Keys.onEnterPressed: activate()
                                Rectangle {
                                    width: Math.abs(cell.amount) / (cell.descriptor?.max || 1) * (cell.width / 2 - 2)
                                    x: cell.width / 2 - (cell.amount < 0 ? width : 0)
                                    y: 2; height: cell.height - 4; color: Qt.alpha(cell.tint, 0.24)
                                }
                                Ink {
                                    anchors.fill: parent; horizontalAlignment: Text.AlignHCenter
                                    font.pixelSize: 11; numeric: true
                                    text: cell.amount ? (cell.amount > 0 ? '+' : '') + Number(cell.amount.toFixed(3)) : '·'
                                    color: cell.amount ? cell.tint : S.dim
                                }
                                MouseArea {
                                    id: area
                                    anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                    onClicked: cell.activate()
                                    ToolTip.visible: containsMouse; ToolTip.delay: 350
                                    ToolTip.text: cell.Accessible.name + '  ·  ' + sourceRow.modelData[3] + '调制'
                                        + (root.polarityHint(sourceRow.src, dest)
                                           ? '  ·  ' + root.polarityHint(sourceRow.src, dest) : '')
                                        + '  ·  选择以调整深度'
                                }
                            }
                        }
                    }
                }
            }
        }
        Ink {
            visible: !root.rows.length; anchors.centerIn: parent
            text: root.sources.length ? '没有已用连线，选择其他来源添加调制' : '当前设备没有可用的内部调制源'
            color: S.sub; font.pixelSize: 12
        }
    }
    Rectangle {
        id: detail
        anchors.right: parent.right; y: table.y
        visible: !!root.selectedSource
        width: S.clamp(Math.round(root.width * 0.23), 146, 278); height: table.height
        color: '#1c2026'; radius: 4
        Ink {
            width: parent.width; height: 23; horizontalAlignment: Text.AlignHCenter; font.pixelSize: 12
            text: root.origin + '  →  ' + root.target[1]
        }
        Loader {
            id: dial
            active: !!root.selectedSource && !!root.specs[root.key] && root.device?.kind === 'synth'
            anchors.horizontalCenter: parent.horizontalCenter
            width: Math.min(parent.width, 148); height: S.clamp(parent.height - 56, 86, 136)
            y: Math.max(21, (parent.height - height - 26) / 2)
            sourceComponent: Knob {
                device: root.device; studio: root.studio; accent: root.accent; selected: true
                spec: Object.assign({}, root.specs[root.key], {name:'深度 · ' + root.target[2]})
                onInspected: root.inspect(root.key)
            }
        }
        Ink {
            visible: detail.height > 230; y: dial.y + dial.height + 3
            width: parent.width; horizontalAlignment: Text.AlignHCenter; color: S.sub; font.pixelSize: 11
            text: (root.selectedSource?.[3] || '') + '  ·  ' +
                (root.polarityHint(root.source, root.destination) ||
                 (root.destination.includes('_level') ? '单极 0…1' : '双极 −1…1'))
        }
        Pad {
            objectName: 'synth.matrix.clear'
            visible: detail.height >= 139
            anchors.horizontalCenter: parent.horizontalCenter; anchors.bottom: parent.bottom; anchors.bottomMargin: 3
            label: '深度归零'; height: 22; pixels: 12; enabled: root.value(root.key) !== 0
            onClicked: (dial.item as Knob)?.setValue(0)
        }
    }
}
