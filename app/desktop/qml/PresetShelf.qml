pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import QtCore as Core
import "Style.js" as S

DockPopup {
    id: root
    required property var studio
    required property var device
    required property color accent
    property real densityScale: 1
    objectName: 'preset.shelf'
    parent: Overlay.overlay
    width: Math.min(712, parent ? parent.width / scale - 24 : 712)
    height: Math.min(524, parent ? parent.height / scale - 24 : 524)
    x: parent ? Math.floor((parent.width - width * scale) / 2) : 0
    y: parent ? Math.floor((parent.height - height * scale) / 2) : 0
    padding: 16; focus: true; modal: true
    closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside
    background: Rectangle { color: S.panel; radius: 6; border.color: '#515963' }
    Core.Settings { id: settings; category: 'SoundPresets' }

    readonly property string kind: device?.kind || ''
    readonly property string owner: device?.id || ''
    readonly property string storageKey: 'v1_' + kind
    readonly property var specs: (studio?.deviceCatalog?.[kind] || []).filter(p => !p.read_only && !p.readOnly)
    readonly property bool synth: kind === 'synth'
    readonly property bool stale: branch !== studio?.branchName || head !== studio?.revisionId
    readonly property bool ready: !stale && !studio?.loading && !!owner && !!specs.length
    readonly property int rowHeight: Math.round(36 * densityScale)
    readonly property var factory: synth && visible ? demoPatches() : []
    readonly property var rows: factory.concat(personal)
    readonly property var selection: rows[index]
    readonly property var plan: visible && selection ? resolve(selection) : null
    readonly property var changes: plan?.preview?.filter(p => p.before !== p.after) || []
    readonly property bool userPatch: !!selection && index >= factory.length
    property string head
    property string branch
    property string snapshot
    property var personal: []
    property int index: 0
    property bool all: false
    property string confirm: ''
    property string message: ''
    property bool damaged: false
    onOwnerChanged: if (visible) close()
    onKindChanged: if (visible) close()
    onAboutToShow: {
        confirm = ''; message = ''; nameField.text = ''; index = 0; all = false
        head = studio.revisionId; branch = studio.branchName
        readShelf()
        if (synth && studio.project?.assets?.length) studio.refreshAssetStatuses()
    }
    onOpened: browser.positionViewAtBeginning()
    onClosed: { personal = []; snapshot = ''; confirm = '' }

    // src/demo/demo.cpp: make_synth and the four P0 instrument devices.
    // Resolve sparse B controls from this patch's A values, never the destination.
    // No track fader, effects, notes, modulation edges, automation or seed here.
    function demoPatches() {
        function patch(name, wave, level, unison, detune, width, attack, decay, sustain, release, second) {
            const values = {waveform:wave, oscillator2_waveform:wave, level:level, unison:unison,
                detune_cents:detune, stereo_width:width, attack_ms:attack, decay_ms:decay,
                sustain:sustain, release_ms:release, sub_level:0, sub_octaves:1, oscillator2_level:second,
                pitch_env_semitones:0, pitch_env_decay_ms:120}
            return {name:name, algorithm:1, parameters:parameters(values), tables:[]}
        }
        return [patch('Sub · 居中正弦', 0, 0.68, 1, 0, 0, 18, 90, 0.88, 180, 0),
                patch('Mid Saw · 长音和弦', 2, 0.42, 4, 10, 0.32, 32, 150, 0.70, 360, 0.20),
                patch('Upper Saw · 宽锯齿', 2, 1, 8, 23, 0.86, 28, 125, 0.56, 280, 0.22),
                patch('Pluck · 短拨音', 1, 0.30, 1, 0, 0, 2, 85, 0, 75, 0)]
    }
    function parameters(values) {
        const result = {}
        for (const p of specs) result[p.key] = {value:S.parameterBase(values,p), unit:p.unit}
        return result
    }
    function hashOf(asset) {
        const sha = asset?.content_hash
        return typeof sha === 'string' && /^[a-f0-9]{64}$/i.test(sha) ? sha.toLowerCase() : ''
    }
    function verified(asset) {
        if (!asset || !hashOf(asset) || !Number.isInteger(asset.frames) || asset.frames < 8 || asset.frames > 262144) return false
        const status = studio.assetStatuses?.find(s => s.asset_id === asset.id)
        return status?.status === 'available' && status.sha256?.toLowerCase() === hashOf(asset)
    }
    function resolve(patch) {
        if (!device || !patch || patch.algorithm !== device.algorithm_version) return {error:'设备算法版本不同，无法套用。'}
        const source = patch.parameters
        if (!source || typeof source !== 'object' || Object.keys(source).length !== specs.length)
            return {error:'参数目录不匹配。请重新保存这个预设。'}
        // Explicitly reconstruct only known typed fields. Never dispatch a saved
        // object, accept a path/operation from settings, or infer a missing unit.
        const values = {}
        for (const spec of specs) {
            const entry = source[spec.key]
            if (!Number.isFinite(entry?.value) || entry.unit !== spec.unit || entry.value < spec.min || entry.value > spec.max
                    || (spec.value_type !== 'continuous' && !Number.isInteger(entry.value)))
                return {error:'单位或数值不兼容：' + spec.key}
            values[spec.key] = {value:entry.value, unit:spec.unit}
        }
        const result = {parameters:values}
        const hashes = patch.tables
        if (!Array.isArray(hashes) || hashes.length > (synth ? 16 : 0)) return {error:'波表槽记录无效。'}
        if (synth) {
            const bound = device.asset_ids || []
            const ids = bound.slice()
            const mapped = []
            for (const hash of hashes) {
                if (typeof hash !== 'string' || !/^[a-f0-9]{64}$/.test(hash)) return {error:'波表没有有效的 SHA-256。'}
                const matches = (studio.project.assets || []).filter(a => hashOf(a) === hash)
                if (!matches.length) return {error:'工程缺少波表 ' + hash.slice(0, 12) + '…，请先导入同一素材。'}
                const match = matches.find(a => ids.includes(a.id) && verified(a)) || matches.find(verified)
                if (!match) return {error:'波表 ' + hash.slice(0, 12) + '… 缺失、校验未完成或哈希不符。'}
                if (!ids.includes(match.id)) ids.push(match.id)
                if (ids.length > 16) return {error:'设备没有足够的空波表槽。'}
                mapped.push(ids.indexOf(match.id))
            }
            // Append new bindings only. Existing automation can refer to any
            // slot; reordering the whole table would silently change its sound.
            for (const [wave, key] of [['waveform','wavetable_index'],['oscillator2_waveform','osc2_wavetable_index']]) {
                if (!values[key] || !values[wave]) return {error:'合成器目录缺少波表参数。'}
                const slot = mapped[values[key].value]
                if (slot !== undefined) values[key].value = slot
                else if (values[wave].value === 5) return {error:'预设使用了未绑定的波表，不能安全还原。'}
            }
            if (ids.length > bound.length) result.asset_ids = ids.slice(bound.length)
        }
        const preview = specs.map(p => ({key:p.key, label:p.name, unit:p.unit,
            before:S.parameterBase(device.parameters,p), after:values[p.key].value}))
        return {preset:result, preview:preview}
    }
    function displayName(entry) {
        const names = {level:'总电平', waveform:'A 波形', oscillator2_waveform:'B 波形', oscillator2_level:'B 电平',
            unison:'A 声部数', detune_cents:'A 失谐', stereo_width:'A 立体声宽度', attack_ms:'起音', decay_ms:'衰减',
            sustain:'保持', release_ms:'释放', sub_level:'Sub 电平', sub_octaves:'Sub 降八度',
            pitch_env_semitones:'起始音高', pitch_env_decay_ms:'音高衰减', wavetable_index:'A 波表槽', osc2_wavetable_index:'B 波表槽'}
        return (synth && names[entry.key]) || entry.label || entry.key
    }
    function displayValue(entry, v) {
        if (synth && ['waveform', 'oscillator2_waveform'].includes(entry.key))
            return ['正弦','三角','锯齿','方波','噪声','波表'][v]
        if (synth && entry.key.endsWith('wavetable_index')) return String(v + 1)
        if (entry.unit === 'bool') return v ? '开' : '关'
        if (['quarter-note beats','beats'].includes(entry.unit)) return String(Number(v.toFixed(5))) + ' 拍'
        return S.fmt(v, entry.unit)
    }
    function validName(name) {
        return typeof name === 'string' && !!name.trim() && name.length <= 60 && !/[\x00-\x1f\x7f]/.test(name)
    }
    function readShelf() {
        personal = []; damaged = false
        if (!/^[a-z][a-z0-9_]{0,63}$/.test(kind) || !specs.length) { damaged = true; return }
        settings.sync()
        const raw = settings.value(storageKey, '')
        if (raw === '') { snapshot = ''; return }
        try {
            if (typeof raw !== 'string' || raw.length > 2 * 1024 * 1024) throw new Error()
            const data = JSON.parse(raw)
            if (data.kind !== kind || data.version !== 1 || !Array.isArray(data.items) || data.items.length > 64
                    || data.items.some(p => !validName(p?.name))) throw new Error()
            snapshot = raw
            personal = data.items
        } catch (e) {
            damaged = true
            message = '无法读取本机预设。为保护原数据，已停用写入。'
        }
    }
    function persist(items) {
        if (damaged) return false
        settings.sync()
        if (settings.value(storageKey, '') !== snapshot) {
            message = '本机预设已经改变，请重新打开。'; damaged = true; return false
        }
        const raw = JSON.stringify({kind:kind, version:1, items:items})
        if (items.length > 64 || raw.length > 2 * 1024 * 1024) { message = '预设架已满，请先删除不用的音色。'; return false }
        settings.setValue(storageKey, raw)
        settings.sync()
        if (settings.value(storageKey, '') !== raw) { message = '本机预设写入失败。'; return false }
        snapshot = raw; personal = items
        return true
    }
    function choose(i) {
        index = i; message = ''; confirm = ''; all = false
        nameField.text = userPatch ? selection.name : ''
        preview.positionViewAtBeginning()
        browser.positionViewAtIndex(i, ListView.Contain)
    }
    function save(overwrite) {
        if (!ready || damaged || nameField.inputMethodComposing) return
        const name = nameField.text.trim()
        if (!validName(name)) { message = '请输入 1–60 个字符的预设名。'; return }
        const found = personal.findIndex(p => p.name === name)
        if (found >= 0 && !overwrite) { confirm = 'overwrite'; return }
        confirm = ''
        const assets = studio.project.assets || []
        const tables = synth ? (device.asset_ids || []).map(id => S.byId(assets, id)) : []
        if (!tables.every(verified)) { message = '波表未通过校验，请检查素材后再保存。'; return }
        const patch = {name:name, algorithm:device.algorithm_version, tables:tables.map(hashOf), parameters:parameters(device.parameters)}
        const check = resolve(patch)
        if (check.error) { message = check.error; return }
        const items = personal.slice()
        const i = found >= 0 ? found : items.length
        items[i] = patch
        if (persist(items)) { choose(factory.length + i); message = '已保存到本机，可在设备中调整后同名覆盖。' }
    }
    function apply(reset) {
        if (!ready) return
        const checked = reset ? {preset:{preset_id:'default'}} : resolve(selection)
        if (checked.error) { message = checked.error; return }
        const label = reset ? '恢复默认参数' : '应用参数预设 · ' + selection.name
        studio.dispatchBatch([{op:'preset.apply', device_id:owner, preset:checked.preset}], label, head, branch)
        close()
    }
    function accept() {
        if (confirm === 'reset') { apply(true); return }
        if (confirm === 'overwrite') { save(true); return }
        if (confirm === 'delete' && userPatch && !damaged) {
            const items = personal.slice()
            items.splice(index - factory.length, 1)
            if (persist(items)) { choose(Math.max(0, index - 1)); message = '已删除本机预设，设备参数未改变。' }
        }
        confirm = ''
    }

    Ink { height: 28; text: '参数预设  /  ' + S.deviceName(root.kind); font.pixelSize: 16; font.weight: Font.DemiBold }
    Pad {
        objectName: 'preset.close'; anchors.right: parent.right
        icon: 'close'; flat: true; hint: '关闭预设架'; onClicked: root.close()
    }
    Ink {
        y: 30; width: parent.width; height: 22; color: S.sub; font.pixelSize: 12
        text: root.synth ? '仅含设备参数与波表哈希。保留当前种子，不含音频、自动化、外部调制或混音。'
                         : '仅含设备参数，不含采样音频、鼓垫、切片、自动化、外部调制或混音。'
    }
    Item {
        id: editor
        y: 62; width: parent.width; height: parent.height - y - 77
        enabled: !root.confirm
        TextField {
            id: nameField
            objectName: 'preset.name'
            width: parent.width - saveButton.width - 8; height: 32
            maximumLength: 60; font.family: S.face; font.pixelSize: 13
            selectByMouse: true; color: S.ink; placeholderTextColor: S.dim
            placeholderText: '为当前设备参数命名，保存在本机'
            background: Rectangle { color: S.recess; radius: 4; border.color: nameField.activeFocus ? root.accent : S.line }
            onAccepted: root.save(false)
            onTextEdited: root.message = ''
        }
        Pad {
            id: saveButton
            objectName: 'preset.save'; anchors.right: parent.right; height: 32
            label: '保存当前参数'; enabled: root.ready && !root.damaged && !!nameField.text.trim()
            onClicked: root.save(false)
        }
        ListView {
            id: browser
            objectName: 'preset.browser'
            y: 44; width: Math.round(editor.width * 0.39); height: editor.height - y
            model: root.rows; spacing: 2; clip: true
            ScrollBar.vertical: ScrollBar { width: 7 }
            delegate: Rectangle {
                id: row
                required property int index
                required property var modelData
                readonly property bool selected: root.index === index
                objectName: 'preset.row.' + index
                width: browser.width - 9; height: root.rowHeight; radius: 4
                color: selected ? Qt.alpha(root.accent, 0.14) : mouse.containsMouse ? S.hover : S.light
                border.color: activeFocus ? S.amber : 'transparent'
                activeFocusOnTab: enabled
                Accessible.role: Accessible.Button; Accessible.name: modelData.name
                onActiveFocusChanged: if (activeFocus) browser.positionViewAtIndex(index, ListView.Contain)
                Keys.onReturnPressed: root.choose(index)
                Keys.onEnterPressed: root.choose(index)
                Ink {
                    x: 9; width: parent.width - x - 45; height: parent.height
                    text: row.modelData.name; color: row.selected ? root.accent : S.ink
                }
                Ink {
                    anchors.right: parent.right; anchors.rightMargin: 8; height: parent.height
                    color: S.sub; font.pixelSize: 11; text: row.index < root.factory.length ? '示例' : '本机'
                }
                MouseArea {
                    id: mouse
                    anchors.fill: parent; cursorShape: Qt.PointingHandCursor; hoverEnabled: true
                    onClicked: { row.forceActiveFocus(); root.choose(row.index) }
                    ToolTip.visible: containsMouse; ToolTip.delay: 500
                    ToolTip.text: String(row.modelData.name).replace(/</g, '＜').replace(/>/g, '＞')
                }
            }
            Ink { visible: !browser.count; anchors.centerIn: parent; color: S.sub; text: '还没有本机预设' }
        }
        Rectangle {
            id: comparison
            x: browser.width + 2; y: browser.y; width: editor.width - x; height: browser.height
            color: S.recess; radius: 4
            Ink {
                x: 10; height: 33; color: S.sub; font.pixelSize: 12
                text: root.selection ? '当前 → 预设    ' + root.changes.length + ' / ' + root.specs.length + ' 项改变' : '设备参数'
            }
            Pad {
                objectName: 'preset.showAll'; anchors.right: parent.right; anchors.rightMargin: 5; y: 4
                label: root.all ? '只看差异' : '全部参数'; height: 25; pixels: 11; flat: true
                enabled: !!root.plan?.preview; checked: root.all; onClicked: root.all = !root.all
            }
            ListView {
                id: preview
                y: 35; width: parent.width; height: parent.height - y; clip: true
                model: root.all ? root.plan?.preview || [] : root.changes
                ScrollBar.vertical: ScrollBar { width: 7 }
                delegate: Item {
                    id: delta
                    required property var modelData
                    width: preview.width - 10; height: Math.round(26 * root.densityScale)
                    Ink {
                        x: 10; width: Math.floor(delta.width * 0.5) - 12; height: parent.height
                        text: root.displayName(delta.modelData); color: S.sub; font.pixelSize: 12
                    }
                    Ink {
                        x: Math.floor(delta.width * 0.5); width: parent.width - x; height: parent.height
                        horizontalAlignment: Text.AlignRight; numeric: true; font.pixelSize: 11
                        color: delta.modelData.before === delta.modelData.after ? S.sub : root.accent
                        text: root.displayValue(delta.modelData, delta.modelData.before) + ' → ' + root.displayValue(delta.modelData, delta.modelData.after)
                    }
                    HoverHandler { id: hover }
                    ToolTip.visible: hover.hovered; ToolTip.delay: 300
                    ToolTip.text: delta.modelData.key + '    ' + delta.modelData.before + ' → ' + delta.modelData.after + '  ' + (delta.modelData.unit === '%' ? '（比例）' : delta.modelData.unit)
                }
            }
            Ink {
                visible: !preview.count; anchors.centerIn: parent; color: S.sub; font.pixelSize: 12
                text: !root.selection ? '保存后可在这里比较和应用' : root.plan?.error ? '预设暂不可用' : '参数与当前设备相同'
            }
        }
    }
    Ink {
        y: editor.y + editor.height + 6; height: 27; width: parent.width; font.pixelSize: 12
        color: root.confirm || root.stale || root.plan?.error ? S.amber : S.sub
        text: root.stale ? '工程版本已变化，请重新打开预设架。'
              : root.confirm === 'reset' ? '确认恢复当前设备的全部默认参数？保留素材与路由，可撤销。'
              : root.confirm === 'delete' ? '永久删除本机预设？此操作不可撤销：' + (root.selection?.name || '')
              : root.confirm === 'overwrite' ? '覆盖同名本机预设？此操作不可撤销：' + nameField.text.trim()
              : root.message || root.plan?.error || (root.selection?.tables?.length
                    ? '波表按 SHA-256 匹配，保留原槽序，追加 ' + (root.plan?.preset?.asset_ids?.length || 0) + ' 个槽。'
                    : '选择预设只显示差异。应用后可编辑，撤销一次即可还原。')
    }
    Row {
        visible: !root.confirm; anchors.bottom: parent.bottom; spacing: 6
        Pad {
            objectName: 'preset.reset'; label: '恢复默认…'; enabled: root.ready
            onClicked: root.confirm = 'reset'
        }
        Pad {
            objectName: 'preset.delete'; label: '删除本机预设…'; flat: true
            visible: root.userPatch; enabled: !root.damaged; onClicked: root.confirm = 'delete'
        }
    }
    Row {
        anchors.right: parent.right; anchors.bottom: parent.bottom; spacing: 6
        Pad {
            objectName: 'preset.cancel'; label: '取消'; visible: !!root.confirm
            onClicked: root.confirm = ''
        }
        Pad {
            objectName: 'preset.confirm'; label: root.confirm === 'reset' ? '确认恢复默认' : root.confirm === 'delete' ? '确认删除' : '确认覆盖'
            checked: true; solid: true; visible: !!root.confirm; enabled: root.ready
            onClicked: root.accept()
        }
        Pad {
            objectName: 'preset.apply'; label: '应用预设'; checked: true; solid: true; accent: root.accent
            visible: !root.confirm
            enabled: root.ready && !!root.plan?.preset && (root.changes.length > 0 || !!root.plan.preset.asset_ids?.length)
            onClicked: root.apply(false)
        }
    }
}
