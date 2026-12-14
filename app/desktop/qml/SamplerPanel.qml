pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import QtQuick.Dialogs
import "Style.js" as S

Item {
    id: root
    required property var studio
    required property var track
    required property var device
    required property color accent
    property real densityScale: 1
    signal inspect(string key)
    objectName: 'sample.panel'
    readonly property bool drums: device?.kind === 'drums'
    readonly property string owner: device?.id || ''
    readonly property var pads: device?.pads || []
    readonly property var assets: (studio.project?.assets || []).filter(a => a.frames > 0 && Number.isSafeInteger(a.frames)
                                         && (!a.media_type || a.media_type.startsWith('audio/') || a.channels > 0))
    readonly property var buses: (studio.project?.tracks || []).filter(t => t.kind === 'bus' && t.id !== track?.id)
    readonly property var pad: S.byId(pads, selectedId) || pads[0] || null
    readonly property string padId: pad?.id || ''
    readonly property var asset: S.byId(assets, pad?.asset_id) || null
    readonly property var neighbors: pads.filter(p => p.id !== padId && p.asset_id === pad?.asset_id)
    readonly property string contextKey: JSON.stringify([studio.branchName, studio.revisionId, owner, padId])
    readonly property int selectedIndex: pads.findIndex(p => p.id === padId)
    readonly property int gap: Math.round(6 * densityScale)
    readonly property bool shortDock: height < 293
    readonly property int bar: shortDock ? 24 : Math.round(29 * densityScale)
    readonly property int row: shortDock ? 27 : Math.max(43, Math.round(50 * densityScale))
    readonly property int nextKey: availableKey(drums ? 36 : 60)
    readonly property int splitKey: pad ? availableKey(pad.key + 1, pad.key - pad.root_key) : -1
    readonly property var parameters: studio.deviceCatalog?.[device?.kind] || []
    property string selectedId: ''
    property string pendingId: ''
    property bool importing: false
    property int page: 0
    property int tab: 0
    property string selectedParameter: ''
    property string problem: ''
    readonly property var kitNames: ({ 'drop-kick': '底鼓', 'layered-snare': '军鼓', 'closed-metal-hat': '闭镲',
        'open-metal-hat': '开镲', 'low-tom': '低嗵鼓', 'multi-hit-clap': '拍手', 'wood-rim': '边击', 'wide-metal-crash': '吊镲' })
    function midi(key) {
        return ['C','C#','D','D#','E','F','F#','G','G#','A','A#','B'][key % 12] + (Math.floor(key / 12) - 1)
    }
    function sourceName(item) {
        if (!item) return '源文件不可用'
        if (item.name) return String(item.name)
        for (const d of studio.project.devices || []) {
            const mapped = d.pads?.find(p => p.asset_id === item.id && p.name)
            if (mapped) return String(mapped.name)
        }
        const clip = studio.project.clips?.find(c => c.asset_id === item.id)
        const host = S.byId(studio.project.tracks, clip?.track_id)
        return host?.name || item.id
    }
    function nameOf(p) {
        if (!p) return ''
        const title = String(p.name || sourceName(S.byId(assets, p.asset_id)))
        return Object.prototype.hasOwnProperty.call(kitNames, title) ? kitNames[title] : title
    }
    function availableKey(from, transpose = 0) {
        const used = pads.map(p => p.key)
        for (let i = 0; i < 128; ++i) {
            const n = (from + i) % 128
            if (!used.includes(n) && n - transpose >= 0 && n - transpose < 128) return n
        }
        return -1
    }
    function warn(text) { problem = text; notice.restart() }
    function syncSelection() {
        if (pendingId && S.byId(pads, pendingId)) {
            selectedId = pendingId
            pendingId = ''
        } else if (!S.byId(pads, selectedId)) selectedId = pads[0]?.id || ''
        page = Math.max(0, Math.floor(selectedIndex / bank.capacity))
    }
    function resetLocalState() {
        selectedId = ''; pendingId = ''; importing = false; page = 0
        selectedParameter = ''; tab = 0; problem = ''
    }
    onOwnerChanged: {
        resetLocalState()
        Qt.callLater(syncSelection)
    }
    onPadsChanged: Qt.callLater(syncSelection)
    onContextKeyChanged: {
        if (rename?.editing) root.forceActiveFocus()
        if (group?.editing) root.forceActiveFocus()
        if (chooser?.visible) chooser.close()
        if (remove?.visible) remove.close()
        problem = ''
    }
    function newPadId() { return studio.newEntityId('pad') }
    function seedKit() { studio.instantiateBuiltInKit('builtin.drop', studio.branchName, studio.revisionId, '', 0) }
    function loadPad(url, key) {
        const uri = url.toString()
        if (!uri.startsWith('file:///')) {
            warn('请从本机选择音频文件')
            return
        }
        let path
        try { path = decodeURIComponent(uri.slice(7)) }
        catch (e) { warn('无法读取文件路径'); return }
        importing = true
        studio.importSamplerPad(path, studio.branchName, studio.revisionId, owner, track.id, device.kind,
                                key, key, 0, 0, 1, '', '载入采样 · MIDI ' + key)
    }
    Connections {
        target: root.studio
        function onProjectEpochChanged() {
            root.resetLocalState()
            root.studio.releaseKeyboardMidiNotes()
            Qt.callLater(root.syncSelection)
        }
        function onServiceResult(method, result) {
            if (method !== 'importSamplerPad' || !root.importing || result.device_id !== root.owner
                    || result.branch !== root.studio.branchName || result.pad_ids?.length !== 1) return
            root.pendingId = result.pad_ids[0]
            root.importing = false
            Qt.callLater(root.syncSelection)
        }
        function onOperationFinished(ok, error) {
            if (!ok) { root.importing = false; root.pendingId = '' }
        }
    }
    function note(trackId, pitch, pressed) {
        studio.auditionMidiNote(trackId, pitch, pressed ? 110 : 0, pressed)
    }
    function send(ops, label) {
        if (!owner || studio.loading) return
        studio.dispatchBatch(ops, label, studio.revisionId, studio.branchName)
    }
    function updateOp(fields, id = padId) {
        return {op: 'pad.update', device_id: owner, pad_id: id, fields: fields}
    }
    function modify(fields, label) {
        if (!pad || !Object.keys(fields).some(k => fields[k] !== pad[k])) return
        send([updateOp(fields)], label)
    }
    // Keep loop/fade dependencies legal in the same edit as each source cut.
    function bounds(a, b, target = pad) {
        const length = b - a
        const lo = S.clamp(target.loop_start_frame, a, b - 1)
        const hi = S.clamp(target.loop_end_frame, lo + 1, b)
        const overlap = target.loop_start_frame < b && target.loop_end_frame > a && target.loop_end_frame > target.loop_start_frame
        return {start_frame: a, end_frame: b, loop_start_frame: overlap ? lo : a, loop_end_frame: overlap ? hi : b,
                fade_in_frames: Math.min(length, target.fade_in_frames), fade_out_frames: Math.min(length, target.fade_out_frames)}
    }
    function trim(key, frame, linked) {
        if (!pad || !linked || (key !== 'start_frame' && key !== 'end_frame')) {
            edit(key, frame)
            return
        }
        const left = key === 'start_frame'
        const matches = neighbors.filter(p => left ? p.end_frame === pad.start_frame : p.start_frame === pad.end_frame)
        if (matches.length !== 1) {
            warn(matches.length ? '同一切点关联多个采样垫，无法联动' : '该边界没有相邻切片')
            return
        }
        const a = left ? matches[0] : pad
        const b = left ? pad : matches[0]
        if (frame <= a.start_frame || frame >= b.end_frame) {
            warn('切点两侧须各保留至少一帧')
            return
        }
        send([updateOp(bounds(a.start_frame, frame, a), a.id), updateOp(bounds(frame, b.end_frame, b), b.id)],
             '共同移动采样切点')
    }
    function edit(key, value) {
        if (!pad || pad[key] === value) return
        if (key === 'key' && pads.some(p => p.key === value)) {
            warn('MIDI ' + value + ' 已有映射，请选择空闲键')
            return
        }
        let fields = {}
        if (key === 'start_frame') fields = bounds(value, pad.end_frame)
        if (key === 'end_frame') fields = bounds(pad.start_frame, value)
        if (key === 'loop' && value) fields = bounds(pad.start_frame, pad.end_frame)
        fields[key] = value
        modify(fields, '编辑采样垫 · ' + nameOf(pad))
    }
    function split(at) {
        if (!pad || !Number.isSafeInteger(at) || at <= pad.start_frame || at >= pad.end_frame || splitKey < 0) return
        const left = bounds(pad.start_frame, at)
        left.fade_out_frames = 0
        const right = Object.assign({}, pad, bounds(at, pad.end_frame), {
            id: newPadId(), name: nameOf(pad) + ' · ' + midi(splitKey),
            key: splitKey, root_key: splitKey - (pad.key - pad.root_key), fade_in_frames: 0
        })
        pendingId = right.id
        send([updateOp(left), {op: 'pad.slice', device_id: owner, asset_id: pad.asset_id, slices: [right]}],
             '切分采样 · ' + nameOf(pad))
    }
    function assign(item, create) {
        if (!item || !owner || (!create && !pad)) return
        if (!create && item.id === pad.asset_id) return
        const ops = []
        if (!device.asset_ids?.includes(item.id)) ops.push({op: 'device.asset.bind', device_id: owner, asset_id: item.id})
        const data = {asset_id: item.id, start_frame: 0, end_frame: item.frames,
                      loop_start_frame: 0, loop_end_frame: item.frames, fade_in_frames: 0, fade_out_frames: 0}
        if (create) {
            if (nextKey < 0) return
            pendingId = newPadId()
            Object.assign(data, {id: pendingId, name: sourceName(item), key: nextKey, root_key: nextKey,
                                 release_ms: 30, pitch_env_decay_ms: 120})
            ops.push({op: 'pad.create', device_id: owner, pad: data})
        } else ops.push(updateOp(data))
        send(ops, (create ? '新增采样垫 · ' : '更换采样 · ') + sourceName(item))
    }
    function move(delta) {
        send([{op: 'pad.move', device_id: owner, pad_id: padId, index: selectedIndex + delta}], '移动采样垫')
    }
    Timer { id: notice; interval: 3800; onTriggered: root.problem = '' }

    Rectangle {
        id: bank
        x: root.gap; y: root.gap
        width: Math.round(S.clamp(root.width * 0.28, 156, 438))
        height: root.height - 2 * y
        color: '#1c2026'; radius: 4
        readonly property int columns: width >= 370 ? 4 : width >= 280 ? 3 : 2
        readonly property int rows: S.clamp(Math.floor(grid.height / 46), 1, 4)
        readonly property int capacity: rows * columns
        readonly property int pages: Math.max(1, Math.ceil(root.pads.length / capacity))
        onCapacityChanged: Qt.callLater(root.syncSelection)
        Ink {
            x: 5; width: Math.max(0, bank.width - actions.width - 7); height: root.bar
            text: (root.drums ? '鼓垫' : '采样') + '  ' + root.pads.length
            font.pixelSize: 12; color: S.sub
        }
        Row {
            id: actions
            anchors.right: parent.right; spacing: 3
            Pad {
                objectName: 'sample.global'; icon: 'rack'; hint: '设备总音量与力度响应'
                height: root.bar; flat: true; enabled: root.parameters.length > 0
                visible: !grid.hasDials
                onClicked: globals.open()
            }
            Pad {
                objectName: 'sample.add'; icon: 'plus'; height: root.bar
                label: bank.width >= 200 ? '新增' : ''; pixels: 12
                hint: root.nextKey < 0 ? '128 个 MIDI 键已分配' : '新增采样垫 · MIDI ' + root.nextKey
                enabled: root.nextKey >= 0 && !root.studio.loading && !root.importing
                onClicked: chooser.show('new')
            }
        }
        Item {
            id: grid
            x: 3; width: bank.width - 6
            y: root.bar + 4; height: bank.height - y - root.bar - 4
            readonly property int gap: Math.round(5 * root.densityScale)
            readonly property int shownRows: Math.max(1, Math.min(bank.rows, Math.ceil(root.pads.length / bank.columns)))
            readonly property real cellWidth: (width + gap) / bank.columns
            readonly property real cellHeight: Math.min(136, (height + gap) / shownRows)
            readonly property bool hasDials: root.pads.length > 0 && width >= 196
                   && height - cellHeight * shownRows >= 164 && root.parameters.length > 0
            GroupControls {
                visible: grid.hasDials && !globals.visible
                width: Math.min(grid.width, 292); height: 144
                anchors.horizontalCenter: parent.horizontalCenter
                y: (grid.height + grid.cellHeight * grid.shownRows - height) / 2
            }
            Repeater {
                model: Math.min(bank.capacity, Math.max(0, root.pads.length - root.page * bank.capacity))
                delegate: Rectangle {
                    id: tile
                    required property int index
                    readonly property var dataPad: root.pads[root.page * bank.capacity + index]
                    readonly property bool selected: dataPad?.id === root.padId
                    readonly property string triggerId: dataPad?.id || ''
                    readonly property string note: dataPad ? root.midi(dataPad.key) + '  ' + dataPad.key : ''
                    property int held: -1
                    property string channel: ''
                    x: index % bank.columns * grid.cellWidth
                    y: Math.floor(index / bank.columns) * grid.cellHeight
                    width: grid.cellWidth - grid.gap; height: grid.cellHeight - grid.gap
                    objectName: 'sample.pad:' + triggerId
                    radius: 4
                    color: held >= 0 ? root.accent : selected ? Qt.alpha(root.accent, 0.22) : tap.containsMouse ? S.hover : S.light
                    border.width: selected || activeFocus ? 1 : 0
                    border.color: activeFocus ? S.ink : root.accent
                    activeFocusOnTab: true
                    Accessible.role: Accessible.Button
                    Accessible.name: root.nameOf(dataPad) + ' MIDI ' + note
                    Accessible.onPressAction: { play(); release() }
                    function play() {
                        if (!dataPad || held >= 0 || !root.track?.id) return
                        forceActiveFocus()
                        root.selectedId = dataPad.id
                        channel = root.track.id
                        held = dataPad.key
                        root.note(channel, held, true)
                        if (!root.studio.capabilities?.audio) root.warn('音频输出未连接，仍可编辑采样')
                    }
                    function release(lost = false) {
                        if (held < 0) return
                        if (root.studio) root.note(channel, held, false)
                        if (lost && root.studio) root.studio.releaseKeyboardMidiNotes()
                        held = -1
                    }
                    onTriggerIdChanged: release(true)
                    onVisibleChanged: if (!visible) release(true)
                    onActiveFocusChanged: if (!activeFocus) release(true)
                    Component.onDestruction: release(true)
                    Keys.onPressed: event => {
                        if (event.key !== Qt.Key_Return && event.key !== Qt.Key_Enter) return
                        if (!event.isAutoRepeat) play()
                        event.accepted = true
                    }
                    Keys.onReleased: event => {
                        if (event.key !== Qt.Key_Return && event.key !== Qt.Key_Enter) return
                        if (!event.isAutoRepeat) release()
                        event.accepted = true
                    }
                    Ink {
                        x: 6; width: tile.width - 12; y: tile.height > 60 ? 5 : 1; height: 17
                        text: tile.note; numeric: true; font.pixelSize: 11
                        color: tile.held >= 0 ? S.edge : tile.selected ? root.accent : S.sub
                    }
                    Ink {
                        x: 6; width: tile.width - 12; y: Math.max(17, (tile.height - 20) / 2)
                        text: root.nameOf(tile.dataPad); height: 20; font.pixelSize: 12; font.weight: Font.DemiBold
                        color: tile.held >= 0 ? S.edge : S.ink
                    }
                    Ink {
                        visible: tile.height >= 68; x: 6; width: tile.width - 12; y: tile.height - 23; height: 18
                        text: tile.dataPad?.output_track_id ? '→ ' + (S.byId(root.buses, tile.dataPad.output_track_id)?.name || '')
                            : tile.dataPad?.choke_group ? '互斥 ' + tile.dataPad.choke_group : tile.dataPad?.loop ? '循环' : root.drums ? '单次' : '门控'
                        font.pixelSize: 11; color: tile.held >= 0 ? S.edge : S.sub
                    }
                    MouseArea {
                        id: tap
                        anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                        onPressed: tile.play()
                        onReleased: tile.release()
                        onCanceled: tile.release()
                        ToolTip.visible: containsMouse && !pressed
                        ToolTip.delay: 500
                        ToolTip.text: root.drums
                            ? root.nameOf(tile.dataPad) + '   ·   ' + tile.note + (tile.dataPad?.loop
                                ? '   ·   循环鼓垫：松键进入释放段'
                                : '   ·   按住试听；单次播放至末端，忽略松键')
                            : root.nameOf(tile.dataPad) + '   ·   触发键 ' + root.midi(tile.dataPad?.key || 0)
                                + '   ·   根音 ' + root.midi(tile.dataPad?.root_key || 0)
                                + '   ·   按住发声，松键进入释放段；按根音差值半音移调'
                    }
                }
            }
            Ink {
                visible: !root.pads.length
                anchors.centerIn: parent; width: parent.width - 10; horizontalAlignment: Text.AlignHCenter
                text: '尚未映射采样'; color: S.dim
            }
        }
        Row {
            anchors { bottom: parent.bottom; horizontalCenter: parent.horizontalCenter }
            spacing: 3; height: root.bar
            Pad {
                objectName: 'sample.prev'; icon: 'left'; flat: true; hint: '上一页'; height: root.bar
                enabled: root.page > 0; onClicked: --root.page
            }
            Ink { text: (root.page + 1) + ' / ' + bank.pages; height: root.bar; numeric: true; color: S.sub; font.pixelSize: 12 }
            Pad {
                objectName: 'sample.next'; icon: 'right'; flat: true; hint: '下一页'; height: root.bar
                enabled: root.page + 1 < bank.pages; onClicked: ++root.page
            }
        }
    }
    Item {
        id: editor
        x: bank.x + bank.width + root.gap * 2
        width: root.width - x - root.gap; y: root.gap; height: bank.height
        visible: !!root.pad
        Row {
            id: header
            width: parent.width; height: root.bar; spacing: 4
            Ink {
                id: pitch
                text: root.pad ? root.midi(root.pad.key) : ''; width: 38; height: root.bar
                font.pixelSize: 13; numeric: true; color: root.accent
            }
            Entry {
                id: rename
                objectName: 'sample.name'; height: root.bar
                width: header.width - pitch.width - source.width - loopSwitch.width - trash.width - 4 * header.spacing
                value: root.nameOf(root.pad); singleClick: true
                hint: value + '   ·   单击改名，回车提交'; base: S.light
                onCommit: text => root.edit('name', text)
            }
            Pad {
                id: source
                objectName: 'sample.source'; icon: 'folder'; height: root.bar; pixels: 12
                label: '换源'
                hint: (root.asset?.id || '未找到源文件') + '   ·   选择工程采样，重置裁剪、循环区间和淡入淡出'
                onClicked: chooser.show('source')
            }
            Pad {
                id: loopSwitch
                objectName: 'sample.loop'; height: root.bar; icon: 'loop'; pixels: 12
                checked: !!root.pad?.loop; label: checked ? '循环' : root.drums ? '单次' : '门控'; accent: S.mint
                hint: root.drums
                    ? '鼓垫单次播放至采样末端，忽略松键；循环时松键进入释放段'
                    : checked ? '采样循环播放；松键进入释放段，根音映射继续按半音移调'
                    : '门控采样：按住发声，松键进入释放段；触发键相对根音按半音移调'
                onClicked: root.edit('loop', !checked)
            }
            Pad {
                id: trash
                objectName: 'sample.remove'; height: root.bar; flat: true; icon: 'delete'
                hint: '移除当前采样垫'; onClicked: remove.open()
            }
        }
        SampleWave {
            id: wave
            y: header.height + root.gap; width: parent.width; height: tabs.y - y - 4
            pad: root.pad; asset: root.asset; accent: root.accent; contextKey: root.contextKey
            freeKey: root.splitKey
            neighbors: root.neighbors
            studio: root.studio
            onTrimmed: (field, frame, linked) => root.trim(field, frame, linked)
            onSliced: frame => root.split(frame)
            onInvalid: message => root.warn(message)
        }
        Row {
            id: tabs
            y: controls.y - height - 4; height: root.bar; spacing: 3
            Repeater {
                model: ['切片', '包络', '映射与输出']
                delegate: Pad {
                    required property string modelData
                    required property int index
                    objectName: 'sample.tab.' + index
                    label: modelData; height: root.bar; pixels: 12; flat: true
                    checked: root.tab === index; onClicked: root.tab = index
                }
            }
        }
        Ink {
            anchors { right: parent.right; left: tabs.right; leftMargin: 6 }
            height: root.bar; y: tabs.y; horizontalAlignment: Text.AlignRight
            font.pixelSize: 12; color: S.sub
            elide: Text.ElideLeft
            text: root.tab === 0 ? (width > 340 && root.asset ? root.asset.id + '   ·   ' : '')
                    + (root.asset?.sample_rate || '—') + ' Hz   ·   源帧 [起, 止)'
                : root.tab === 1 ? root.pad?.loop ? '松键进入释放段'
                    : root.drums ? '鼓垫单次播放至末端，忽略松键' : '单次门控：松键进入释放段'
                : '同组异键互斥 · 点 × 关闭'
        }
        Item {
            id: controls
            anchors.bottom: parent.bottom; width: parent.width
            height: root.row * 2 + 4
            readonly property real length: (root.pad?.end_frame || 0) - (root.pad?.start_frame || 0)
            readonly property var frameSpecs: [
                ['start_frame','起点',0,(root.pad?.end_frame || 1) - 1],
                ['end_frame','终点',(root.pad?.start_frame || 0) + 1,root.asset?.frames || 0],
                ['fade_in_frames','淡入',0,length],
                ['loop_start_frame','循环起',root.pad?.start_frame || 0,(root.pad?.loop_end_frame || 1) - 1],
                ['loop_end_frame','循环止',(root.pad?.loop_start_frame || 0) + 1,root.pad?.end_frame || 0],
                ['fade_out_frames','淡出',0,length]
            ]
            readonly property var envelopeSpecs: [
                ['attack_ms','起音',0,60000,'ms',2], ['decay_ms','衰减',0,60000,'ms',2],
                ['sustain','保持',0,1,'%',2,100], ['release_ms','释放',0,60000,'ms',2],
                ['pitch_env_semitones','音高',-48,48,'st',2], ['pitch_env_decay_ms','回落',0,60000,'ms',2],
                ['tuning_cents','调音',-2400,2400,'ct',2], ['gain','增益',0,8,'×',3]
            ]
            Grid {
                visible: root.tab !== 2
                columns: root.tab === 1 ? 4 : 3; spacing: 4
                Repeater {
                    model: root.tab === 1 ? controls.envelopeSpecs : controls.frameSpecs
                    delegate: SampleField {
                        required property var modelData
                        width: (controls.width + 4) / (root.tab === 1 ? 4 : 3) - 4; height: root.row
                        contextKey: root.contextKey; fieldKey: modelData[0]; caption: modelData[1]
                        value: root.pad?.[fieldKey] ?? 0; minimum: modelData[2]; maximum: modelData[3]
                        unit: modelData[4] || ''; decimals: modelData[5] || 0; factor: modelData[6] || 1
                        accent: fieldKey.startsWith('loop_') ? S.mint : S.amber
                        step: fieldKey === 'gain' ? 0.01 : decimals ? 0.1 : 1
                        help: root.tab === 0 ? caption + '（源帧）' : caption + ' ' + unit
                        enabled: (!fieldKey.startsWith('loop_') || !!root.pad?.loop) && !!root.asset
                        onEdited: v => root.edit(fieldKey, v)
                        onInvalid: message => root.warn(message)
                    }
                }
            }
            Item {
                anchors.fill: parent; visible: root.tab === 2
                Row {
                    spacing: 4
                    Repeater {
                        model: ['key','root_key']
                        delegate: SampleField {
                            required property string modelData
                            width: (controls.width + 4) / 3 - 4; height: root.row
                            contextKey: root.contextKey; fieldKey: modelData
                            caption: fieldKey === 'key' ? '触发键' : '根音'; unit: 'MIDI'
                            value: root.pad?.[fieldKey] ?? 0; minimum: 0; maximum: 127
                            help: root.drums
                                ? (fieldKey === 'key' ? '鼓垫 MIDI 触发键：' : '鼓垫根音（音高固定）：') + root.midi(value)
                                : fieldKey === 'key'
                                    ? '键盘触发键：' + root.midi(value) + '；与根音的半音差用于移调'
                                    : '根音：' + root.midi(value) + '；采样原始音高的键位中心'
                            onEdited: v => root.edit(fieldKey, v)
                            onInvalid: message => root.warn(message)
                        }
                    }
                    Item {
                        height: root.row; width: (controls.width + 4) / 3 - 4
                        Ink { height: parent.height; width: 34; text: '互斥'; color: S.sub; font.pixelSize: 12 }
                        Entry {
                            id: group
                            objectName: 'sample.choke_group'; x: 34; width: parent.width - 64; height: parent.height
                            value: root.pad?.choke_group || ''; display: value || '关'; singleClick: true
                            hint: '输入组名，使组内不同键相互截断'; pixels: 12; base: S.recess
                            onCommit: text => root.edit('choke_group', text)
                        }
                        Pad {
                            objectName: 'sample.clearGroup'; anchors.right: parent.right
                            icon: 'close'; width: 28; flat: true; hint: '关闭互斥'; height: parent.height
                            enabled: !!root.pad?.choke_group; onClicked: root.edit('choke_group', '')
                        }
                    }
                }
                Row {
                    y: root.row + 4; spacing: 4
                    Ink { width: 34; height: root.row; text: '输出'; color: S.sub; font.pixelSize: 12 }
                    Rectangle {
                        width: controls.width - 150; height: root.row; color: S.recess; radius: 3
                        Pad {
                            objectName: 'sample.output_track_id'; anchors.fill: parent; flat: true
                            hint: '选择独立输出总线，不再送入设备链'; onClicked: chooser.show('bus')
                        }
                        Ink {
                            x: 8; width: parent.width - 43; height: parent.height
                            text: root.pad?.output_track_id ? S.byId(root.buses, root.pad.output_track_id)?.name || root.pad.output_track_id : '本设备链'
                        }
                        Glyph { anchors { right: parent.right; rightMargin: 8; verticalCenter: parent.verticalCenter } icon: 'down' }
                    }
                    Pad { objectName: 'sample.earlier'; icon: 'left'; width: 50; height: root.row; hint: '采样垫前移'; enabled: root.selectedIndex > 0; onClicked: root.move(-1) }
                    Pad { objectName: 'sample.later'; icon: 'right'; width: 50; height: root.row; hint: '采样垫后移'; enabled: root.selectedIndex + 1 < root.pads.length; onClicked: root.move(1) }
                }
            }
        }
    }
    FileDialog {
        id: file
        objectName: 'sample.fileDialog'
        property string contextAtOpen
        property int key
        title: '载入采样至 MIDI ' + key
        fileMode: FileDialog.OpenFile
        nameFilters: ['音频文件 (*.wav *.wave *.aif *.aiff *.flac *.ogg *.oga *.mp3 *.caf *.au *.snd)', '所有文件 (*)']
        function pick() {
            if (!root.owner || root.nextKey < 0) return
            contextAtOpen = root.contextKey
            key = root.nextKey
            open()
        }
        onAccepted: {
            if (contextAtOpen !== root.contextKey || key !== root.nextKey) {
                root.warn('目标或版本已变化，请重新选择文件')
                return
            }
            root.loadPad(selectedFile, key)
        }
    }
    Column {
        visible: !root.pad && !!root.owner
        anchors.centerIn: editor
        spacing: Math.round(11 * root.densityScale)
        Ink {
            anchors.horizontalCenter: parent.horizontalCenter
            text: root.drums ? '添加第一个鼓垫' : '选取采样，映射到键盘'
            font.pixelSize: 17; font.weight: Font.DemiBold
        }
        Ink {
            anchors.horizontalCenter: parent.horizontalCenter
            color: S.sub; text: '首个触发键  ' + root.midi(root.nextKey) + '  ·  MIDI ' + root.nextKey
        }
        Row {
            anchors.horizontalCenter: parent.horizontalCenter
            spacing: 5
            Pad {
                objectName: 'sample.load'
                icon: 'folder'; label: '载入文件'; checked: true
                enabled: !root.studio.loading && !root.importing
                onClicked: file.pick()
            }
            Pad {
                objectName: 'sample.fromProject'
                label: '工程素材'; enabled: root.assets.length > 0 && !root.studio.loading
                onClicked: chooser.show('new')
            }
            Pad {
                objectName: 'sample.kit'
                label: '新建鼓组轨'; icon: 'grid'; enabled: !root.studio.loading
                hint: '在新轨道生成内置 Drop 鼓组，保留当前设备'
                onClicked: root.seedKit()
            }
        }
    }
    Rectangle {
        visible: !!root.problem
        anchors { horizontalCenter: editor.horizontalCenter; top: editor.top; topMargin: root.bar + root.gap }
        height: 30; width: Math.min(editor.width, problemText.implicitWidth + 24)
        radius: 4; color: S.edge; border.color: S.red
        Ink {
            id: problemText
            anchors.centerIn: parent; width: parent.width - 18
            text: root.problem; color: S.red; font.pixelSize: 12
        }
    }
    component PanelPopup: DockPopup {
        parent: Overlay.overlay
        modal: true; focus: true; padding: 12
        x: parent ? Math.round((parent.width - width * scale) / 2) : 0
        y: parent ? Math.round((parent.height - height * scale) / 2) : 0
        margins: 10
        background: Rectangle { color: S.panel; border.color: S.line; radius: 5 }
    }
    PanelPopup {
        id: chooser
        objectName: 'sample.chooser'
        width: 434
        height: 114 + Math.min(246, Math.max(48, options.length * 46))
        property string mode: ''
        readonly property bool routing: mode === 'bus'
        readonly property bool adding: mode === 'new'
        readonly property var options: routing ? [{id: '', name: '本设备链'}].concat(root.buses) : root.assets
        function show(purpose) {
            mode = purpose
            open()
            choices.currentIndex = Math.max(0, options.findIndex(a => a.id === (routing ? root.pad?.output_track_id : root.pad?.asset_id)))
            choices.positionViewAtIndex(choices.currentIndex, ListView.Contain)
            if (options.length) choices.forceActiveFocus()
            else load.forceActiveFocus()
        }
        function choose(index) {
            const item = options[index]
            if (!item) return
            close()
            if (routing) root.edit('output_track_id', item.id)
            else root.assign(item, adding)
        }
        contentItem: Item {
            Ink {
                width: parent.width - 40; height: 28
                text: chooser.routing ? '独立输出' : chooser.adding ? '新增采样垫  ·  MIDI ' + root.nextKey : '替换当前采样'
                font.weight: Font.DemiBold
            }
            Pad { anchors.right: parent.right; icon: 'close'; flat: true; hint: '关闭'; onClicked: chooser.close() }
            Ink {
                y: 30; height: 23; width: parent.width
                text: chooser.routing ? (root.buses.length ? '独立输出不再送至本设备链。' : '先在混音台新建总线，即可分配独立输出。')
                    : chooser.adding ? '选择工程中的源音频，或从本地载入。' : '重新选择源音频将重置裁剪、循环区间和淡入淡出。'
                color: S.sub; font.pixelSize: 12
            }
            ListView {
                id: choices
                objectName: 'sample.options'
                y: 56; width: parent.width; height: parent.height - y - (load.visible ? 32 : 0)
                model: chooser.options; clip: true
                keyNavigationEnabled: true
                Keys.onReturnPressed: chooser.choose(currentIndex)
                Keys.onEnterPressed: chooser.choose(currentIndex)
                ScrollBar.vertical: ScrollBar { width: 6 }
                delegate: Rectangle {
                    id: option
                    required property int index
                    required property var modelData
                    objectName: 'sample.option:' + modelData.id
                    width: choices.width - 8; height: 45; radius: 3
                    color: pick.containsMouse ? S.hover : ListView.isCurrentItem ? Qt.alpha(root.accent, 0.15) : S.recess
                    Ink {
                        x: 8; width: parent.width - 16; height: 23
                        text: chooser.routing ? option.modelData.name : root.sourceName(option.modelData)
                    }
                    Ink {
                        x: 8; y: 23; height: 20; width: parent.width - 16
                        color: S.sub; font.pixelSize: 11; elide: Text.ElideMiddle
                        text: chooser.routing ? option.modelData.id || '跟随轨道输出'
                            : option.modelData.frames + ' 帧   ·   ' + option.modelData.sample_rate + ' Hz   ·   ' + option.modelData.id
                    }
                    MouseArea {
                        id: pick
                        anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                        onClicked: chooser.choose(option.index)
                    }
                }
                Ink { anchors.centerIn: parent; visible: choices.count === 0; text: '工程中暂无音频素材'; color: S.sub }
            }
            Pad {
                id: load
                objectName: 'sample.chooseFile'
                visible: chooser.adding
                anchors { bottom: parent.bottom; right: parent.right }
                label: '载入文件'; icon: 'folder'; checked: true
                onClicked: { chooser.close(); file.pick() }
            }
        }
    }
    PanelPopup {
        id: remove
        width: 346; height: 119
        contentItem: Item {
            Ink { width: parent.width; height: 25; text: '移除采样垫「' + root.nameOf(root.pad) + '」？' }
            Ink { y: 25; width: parent.width; height: 23; color: S.sub; text: '保留音符和源文件。此操作可以撤销。' }
            Row {
                anchors { right: parent.right; bottom: parent.bottom }
                spacing: 6
                Pad { label: '取消'; onClicked: remove.close() }
                Pad {
                    objectName: 'sample.confirmRemove'; label: '移除'; checked: true; accent: S.red
                    onClicked: {
                        remove.close()
                        root.send([{op: 'pad.remove', device_id: root.owner, pad_id: root.padId}], '移除采样垫')
                    }
                }
            }
        }
    }
    component GroupControls: Row {
        id: pair
        Repeater {
            model: pair.visible && root.device ? root.parameters : []
            delegate: Knob {
                required property var modelData
                width: pair.width / 2; height: pair.height
                device: root.device; studio: root.studio; accent: root.accent
                spec: Object.assign({}, modelData, {name: modelData.key === 'level' ? '总音量' : '力度响应'})
                selected: root.selectedParameter === modelData.key
                onInspected: { root.selectedParameter = modelData.key; root.inspect(modelData.key) }
            }
        }
    }
    PanelPopup {
        id: globals
        width: 310; height: 200
        contentItem: Item {
            Ink { text: '全部采样垫'; height: 28; color: S.sub }
            Pad { anchors.right: parent.right; icon: 'close'; flat: true; hint: '关闭'; onClicked: globals.close() }
            GroupControls { visible: globals.visible; y: 32; width: parent.width; height: 134 }
        }
    }
}
