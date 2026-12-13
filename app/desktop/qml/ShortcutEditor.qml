pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import QtCore as Core
import "Style.js" as S

DockPopup {
    id: root
    objectName: 'shortcut.editor'
    property var actions: []
    // DockPopup scales its overlay contents with the host window's text scale.
    property real textScale: 1
    property real densityScale: 1
    property var overrides: ({})
    property bool captureActive: false
    property string pendingAction: ''
    property string candidateSequence: ''
    property string statusMessage: ''
    property var chords: []
    property bool initialized: false
    readonly property bool blockShortcuts: visible || captureActive
    readonly property var defaults: [
        { id: 'transport.play', label: '播放 / 暂停', sequence: 'Space' },
        { id: 'transport.stop', label: '停止', sequence: 'Shift+Space' },
        { id: 'transport.loop', label: '循环播放', sequence: 'L' },
        { id: 'sidebar.browser', label: '显示 / 隐藏素材栏', sequence: 'B' },
        { id: 'tool.snap', label: '吸附网格', sequence: 'G' },
        { id: 'tool.select', label: '选择工具', sequence: 'V' },
        { id: 'tool.draw', label: '绘制工具', sequence: 'D' },
        { id: 'edit.undo', label: '撤销', sequence: 'Ctrl+Z' },
        { id: 'edit.redo', label: '重做', sequence: 'Ctrl+Shift+Z' },
        { id: 'edit.duplicate', label: '复制所选内容', sequence: 'Ctrl+D', guarded: true },
        { id: 'edit.delete', label: '删除所选内容', sequence: 'Delete', guarded: true },
        { id: 'project.new', label: '新建工程', sequence: 'Ctrl+N', guarded: true },
        { id: 'project.open', label: '打开工程', sequence: 'Ctrl+O', guarded: true },
        { id: 'project.save', label: '保存工程', sequence: 'Ctrl+S', guarded: true },
        { id: 'project.saveAs', label: '另存工程', sequence: 'Ctrl+Shift+S', guarded: true },
        { id: 'project.audio', label: '导入音频', sequence: 'Ctrl+I', guarded: true },
        { id: 'transport.record', label: '录音', sequence: 'R' },
        { id: 'source.search', label: '搜索素材', sequence: 'Ctrl+F' },
        { id: 'workspace.arrange', label: '编曲工作区', sequence: 'F1' },
        { id: 'workspace.piano', label: '钢琴卷帘工作区', sequence: 'F2' },
        { id: 'workspace.rack', label: '音色工作区', sequence: 'F3' },
        { id: 'workspace.mix', label: '混音工作区', sequence: 'F4' },
        { id: 'sidebar.collaboration', label: '协作侧栏', sequence: 'F6' },
        { id: 'dock.audio', label: '音频编辑器', sequence: 'F5' },
        { id: 'dock.routing', label: '路由面板', sequence: 'F7' },
        { id: 'dock.automation', label: '自动化面板', sequence: 'F8' },
        { id: 'dock.performance', label: '演奏面板', sequence: 'F9' },
        { id: 'dock.delivery', label: '导出面板', sequence: 'F10' },
        { id: 'workspace.analyze', label: '分析工作区', sequence: 'Ctrl+5' },
        { id: 'workspace.studio', label: '协作室工作区', sequence: 'Ctrl+6' }
    ]
    readonly property var actionList: actions && actions.length ? actions : defaults
    readonly property real hostWidth: Overlay.overlay ? Overlay.overlay.width : 1280
    readonly property real hostHeight: Overlay.overlay ? Overlay.overlay.height : 800
    width: Math.min(720, Math.max(320, (hostWidth - 36) / Math.max(1, scale)))
    height: Math.min(760, Math.max(360, (hostHeight - 36) / Math.max(1, scale)))
    x: Math.max(0, (hostWidth - width * scale) / 2)
    y: Math.max(0, (hostHeight - height * scale) / 2)
    modal: true
    focus: true
    closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside
    padding: Math.round(18 * textScale)

    Core.Settings {
        id: settings
        category: 'KeyboardShortcuts'
    }

    function loadSettings() {
        let loaded = ({})
        try {
            const stored = JSON.parse(String(settings.value('overridesV1', '{}')))
            if (stored && typeof stored === 'object' && !Array.isArray(stored)) loaded = stored
        } catch (error) {
            loaded = ({})
        }
        overrides = loaded
    }

    function defaultFor(actionId) {
        const action = actionList.find(item => item && item.id === actionId)
        return action ? String(action.sequence || '') : ''
    }

    function sequenceFor(actionId) {
        if (Object.prototype.hasOwnProperty.call(overrides, actionId))
            return String(overrides[actionId] || '')
        return defaultFor(actionId)
    }

    function keyName(key) {
        if (key >= Qt.Key_A && key <= Qt.Key_Z) return String.fromCharCode(key)
        if (key >= Qt.Key_0 && key <= Qt.Key_9) return String.fromCharCode(key)
        if (key >= Qt.Key_F1 && key <= Qt.Key_F35) return 'F' + (key - Qt.Key_F1 + 1)
        switch (key) {
        case Qt.Key_Space: return 'Space'
        case Qt.Key_Tab: return 'Tab'
        case Qt.Key_Backtab: return 'Backtab'
        case Qt.Key_Backspace: return 'Backspace'
        case Qt.Key_Return: return 'Return'
        case Qt.Key_Enter: return 'Enter'
        case Qt.Key_Insert: return 'Insert'
        case Qt.Key_Delete: return 'Delete'
        case Qt.Key_Pause: return 'Pause'
        case Qt.Key_Print: return 'Print'
        case Qt.Key_Home: return 'Home'
        case Qt.Key_End: return 'End'
        case Qt.Key_Left: return 'Left'
        case Qt.Key_Right: return 'Right'
        case Qt.Key_Up: return 'Up'
        case Qt.Key_Down: return 'Down'
        case Qt.Key_PageUp: return 'PageUp'
        case Qt.Key_PageDown: return 'PageDown'
        case Qt.Key_Escape: return 'Escape'
        case Qt.Key_Plus: return 'Plus'
        case Qt.Key_Minus: return 'Minus'
        case Qt.Key_Equal: return 'Equal'
        case Qt.Key_Comma: return 'Comma'
        case Qt.Key_Period: return 'Period'
        case Qt.Key_Slash: return 'Slash'
        case Qt.Key_Backslash: return 'Backslash'
        case Qt.Key_BracketLeft: return 'BracketLeft'
        case Qt.Key_BracketRight: return 'BracketRight'
        case Qt.Key_Semicolon: return 'Semicolon'
        case Qt.Key_Apostrophe: return 'Apostrophe'
        case Qt.Key_QuoteLeft: return 'QuoteLeft'
        case Qt.Key_Asterisk: return 'Asterisk'
        case Qt.Key_ParenLeft: return 'ParenLeft'
        case Qt.Key_ParenRight: return 'ParenRight'
        case Qt.Key_Exclam: return 'Exclam'
        case Qt.Key_Question: return 'Question'
        case Qt.Key_Colon: return 'Colon'
        case Qt.Key_Less: return 'Less'
        case Qt.Key_Greater: return 'Greater'
        case Qt.Key_BraceLeft: return 'BraceLeft'
        case Qt.Key_BraceRight: return 'BraceRight'
        case Qt.Key_Bar: return 'Bar'
        case Qt.Key_AsciiTilde: return 'AsciiTilde'
        case Qt.Key_Ampersand: return 'Ampersand'
        case Qt.Key_At: return 'At'
        case Qt.Key_NumberSign: return 'NumberSign'
        case Qt.Key_Dollar: return 'Dollar'
        case Qt.Key_Percent: return 'Percent'
        case Qt.Key_AsciiCircum: return 'AsciiCircum'
        case Qt.Key_Underscore: return 'Underscore'
        default: return ''
        }
    }

    function chordFromEvent(event) {
        const modifiers = []
        if (event.modifiers & Qt.ControlModifier) modifiers.push('Ctrl')
        if (event.modifiers & Qt.AltModifier) modifiers.push('Alt')
        if (event.modifiers & Qt.ShiftModifier) modifiers.push('Shift')
        if (event.modifiers & Qt.MetaModifier) modifiers.push('Meta')
        const key = keyName(event.key)
        if (!key) return ''
        if (!modifiers.length && (key === 'Tab' || key === 'Backtab' || key === 'Return'
                                 || key === 'Enter' || key === 'Escape')) return ''
        return modifiers.length ? modifiers.join('+') + '+' + key : key
    }

    function normalizeChord(chord) {
        const parts = String(chord || '').trim().split('+').filter(part => part.length)
        if (!parts.length) return ''
        const key = parts.pop()
        const order = ['Ctrl', 'Alt', 'Shift', 'Meta']
        const mods = parts.map(part => part === 'Control' ? 'Ctrl' : part)
        mods.sort((a, b) => order.indexOf(a) - order.indexOf(b))
        return (mods.length ? mods.join('+') + '+' : '') + key
    }

    function normalizeSequence(sequence) {
        return String(sequence || '').split(',').map(part => normalizeChord(part)).filter(part => part).join(', ')
    }

    function formatSequence(sequence) {
        const normalized = normalizeSequence(sequence)
        return normalized ? normalized.replace(/, /g, '  →  ') : '未绑定'
    }

    function conflictFor(actionId, sequence) {
        const normalized = normalizeSequence(sequence)
        if (!normalized) return '请先录入按键组合'
        const reserved = {
            'Alt+F4': '系统保留快捷键',
            'Alt+Tab': '系统保留快捷键',
            'Ctrl+Alt+Delete': '系统保留快捷键',
            'Ctrl+Shift+Escape': '系统保留快捷键',
            'Meta+L': '系统保留快捷键',
            'Meta+D': '系统保留快捷键',
            'Meta+Tab': '系统保留快捷键',
            'Ctrl+Tab': '界面导航保留快捷键',
            'Ctrl+Shift+Tab': '界面导航保留快捷键',
            'Ctrl+Q': '应用保留快捷键',
            'Ctrl+W': '应用保留快捷键',
            'S': '时间线剪切工具保留按键'
        }
        for (const chord of normalized.split(', ')) {
            if (reserved[chord]) return reserved[chord]
            if (chord === 'Tab' || chord === 'Backtab' || chord === 'Escape'
                    || chord === 'Return' || chord === 'Enter') return '界面保留按键'
        }
        const candidateChords = normalized.split(', ')
        for (const action of actionList) {
            if (!action || action.id === actionId) continue
            const other = normalizeSequence(sequenceFor(action.id))
            if (!other) continue
            if (other === normalized) return '与「' + (action.label || action.id) + '」重复'
            const otherChords = other.split(', ')
            const shared = Math.min(candidateChords.length, otherChords.length)
            let prefix = true
            for (let i = 0; i < shared; ++i) {
                if (candidateChords[i] !== otherChords[i]) {
                    prefix = false
                    break
                }
            }
            if (prefix) return '与「' + (action.label || action.id) + '」存在组合前缀冲突'
        }
        return ''
    }

    function beginCapture(actionId) {
        chordTimer.stop()
        pendingAction = actionId
        candidateSequence = ''
        chords = []
        statusMessage = '按下按键组合；可录入两段快捷键。按 Esc 取消录入。'
        captureActive = true
        Qt.callLater(() => root.contentItem.forceActiveFocus())
    }

    function cancelCapture() {
        chordTimer.stop()
        captureActive = false
        pendingAction = ''
        candidateSequence = ''
        chords = []
        statusMessage = ''
    }

    function finishCapture() {
        chordTimer.stop()
        captureActive = false
        if (!chords.length) {
            statusMessage = '没有录入按键组合。'
            return
        }
        candidateSequence = chords.join(', ')
        const conflict = conflictFor(pendingAction, candidateSequence)
        statusMessage = conflict ? conflict : '已录入；确认后应用。'
    }

    function recordKey(event) {
        if (!captureActive || event.isAutoRepeat) {
            event.accepted = true
            return
        }
        const key = event.key
        if (key === Qt.Key_Control || key === Qt.Key_Shift || key === Qt.Key_Alt || key === Qt.Key_Meta) {
            event.accepted = true
            return
        }
        if (key === Qt.Key_Escape) {
            cancelCapture()
            event.accepted = true
            return
        }
        if (key === Qt.Key_Backspace && event.modifiers === Qt.NoModifier) {
            cancelCapture()
            statusMessage = '已取消录入。'
            event.accepted = true
            return
        }
        const chord = chordFromEvent(event)
        if (!chord) {
            statusMessage = '此按键不能单独用作快捷键。'
            event.accepted = true
            return
        }
        const reserved = {
            'Alt+F4': '系统保留快捷键',
            'Alt+Tab': '系统保留快捷键',
            'Ctrl+Alt+Delete': '系统保留快捷键',
            'Ctrl+Shift+Escape': '系统保留快捷键',
            'Meta+L': '系统保留快捷键',
            'Meta+D': '系统保留快捷键',
            'Meta+Tab': '系统保留快捷键',
            'Ctrl+Tab': '界面导航保留快捷键',
            'Ctrl+Shift+Tab': '界面导航保留快捷键',
            'Ctrl+Q': '应用保留快捷键',
            'Ctrl+W': '应用保留快捷键',
            'S': '时间线剪切工具保留按键'
        }
        if (reserved[chord]) {
            statusMessage = reserved[chord]
            event.accepted = false
            return
        }
        const next = chords.slice()
        next.push(chord)
        chords = next
        candidateSequence = chords.join(', ')
        if (chords.length >= 2) finishCapture()
        else chordTimer.restart()
        event.accepted = true
    }

    function applyCandidate() {
        if (!pendingAction || !candidateSequence) return
        const conflict = conflictFor(pendingAction, candidateSequence)
        if (conflict) {
            statusMessage = conflict
            return
        }
        saveOverride(pendingAction, candidateSequence)
        pendingAction = ''
        candidateSequence = ''
        chords = []
        statusMessage = '快捷键已保存到本机用户设置。'
    }

    function saveOverride(actionId, sequence) {
        const next = Object.assign({}, overrides)
        next[actionId] = sequence
        settings.setValue('overridesV1', JSON.stringify(next))
        settings.sync()
        overrides = next
    }

    function unbind(actionId) {
        saveOverride(actionId, '')
        if (pendingAction === actionId) cancelCapture()
        statusMessage = '已取消「' + (actionList.find(item => item.id === actionId)?.label || actionId) + '」的快捷键绑定。'
    }

    function resetAction(actionId) {
        const defaultSequence = defaultFor(actionId)
        const conflict = defaultSequence ? conflictFor(actionId, defaultSequence) : ''
        if (conflict) {
            statusMessage = '默认快捷键冲突：' + formatSequence(defaultSequence) + ' — ' + conflict + '。原绑定保持不变。'
            return false
        }
        const next = Object.assign({}, overrides)
        delete next[actionId]
        settings.setValue('overridesV1', JSON.stringify(next))
        settings.sync()
        overrides = next
        if (pendingAction === actionId) cancelCapture()
        statusMessage = '已恢复此操作的默认快捷键。'
        return true
    }

    onActionsChanged: if (initialized) loadSettings()
    onVisibleChanged: if (!visible) cancelCapture()
    Component.onCompleted: {
        initialized = true
        loadSettings()
    }

    Timer {
        id: chordTimer
        interval: 1100
        repeat: false
        onTriggered: root.finishCapture()
    }

    background: Rectangle {
        color: S.panel
        radius: Math.round(7 * root.textScale)
        border.color: '#515963'
        border.width: 1
    }

    contentItem: ColumnLayout {
        focus: true
        activeFocusOnTab: true
        Keys.priority: Keys.BeforeItem
        Keys.onPressed: event => {
            if (root.captureActive) root.recordKey(event)
        }
        spacing: Math.round(10 * root.textScale)
        RowLayout {
            Layout.fillWidth: true
            Layout.preferredHeight: Math.round(34 * root.textScale)
            ColumnLayout {
                spacing: 1
                Text {
                    text: '键盘快捷键'
                    color: S.ink
                    font.family: S.face
                    font.pixelSize: Math.round(17 * root.textScale)
                    font.weight: Font.DemiBold
                }
                Text {
                    text: '绑定仅保存在当前用户设置，不会写入工程。'
                    color: S.sub
                    font.family: S.face
                    font.pixelSize: Math.round(11 * root.textScale)
                }
            }
            Item { Layout.fillWidth: true }
            Button {
                id: closeButton
                text: '关闭'
                Accessible.name: '关闭键盘快捷键设置'
                Layout.preferredWidth: Math.round(60 * root.textScale)
                Layout.preferredHeight: Math.round(32 * root.textScale)
                onClicked: root.close()
                background: Rectangle {
                    color: closeButton.down ? S.hover : 'transparent'
                    radius: 4
                    border.color: closeButton.activeFocus ? S.amber : S.line
                }
                contentItem: Text {
                    text: closeButton.text
                    color: S.ink
                    font.family: S.face
                    font.pixelSize: Math.round(12 * root.textScale)
                    horizontalAlignment: Text.AlignHCenter
                    verticalAlignment: Text.AlignVCenter
                }
            }
        }

        Rectangle {
            id: candidatePanel
            objectName: 'shortcut.candidate'
            Layout.fillWidth: true
            Layout.preferredHeight: visible ? Math.round(92 * root.textScale) : 0
            visible: !!root.pendingAction || !!root.statusMessage
            radius: 5
            color: S.recess
            border.color: root.captureActive ? S.amber : S.line
            ColumnLayout {
                anchors.fill: parent
                anchors.margins: Math.round(8 * root.textScale)
                spacing: Math.round(5 * root.textScale)
                RowLayout {
                    Layout.fillWidth: true
                    Text {
                        Layout.fillWidth: true
                        text: root.pendingAction
                              ? (root.captureActive ? '正在录入：' + (root.candidateSequence ? root.formatSequence(root.candidateSequence) : '等待按键…')
                                                   : (root.candidateSequence ? root.formatSequence(root.candidateSequence) : '等待按键…'))
                              : '快捷键设置'
                        color: root.captureActive ? S.amber : S.ink
                        font.family: S.mono
                        font.pixelSize: Math.round(13 * root.textScale)
                        elide: Text.ElideRight
                    }
                    Button {
                        id: finishButton
                        text: '结束录入'
                        visible: root.captureActive && root.chords.length > 0
                        enabled: visible
                        Layout.preferredWidth: Math.round(82 * root.textScale)
                        Layout.preferredHeight: Math.round(29 * root.textScale)
                        onClicked: root.finishCapture()
                        background: Rectangle { color: finishButton.down ? S.hover : S.light; radius: 4; border.color: S.line }
                        contentItem: Text { text: finishButton.text; color: S.ink; font.family: S.face; font.pixelSize: Math.round(11 * root.textScale); horizontalAlignment: Text.AlignHCenter; verticalAlignment: Text.AlignVCenter }
                    }
                    Button {
                        id: cancelButton
                        text: '取消'
                        visible: !!root.pendingAction
                        Layout.preferredWidth: Math.round(52 * root.textScale)
                        Layout.preferredHeight: Math.round(29 * root.textScale)
                        onClicked: root.cancelCapture()
                        background: Rectangle { color: cancelButton.down ? S.hover : 'transparent'; radius: 4; border.color: S.line }
                        contentItem: Text { text: cancelButton.text; color: S.ink; font.family: S.face; font.pixelSize: Math.round(11 * root.textScale); horizontalAlignment: Text.AlignHCenter; verticalAlignment: Text.AlignVCenter }
                    }
                    Button {
                        id: applyButton
                        text: '应用'
                        visible: !!root.candidateSequence && !root.captureActive
                        enabled: visible && !root.conflictFor(root.pendingAction, root.candidateSequence)
                        Layout.preferredWidth: Math.round(52 * root.textScale)
                        Layout.preferredHeight: Math.round(29 * root.textScale)
                        onClicked: root.applyCandidate()
                        background: Rectangle { color: applyButton.down ? S.amber : '#74552e'; radius: 4; border.color: S.amber }
                        contentItem: Text { text: applyButton.text; color: S.ink; font.family: S.face; font.pixelSize: Math.round(11 * root.textScale); horizontalAlignment: Text.AlignHCenter; verticalAlignment: Text.AlignVCenter }
                    }
                }
                Text {
                    objectName: 'shortcut.status'
                    Layout.fillWidth: true
                    text: root.statusMessage || (root.captureActive ? '按 Esc 取消；连续录入两段组合，或等待自动结束。' : '')
                    color: (root.candidateSequence && root.conflictFor(root.pendingAction, root.candidateSequence))
                           || root.statusMessage.indexOf('保留') >= 0
                           || root.statusMessage.indexOf('冲突') >= 0 ? S.red : S.sub
                    font.family: S.face
                    font.pixelSize: Math.round(11 * root.textScale)
                    elide: Text.ElideRight
                }
            }
        }

        ScrollView {
            id: actionScroll
            objectName: 'shortcut.list'
            Layout.fillWidth: true
            Layout.fillHeight: true
            Layout.minimumHeight: Math.round(140 * root.textScale)
            clip: true
            ScrollBar.vertical.policy: ScrollBar.AsNeeded
            Column {
                id: actionRows
                width: actionScroll.availableWidth
                spacing: Math.round(4 * root.textScale)
                Repeater {
                    model: root.actionList
                    delegate: Rectangle {
                        id: actionRow
                        required property int index
                        required property var modelData
                        objectName: 'shortcut.row.' + actionRow.modelData.id
                        width: actionRows.width
                        height: Math.round(49 * root.textScale * root.densityScale)
                        radius: 4
                        color: index % 2 ? '#202329' : '#252a30'
                        border.color: root.pendingAction === actionRow.modelData.id ? S.amber : 'transparent'
                        RowLayout {
                            anchors.fill: parent
                            anchors.leftMargin: Math.round(9 * root.textScale)
                            anchors.rightMargin: Math.round(7 * root.textScale)
                            spacing: Math.round(8 * root.textScale)
                            ColumnLayout {
                                Layout.fillWidth: true
                                Layout.minimumWidth: Math.round(100 * root.textScale)
                                spacing: 0
                                Text {
                                    Layout.fillWidth: true
                                    text: actionRow.modelData.label || actionRow.modelData.id
                                    color: S.ink
                                    font.family: S.face
                                    font.pixelSize: Math.round(12 * root.textScale)
                                    elide: Text.ElideRight
                                }
                                Text {
                                    Layout.fillWidth: true
                                    visible: !!actionRow.modelData.guarded
                                    text: '操作受应用状态限制'
                                    color: S.dim
                                    font.family: S.face
                                    font.pixelSize: Math.round(9 * root.textScale)
                                    elide: Text.ElideRight
                                }
                            }
                            Text {
                                objectName: 'shortcut.sequence.' + actionRow.modelData.id
                                Layout.preferredWidth: Math.round(150 * root.textScale)
                                horizontalAlignment: Text.AlignRight
                                text: root.formatSequence(root.sequenceFor(actionRow.modelData.id))
                                color: root.sequenceFor(actionRow.modelData.id) ? S.amber : S.dim
                                font.family: S.mono
                                font.pixelSize: Math.round(11 * root.textScale)
                                elide: Text.ElideRight
                            }
                            Button {
                                id: editButton
                                objectName: 'shortcut.edit.' + actionRow.modelData.id
                                text: root.pendingAction === actionRow.modelData.id && root.captureActive ? '录入中' : '修改'
                                Accessible.name: '修改快捷键：' + (actionRow.modelData.label || actionRow.modelData.id)
                                Layout.preferredWidth: Math.round(54 * root.textScale)
                                Layout.preferredHeight: Math.round(31 * root.textScale)
                                onClicked: root.beginCapture(actionRow.modelData.id)
                                background: Rectangle { color: editButton.down ? S.hover : 'transparent'; radius: 4; border.color: editButton.activeFocus ? S.amber : S.line }
                                contentItem: Text { text: editButton.text; color: S.ink; font.family: S.face; font.pixelSize: Math.round(11 * root.textScale); horizontalAlignment: Text.AlignHCenter; verticalAlignment: Text.AlignVCenter }
                            }
                            Button {
                                id: unbindButton
                                objectName: 'shortcut.unbind.' + actionRow.modelData.id
                                text: '解绑'
                                Accessible.name: '取消快捷键绑定：' + (actionRow.modelData.label || actionRow.modelData.id)
                                Layout.preferredWidth: Math.round(48 * root.textScale)
                                Layout.preferredHeight: Math.round(31 * root.textScale)
                                onClicked: root.unbind(actionRow.modelData.id)
                                background: Rectangle { color: unbindButton.down ? S.hover : 'transparent'; radius: 4; border.color: unbindButton.activeFocus ? S.amber : S.line }
                                contentItem: Text { text: unbindButton.text; color: S.sub; font.family: S.face; font.pixelSize: Math.round(11 * root.textScale); horizontalAlignment: Text.AlignHCenter; verticalAlignment: Text.AlignVCenter }
                            }
                            Button {
                                id: resetButton
                                objectName: 'shortcut.reset.' + actionRow.modelData.id
                                text: '默认'
                                Accessible.name: '恢复默认快捷键：' + (actionRow.modelData.label || actionRow.modelData.id)
                                Layout.preferredWidth: Math.round(48 * root.textScale)
                                Layout.preferredHeight: Math.round(31 * root.textScale)
                                onClicked: root.resetAction(actionRow.modelData.id)
                                background: Rectangle { color: resetButton.down ? S.hover : 'transparent'; radius: 4; border.color: resetButton.activeFocus ? S.amber : S.line }
                                contentItem: Text { text: resetButton.text; color: S.sub; font.family: S.face; font.pixelSize: Math.round(11 * root.textScale); horizontalAlignment: Text.AlignHCenter; verticalAlignment: Text.AlignVCenter }
                            }
                        }
                    }
                }
            }
        }

        Text {
            Layout.fillWidth: true
            Layout.preferredHeight: Math.round(26 * root.textScale)
            text: '使用修改录入普通快捷键组合；最多两段。系统与重复快捷键会提示冲突。'
            color: S.dim
            font.family: S.face
            font.pixelSize: Math.round(10 * root.textScale)
            wrapMode: Text.Wrap
            elide: Text.ElideRight
        }
    }
}
