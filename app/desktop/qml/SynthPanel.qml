pragma ComponentBehavior: Bound
import QtQuick
import "Style.js" as S

Item {
    id: root
    required property var studio
    required property var track
    required property var device
    required property color accent
    property real densityScale: 1
    signal inspect(string key)
    objectName: 'synth.panel'
    readonly property int gap: height < 195 ? 3 : Math.round((height < 236 ? 5 : 8) * densityScale)
    readonly property int bar: height < 195 ? 22 : Math.max(23, Math.round((height < 236 ? 24 : 28) * densityScale))
    readonly property var specs: {
        const map = {}
        for (const p of studio?.deviceCatalog?.synth || []) map[p.key] = p
        return map
    }
    readonly property bool ready: device?.kind === 'synth' && !!specs.level
    readonly property string deviceId: device?.id || ''
    property int page: 0
    property int bankIndex: 0
    property int envelope: 0
    property int lfo: 1
    property string inspectedKey: ''
    property string source: 'env1'
    property string destination: 'filter_cutoff_octaves'
    function resetLocalState() {
        page = 0; bankIndex = 0; envelope = 0; lfo = 1
        inspectedKey = ''; source = 'env1'; destination = 'filter_cutoff_octaves'
    }
    onDeviceIdChanged: resetLocalState()
    Connections {
        target: root.studio
        function onProjectEpochChanged() { root.resetLocalState() }
    }
    function base(key) { return S.parameterBase(device?.parameters,specs[key]) ?? device?.parameters?.[key] ?? 0 }
    function focusKey(key) { inspectedKey = key; inspect(key) }
    function set(key, value) {
        if (!ready || !specs[key]) return
        focusKey(key)
        if (base(key) !== value)
            studio.dispatchOperation('parameter.set', {target:deviceId + '/' + key, value:value, unit:specs[key].unit})
    }
    function matrix(from, to) {
        source = from; destination = to || destination; page = 4
        focusKey('mod_' + source + '_' + destination)
    }
    function dialSpec(key, name) {
        const d = specs[key]
        return d ? Object.assign({}, d, {name:name, unit:d.unit === 'cycles' ? '周期' : d.unit}) : null
    }

    // The desk supplies text scaling. Density changes gaps and dial sizes, not
    // the physical values, gesture sensitivity or the number of parameters.
    component Choice: Pad {
        height: root.bar; pixels: 12; accent: root.accent
    }
    component Toggle: Choice {
        required property string key
        objectName: 'synth.' + key
        enabled: root.ready && !!root.specs[key]
        checked: root.base(key) === 1
        onClicked: root.set(key, checked ? 0 : 1)
    }
    component Options: Row {
        id: options
        required property string key
        required property var names
        spacing: 2
        Repeater {
            model: options.names
            delegate: Choice {
                required property int index
                required property string modelData
                objectName: 'synth.' + options.key + '.' + index
                label: modelData; checked: root.base(options.key) === index
                enabled: root.ready && !!root.specs[options.key]
                onClicked: root.set(options.key, index)
            }
        }
    }
    component Dials: Item {
        id: strip
        required property var controls
        property var wheels: []
        function valueOfKey(key) {
            const dial = wheels.find(d => d?.spec?.key === key)
            return dial?.value ?? root.base(key)
        }
        Row {
            anchors.centerIn: parent
            Repeater {
                model: strip.controls
                onItemAdded: (i, item) => {
                    const current = strip.wheels.slice()
                    current.splice(i, 0, item); strip.wheels = current
                }
                onItemRemoved: (i, item) => strip.wheels = strip.wheels.filter(d => d !== item)
                delegate: Knob {
                    required property var modelData
                    width: Math.min(Math.round(150 * root.densityScale), Math.floor(strip.width / Math.max(1, strip.controls.length)))
                    height: S.clamp(strip.height, 85, 134)
                    studio: root.studio; device: root.device; accent: root.accent
                    spec: root.dialSpec(modelData[0], modelData[1])
                    selected: root.inspectedKey === modelData[0]
                    onInspected: root.focusKey(modelData[0])
                }
            }
        }
    }
    component Section: Item {
        id: section
        required property string mode
        required property var controls
        property var bankInfo: ({})
        readonly property bool stacked: height >= 198 && width < 1200 || height > 260
        readonly property int count: controls.length
        function value(key) { return sectionDials.valueOfKey(key) }
        Item {
            id: image
            width: section.stacked ? section.width : section.width - sectionDials.width - root.gap
            height: section.stacked ? section.height - sectionDials.height - root.gap : section.height
            Loader {
                anchors.fill: parent
                sourceComponent: section.mode === 'filter' ? filterPlot : instrumentPlot
            }
            Component {
                id: instrumentPlot
                SynthPlot {
                    mode: section.mode; accent: root.accent; studio: root.studio
                    knobs: sectionDials.wheels; bank: section.bankInfo
                }
            }
            Component {
                id: filterPlot
                Item {
                    FilterResponse {
                        anchors.fill: parent; anchors.topMargin: 20
                        cutoff: section.value('filter_cutoff_hz')
                        resonance: section.value('filter_resonance')
                        mode: root.base('filter_mode')
                        sampleRate: root.studio?.project?.sample_rate || 0
                    }
                    Ink {
                        height: 20; width: parent.width; color: S.sub; font.pixelSize: 11
                        text: '滤波响应示意  ·  ' + (root.base('filter_enabled') ? '已启用' : '已旁路')
                    }
                }
            }
        }
        Dials {
            id: sectionDials
            controls: section.controls
            anchors.right: parent.right; anchors.bottom: parent.bottom
            width: section.stacked ? section.width : Math.min(section.width - 156,
                section.count * S.clamp(Math.floor(section.width / (section.count + 2.6)), 82, 137))
            height: section.stacked ? S.clamp(Math.floor(section.height * 0.45), 90, 132) : section.height
        }
    }

    Row {
        id: nav
        x: root.gap; y: root.gap; spacing: 3
        Repeater {
            model: [['bank','振荡器'],['env','包络'],['lfo','LFO'],['filter','滤波与 Sub'],['matrix','调制矩阵'],['play','演奏'],['macro','宏']]
            delegate: Choice {
                required property int index
                required property var modelData
                objectName: 'synth.tab.' + modelData[0]
                label: modelData[1]; checked: root.page === index; flat: true
                width: implicitWidth + (root.width >= 820 ? 16 : 0)
                onClicked: root.page = index
                Rectangle {
                    visible: parent.checked
                    anchors.bottom: parent.bottom; width: parent.width; height: 2; color: root.accent
                }
            }
        }
    }
    Ink {
        anchors.right: parent.right; anchors.rightMargin: root.gap
        y: nav.y; height: root.bar; font.pixelSize: 12; color: S.sub
        visible: root.ready && implicitWidth + nav.width + root.gap * 3 < root.width
        // The engine instantiates SynthConfig with 16 polyphonic voices.
        text: ['复音 16','单音','连奏'][root.base('play_mode')] + '   ·   每音 A ' + root.base('unison') + '  /  B ' + root.base('osc2_unison')
    }
    Rectangle { y: nav.y + root.bar + 2; width: root.width; height: 1; color: S.line }
    Loader {
        id: view
        active: root.ready
        x: root.gap; y: nav.y + root.bar + root.gap + 2
        width: parent.width - x * 2; height: Math.max(1, parent.height - y - root.gap)
        sourceComponent: [banks, envelopes, lfos, filters, matrixPage, performance, macros][root.page]
    }
    SynthWavetable {
        id: tables
        device: root.device; studio: root.studio; accent: root.accent
        onInspect: key => root.focusKey(key)
    }

    component Bank: Item {
        id: bank
        required property bool second
        required property bool twin
        readonly property string prefix: second ? 'osc2_' : ''
        readonly property string wave: second ? 'oscillator2_waveform' : 'waveform'
        readonly property string level: second ? 'oscillator2_level' : 'osc1_level'
        readonly property string pan: second ? 'osc2_pan' : 'osc1_pan'
        readonly property int slot: root.base(prefix + 'wavetable_index')
        readonly property string assetId: root.device?.asset_ids?.[slot] || ''
        readonly property bool table: root.base(wave) === 5
        readonly property bool expanded: height >= 454
        property bool phase: false
        readonly property var mainControls: [[level,'电平'],[prefix + 'unison','声部数'],[prefix + 'detune_cents','失谐'],
                                             [prefix + 'stereo_width','立体声宽度'],[pan,'声像']]
        readonly property var extraControls: [[prefix + 'phase_start','起始相位'],[prefix + 'volume_spread','电平散布'],
                                              [prefix + 'drift_cents','漂移量'],[prefix + 'drift_hz','漂移速率']]
        objectName: 'synth.bank.' + (second ? 'B' : 'A')
        Row {
            id: topRow
            spacing: 2
            Repeater {
                model: ['A','B']
                delegate: Choice {
                    required property string modelData
                    required property int index
                    objectName: 'synth.bank.select.' + modelData
                    label: modelData; checked: bank.second === (index === 1)
                    visible: !bank.twin || checked
                    solid: checked; width: 32
                    hint: '振荡器 ' + label
                    onClicked: root.bankIndex = index
                }
            }
            Item { width: root.gap; height: 1 }
            Options { key: bank.wave; names: ['正弦','三角','锯齿','方波','噪声'] }
            Choice {
                objectName: 'synth.' + bank.wave + '.5'
                label: '波表' + (bank.table ? ' ' + S.pad(bank.slot + 1) : '')
                checked: bank.table
                hint: bank.assetId ? '选择波表  ·  ' + bank.assetId : '从已导入的单周期素材选择波表'
                onClicked: { tables.second = bank.second; tables.open() }
            }
        }
        Ink {
            visible: bank.table
            x: topRow.width + root.gap; height: root.bar; width: Math.max(0, parent.width - x)
            text: bank.assetId || '未绑定，请选择波表'
            color: bank.assetId ? S.sub : S.amber; font.pixelSize: 12
        }
        Row {
            id: switches
            y: root.bar + root.gap; spacing: 3
            Choice {
                visible: !bank.expanded; label: '合奏'; checked: !bank.phase
                objectName: bank.objectName + '.unison'
                onClicked: bank.phase = false
            }
            Choice {
                visible: !bank.expanded; label: '相位与漂移'; checked: bank.phase
                objectName: bank.objectName + '.phase'
                onClicked: bank.phase = true
            }
            Item { visible: !bank.expanded; width: root.gap; height: 1 }
            Ink { visible: spread.visible; height: root.bar; text: '分布  '; font.pixelSize: 12; color: S.sub }
            Options {
                id: spread
                visible: bank.expanded || !bank.phase
                key: bank.prefix + 'detune_distribution'; names: ['线性','向心','随机']
            }
            Item { visible: bank.expanded; width: root.gap; height: 1 }
            Toggle {
                visible: bank.expanded || bank.phase
                key: bank.prefix + 'phase_random'; label: '随机相位'; hint: '新音符按固定种子分配起始相位'
            }
            Toggle {
                visible: bank.expanded || bank.phase
                key: bank.prefix + 'phase_retrigger'; label: '重触发'; hint: '单音切换时从设定的起始相位重新发声'
            }
        }
        Section {
            id: bankBody
            y: switches.y + root.bar + root.gap
            width: parent.width; height: parent.height - y - extra.height
            mode: 'bank'
            controls: bank.phase && !bank.expanded ? bank.extraControls : bank.mainControls
            function parameter(key) {
                return bank.expanded ? extra.valueOfKey(key) : value(key)
            }
            bankInfo: ({second:bank.second, wave:root.base(bank.wave), assetId:bank.assetId, phase:parameter(bank.prefix + 'phase_start'),
                    unison:value(bank.prefix + 'unison'), detune:value(bank.prefix + 'detune_cents'),
                    width:value(bank.prefix + 'stereo_width'), pan:value(bank.pan), spread:parameter(bank.prefix + 'volume_spread'),
                    distribution:root.base(bank.prefix + 'detune_distribution')})
        }
        Dials {
            id: extra
            visible: bank.expanded; anchors.bottom: parent.bottom; width: parent.width
            height: bank.expanded ? Math.min(130, parent.height * 0.25) : 0
            controls: bank.expanded ? bank.extraControls : []
        }
    }
    Component {
        id: banks
        Item {
            id: rack
            readonly property bool across: width >= 1160
            readonly property bool twin: across || height >= 520
            Repeater {
                model: rack.twin ? 2 : 1
                delegate: Bank {
                    required property int index
                    twin: rack.twin; second: twin ? index === 1 : root.bankIndex === 1
                    width: rack.across ? Math.floor((rack.width - root.gap * 2) / 2) : rack.width
                    height: twin && !rack.across ? Math.floor((rack.height - root.gap * 2) / 2) : rack.height
                    x: rack.across ? index * (width + root.gap * 2) : 0
                    y: rack.across ? 0 : index * (height + root.gap * 2)
                }
            }
            Rectangle {
                visible: rack.twin; anchors.centerIn: parent; color: S.line
                width: rack.across ? 1 : rack.width; height: rack.across ? rack.height : 1
            }
        }
    }
    Component {
        id: envelopes
        Item {
            Row {
                spacing: 3
                Repeater {
                    model: ['包络 1 · 振幅','包络 2 · 调制','音高包络']
                    delegate: Choice {
                        required property int index
                        required property string modelData
                        label: modelData; checked: index === root.envelope
                        objectName: 'synth.env.' + index
                        onClicked: root.envelope = index
                    }
                }
                Choice {
                    visible: root.envelope < 2
                    objectName: 'synth.env.toMatrix'
                    label: '调制矩阵'; icon: 'right'; flat: true
                    onClicked: root.matrix('env' + (root.envelope + 1))
                }
            }
            Section {
                y: root.bar + root.gap; width: parent.width; height: parent.height - y
                readonly property string prefix: root.envelope === 0 ? '' : 'env2_'
                mode: root.envelope === 2 ? 'pitch' : 'adsr'
                controls: mode === 'pitch' ? [['pitch_env_semitones','起始音高'],['pitch_env_decay_ms','衰减']]
                    : [[prefix + 'attack_ms','A · 起音'],[prefix + 'decay_ms','D · 衰减'],[prefix + 'sustain','S · 保持'],[prefix + 'release_ms','R · 释放']]
            }
        }
    }
    Component {
        id: lfos
        Item {
            Row {
                spacing: 3
                Repeater {
                    model: 2
                    delegate: Choice {
                        required property int index
                        objectName: 'synth.lfo.select.' + (index + 1)
                        label: 'LFO ' + (index + 1); checked: root.lfo === index + 1
                        onClicked: root.lfo = index + 1
                    }
                }
                Ink {
                    height: root.bar; color: S.sub; font.pixelSize: 12
                    text: '    自绘曲线请在设备链添加独立 LFO'
                }
            }
            LfoCurveEditor {
                y: root.bar; width: parent.width; height: parent.height - y
                studio: root.studio; track: root.track; device: root.device; accent: root.accent
                densityScale: root.densityScale; oscillator: root.lfo
                onInspect: key => root.focusKey(key)
                onRoute: source => root.matrix(source)
            }
        }
    }
    Component {
        id: filters
        Item {
            Row {
                spacing: 3
                Toggle { key: 'filter_enabled'; label: checked ? '滤波开' : '滤波关' }
                Options { key: 'filter_mode'; names: ['低通 12','高通','带通','陷波','低通 24'] }
                Toggle { key: 'filter_oversample'; label: '2×'; hint: '滤波器 2 倍过采样' }
                Toggle { key: 'sub_enabled'; label: 'Sub'; hint: '开启独立低音振荡器' }
                Toggle { key: 'sub_bypass_filter'; label: 'Sub 旁路'; hint: '不让低音振荡器经过合成器滤波器' }
            }
            Section {
                y: root.bar + root.gap; width: parent.width; height: parent.height - y
                mode: 'filter'
                controls: [['filter_cutoff_hz','截止频率'],['filter_resonance','共振'],['filter_drive_db','驱动'],
                           ['sub_level','Sub 电平'],['sub_octaves','Sub 降八度']]
            }
        }
    }
    Component {
        id: matrixPage
        SynthMatrix {
            studio: root.studio; track: root.track; device: root.device; accent: root.accent
            densityScale: root.densityScale; source: root.source; destination: root.destination
            onSelect: (from, to) => { root.source = from; root.destination = to }
            onInspect: key => root.focusKey(key)
        }
    }
    Component {
        id: performance
        Item {
            id: play
            readonly property bool stacked: height > 260
            readonly property bool audible: !!root.studio?.capabilities?.audio && !!root.track?.id
            readonly property int octaves: keys.width >= 840 ? 4 : keys.width >= 510 ? 3 : keys.width >= 330 ? 2 : 1
            property int octave: 3
            property int held: -1
            readonly property string trackId: root.track?.id || ''
            function releaseAll() {
                if (held < 0) return
                held = -1
                root.studio?.releaseKeyboardMidiNotes()
            }
            onTrackIdChanged: releaseAll()
            onAudibleChanged: if (!audible) releaseAll()
            onVisibleChanged: if (!visible) releaseAll()
            onEnabledChanged: if (!enabled) releaseAll()
            Component.onDestruction: releaseAll()
            Row {
                spacing: root.gap
                Options { key: 'play_mode'; names: ['16 复音','单音','连奏'] }
                Ink {
                    height: root.bar; color: S.sub; font.pixelSize: 12
                    text: root.base('play_mode') ? '滑音用于单音切换' : '切换为单音或连奏后启用滑音'
                }
            }
            Dials {
                id: playDials
                y: root.bar + root.gap
                height: play.stacked ? Math.min(168, parent.height * 0.45) : parent.height - y
                width: play.stacked ? parent.width : Math.min(462, parent.width * 0.48)
                controls: [['level','总电平'],['glide_ms','滑音时间'],['pitch_bend_range','弯音范围']]
            }
            Item {
                id: keyboard
                x: play.stacked ? 0 : playDials.width + root.gap
                y: playDials.y + (play.stacked ? playDials.height + root.gap : 0)
                width: parent.width - x; height: parent.height - y
                Row {
                    spacing: 3
                    Choice {
                        objectName: 'synth.octave.down'
                        label: '−'; enabled: play.octave > -1; hint: '降低八度'
                        onClicked: --play.octave
                    }
                    Choice {
                        objectName: 'synth.octave.up'
                        label: '+'; enabled: play.octave < 5; hint: '升高八度'
                        onClicked: ++play.octave
                    }
                    Ink {
                        height: root.bar; color: play.audible ? S.sub : S.amber; font.pixelSize: 12
                        text: play.audible ? '   试听  ·  C' + play.octave + ' 起' : '   音频输出未连接'
                    }
                }
                Item {
                    id: keys
                    y: root.bar + root.gap
                    width: parent.width; height: Math.min(154, parent.height - y)
                    enabled: play.audible; opacity: enabled ? 1 : 0.5
                    readonly property real step: width / (play.octaves * 7)
                    Repeater {
                        model: play.octaves * 12
                        delegate: Rectangle {
                            id: key
                            required property int index
                            readonly property int pitch: (play.octave + 1) * 12 + index
                            readonly property bool black: [1,3,6,8,10].includes(index % 12)
                            readonly property real position: Math.floor(index / 12) * 7 + [0,1,1,2,2,3,4,4,5,5,6,6][index % 12]
                            objectName: 'synth.note.' + pitch
                            x: position * keys.step - (black ? width / 2 : 0); z: black ? 1 : 0
                            width: Math.max(2, Math.floor(keys.step * (black ? 0.6 : 1)) - 1)
                            height: black ? keys.height * 0.61 : keys.height
                            radius: 2
                            color: play.held === pitch ? root.accent : mouse.containsMouse ? (black ? S.hover : S.ink) : (black ? S.edge : '#c2c7cd')
                            border.color: activeFocus ? S.amber : S.edge
                            activeFocusOnTab: enabled
                            Accessible.role: Accessible.Button
                            Accessible.name: '试听 MIDI ' + pitch
                            function press(velocity) {
                                if (!play.audible || play.held === pitch) return
                                forceActiveFocus()
                                play.releaseAll()
                                play.held = pitch
                                root.studio.auditionMidiNote(play.trackId, pitch, velocity, true)
                            }
                            function release() {
                                if (play.held !== pitch) return
                                play.held = -1
                                root.studio.auditionMidiNote(play.trackId, pitch, 0, false)
                            }
                            onActiveFocusChanged: if (!activeFocus && play.held === pitch) play.releaseAll()
                            Keys.onPressed: event => {
                                if (event.key === Qt.Key_Return || event.key === Qt.Key_Enter) {
                                    if (!event.isAutoRepeat) press(100)
                                    event.accepted = true
                                }
                            }
                            Keys.onReleased: event => {
                                if (event.key === Qt.Key_Return || event.key === Qt.Key_Enter) {
                                    if (!event.isAutoRepeat) release()
                                    event.accepted = true
                                }
                            }
                            Keys.onEscapePressed: play.releaseAll()
                            Ink {
                                visible: key.index % 12 === 0
                                width: parent.width; anchors.bottom: parent.bottom; height: 21
                                text: 'C' + (key.pitch / 12 - 1); color: S.edge
                                horizontalAlignment: Text.AlignHCenter; font.pixelSize: 11
                            }
                            MouseArea {
                                id: mouse
                                anchors.fill: parent; hoverEnabled: true; preventStealing: true
                                onPressed: event => key.press(Math.round(S.clamp(46 + 81 * event.y / height, 1, 127)))
                                onReleased: key.release()
                                onCanceled: play.releaseAll()
                            }
                        }
                    }
                }
            }
        }
    }
    Component {
        id: macros
        Item {
            id: mac
            readonly property bool split: width < 760 || height >= 340 && width < 920
            readonly property bool paged: split && height < 220
            property bool last: false
            Row {
                spacing: 3
                Choice { visible: mac.paged; label: '宏 1–4'; checked: !mac.last; onClicked: mac.last = false }
                Choice { visible: mac.paged; label: '宏 5–8'; checked: mac.last; onClicked: mac.last = true }
                Choice {
                    objectName: 'synth.macro.toMatrix'
                    label: '分配到调制矩阵'; icon: 'right'
                    onClicked: root.matrix(root.inspectedKey.startsWith('macro') ? root.inspectedKey : mac.paged && mac.last ? 'macro5' : 'macro1')
                }
            }
            Repeater {
                model: mac.split && !mac.paged ? 2 : 1
                delegate: Dials {
                    required property int index
                    width: mac.width
                    height: (mac.height - root.bar - root.gap) / (mac.split && !mac.paged ? 2 : 1)
                    y: root.bar + root.gap + index * height
                    controls: {
                        const a = []
                        const start = 1 + 4 * (mac.paged && mac.last ? 1 : index)
                        for (let i = start; i < start + (mac.split ? 4 : 8); ++i) a.push(['macro' + i, '宏 ' + i])
                        return a
                    }
                }
            }
        }
    }
}
