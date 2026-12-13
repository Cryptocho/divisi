pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import QtCore as Core
import "Style.js" as S
import "../timeline" as Timeline

Window {
    id: win
    required property var studio
    title: (studio.projectName || 'Divisi') + (studio.dirty ? ' *' : '') + ' — Divisi'
    // Use the current screen only; virtual desktop width can span several monitors.
    Component.onCompleted: {
        displayMenu.loadSettings()
        const qhd = Screen.width * Screen.devicePixelRatio >= 2450 && Screen.height * Screen.devicePixelRatio >= 1330
        width = Math.min(Screen.width, Screen.desktopAvailableWidth, qhd ? Screen.width : 1440)
        height = Math.min(Screen.height, Screen.desktopAvailableHeight, qhd ? Screen.height : 900)
        if (qhd) showMaximized()
    }
    minimumWidth: 1024; minimumHeight: 640
    visible: true; color: S.edge
    readonly property var tracks: (studio.project.tracks || []).slice().sort((a,b) => a.order - b.order)
    readonly property var colors: tracks.map((t,i) => S.trackColor(t,i))
    readonly property var track: S.byId(tracks,studio.selectedTrackId)
    readonly property color accent: colors[tracks.findIndex(t => t.id === studio.selectedTrackId)] || S.amber
    readonly property var clip: S.byId(studio.project.clips,studio.selectedClipId)
    readonly property var pattern: S.byId(studio.project.patterns,clip?.pattern_id)
    readonly property string patternId: clip?.pattern_id || ''
    onPatternIdChanged: independent = false
    readonly property bool typing: !!activeFocusItem && 'inputMethodComposing' in activeFocusItem
    readonly property bool shortcuts: !typing && !confirm.visible && !pathDialog.visible && !displayMenu.visible
    Core.Settings {
        id: preferences
        category: 'Display'
    }
    readonly property real textScale: displayMenu.percent / 100
    readonly property real densityScale: [0.84, 1, 1.18][displayMenu.density]
    // Keep vector text, its editor and its hit target in the same type-relative units.
    // Both musical canvases cancel this transform and work in window pixels, not ems.
    Item {
        id: desk
        objectName: 'surface'
        readonly property real textScale: win.textScale
        readonly property real densityScale: win.densityScale
        scale: textScale; transformOrigin: Item.TopLeft
        width: win.width / scale; height: win.height / scale
        Binding {
            target: desk.ToolTip.toolTip
            property: 'font.pixelSize'
            value: Math.max(11,Math.round(13 * win.textScale))
        }
    }
    DisplayMenu {
        id: displayMenu
        settings: preferences
        x: win.width - width * scale - 12
        y: (toolbar.y + toolbar.height + 3) * win.textScale
    }
    property bool browser: true
    property bool collaboration: false
    property int workspace: 0
    property string editor: 'rack'
    property bool collapsed: false
    property bool independent: false
    property string tool: 'select'
    property int grid: 16
    property bool magnet: true
    // Give reclaimed space to the rack/mixer instead of drawing a tall empty grid.
    // Dragging the divider deliberately overrides this automatic split.
    readonly property real baseDock: Math.min(308,body.height * 0.30)
    readonly property int fittedRow: rowFor(body.height - baseDock - 4)
    property real lowerRatio: S.clamp(1 - (fittedRow * tracks.length + headers.headerHeight + 4) / Math.max(1,body.height),
                                      baseDock / Math.max(1,body.height), 0.47)
    property real pianoRatio: 0.48
    readonly property real snap: magnet ? 4 / grid : 0
    readonly property bool compose: !collapsed && editor === 'piano'
    function rowFor(space) {
        const available = Math.floor((space - headers.headerHeight) / Math.max(1,tracks.length))
        return Math.max(44, Math.round(densityScale * S.clamp(available,50,86)))
    }
    readonly property int rowSize: workspace === 0 && !compose && !collapsed ? fittedRow : rowFor(upper.height)
    readonly property bool wide: desk.width >= 1320
    readonly property int top: desk.height < 760 ? 52 : Math.round(60 * densityScale)
    function setWorkspace(index) {
        workspace = index
        collapsed = false
        if (index === 1) {
            editor = 'piano'
            if (!pattern) {
                const candidate = (studio.project.clips || []).find(c => c.track_id === studio.selectedTrackId && c.pattern_id)
                               || (studio.project.clips || []).find(c => c.pattern_id)
                if (candidate) studio.selectClip(candidate.id)
            }
        } else editor = index === 3 ? 'mix' : 'rack'
    }
    function openClip(id) {
        studio.selectClip(id)
        editor = 'piano'; collapsed = false
        if (workspace > 1) workspace = 0
        pianoTarget = true
    }
    function chooseDevice(trackId,deviceId) {
        studio.selectTrack(trackId)
        editor = 'rack'; collapsed = false
        if (workspace === 1 || workspace === 3) workspace = 0
        rack.choose(deviceId)
    }
    function scrollTo(value) { arrange.scrollY = S.clamp(Math.round(value),0,upper.maximum) * textScale }
    function trigger(action) {
        if (action === 'open') {
            pathField.text = studio.projectPath
            pathDialog.open(); pathField.forceActiveFocus(); pathField.selectAll()
        } else if (action === 'save') studio.saveProject()
        else if (action === 'new') confirm.ask('新建空白工程？', () => studio.newProject())
        else if (action === 'demo') confirm.ask('打开示例工程？', () => studio.loadDemo())
    }
    property bool pianoTarget: false
    readonly property bool notesTarget: compose && pianoTarget && !!pattern
    readonly property bool hasSelection: notesTarget ? piano.selectedIds.length > 0 : !!clip || arrange.selectedIds.length > 0
    function duplicate() {
        if (!hasSelection) return
        if (notesTarget) piano.duplicateSelection()
        else arrange.duplicateSelection()
    }
    function remove() {
        if (!hasSelection) return
        if (notesTarget) piano.deleteSelection()
        else arrange.deleteSelection()
    }
    function zoom(factor) { if (notesTarget) piano.zoom(factor); else arrange.zoom(factor) }
    function showBrowser(enabled) {
        if (enabled && upper.width < 830) collaboration = false
        browser = enabled
    }
    onComposeChanged: pianoTarget = compose
    function addTrack(kind) {
        const id = 'track.' + Date.now()
        studio.dispatchOperation('track.create', {track:{id:id, kind:kind, name:S.kinds[kind] + ' ' + (tracks.length + 1)}})
        pendingTrack = id
    }
    property string pendingTrack: ''
    Connections {
        target: win.studio
        function onProjectChanged() {
            if (win.pendingTrack && S.byId(win.studio.project.tracks,win.pendingTrack)) {
                win.studio.selectTrack(win.pendingTrack)
                win.pendingTrack = ''
                Qt.callLater(() => win.scrollTo(upper.maximum))
            }
        }
        function onSelectionChanged() {
            if (win.compose && !win.pattern && win.track) { win.editor = 'rack'; win.workspace = 0 }
        }
    }
    Transport {
        parent: desk
        id: transport
        studio: win.studio; width: parent.width; height: win.top
        onFileAction: action => win.trigger(action)
    }
    Rectangle {
        id: toolbar
        parent: desk
        y: transport.height + 1; width: parent.width; height: Math.round(40 * win.densityScale); color: '#1e2228'
        Row {
            id: views
            x: 8; anchors.verticalCenter: parent.verticalCenter; spacing: desk.width < 840 ? 1 : 3
            Pad {
                icon: 'browser'; checked: library.visible; flat: true; hint: '素材浏览器    B'
                objectName: 'sidebar.browser'
                onClicked: win.showBrowser(!library.visible)
            }
            Separator {}
            Repeater {
                model: [['arrange','编曲'], ['piano','作曲'], ['rack','音色'], ['mix','混音']]
                delegate: Pad {
                    required property int index
                    required property var modelData
                    icon: modelData[0]; label: desk.width < 900 ? '' : modelData[1]; checked: win.workspace === index; flat: true
                    objectName: 'workspace.' + icon
                    hint: modelData[1] + '工作区    F' + (index + 1)
                    onClicked: win.setWorkspace(index)
                }
            }
            Separator {}
            Pad { icon: 'pointer'; hint: '选择    V'; checked: win.tool === 'select'; flat: true; onClicked: win.tool = 'select' }
            Pad { icon: 'pen'; hint: '绘制    D'; checked: win.tool === 'draw'; flat: true; onClicked: win.tool = 'draw' }
            Pad { icon: 'snap'; hint: '吸附网格    G'; checked: win.magnet; flat: true; onClicked: win.magnet = !win.magnet }
            Pad {
                label: '1/' + win.grid; width: 54; hint: '切换网格精度'; pixels: 12
                onClicked: { win.grid = win.grid === 64 ? 1 : win.grid * 2; win.magnet = true }
            }
            Separator {}
            Pad { icon: 'copy'; flat: true; enabled: win.hasSelection; hint: '复制所选    Ctrl+D'; onClicked: win.duplicate() }
            Pad { icon: 'delete'; flat: true; enabled: win.hasSelection; hint: '删除所选    Delete'; onClicked: win.remove() }
            Separator {}
            Pad { icon: 'minus'; flat: true; hint: '缩小时间线'; onClicked: win.zoom(0.8) }
            Pad { icon: 'plus'; flat: true; hint: '放大时间线'; onClicked: win.zoom(1.25) }
        }
        Row {
            anchors.right: parent.right; anchors.rightMargin: 9; anchors.verticalCenter: parent.verticalCenter
            spacing: desk.width < 990 ? 3 : 6
            Row {
                id: loopRange
                readonly property bool narrow: desk.width < 990
                spacing: narrow ? 1 : 4
                Glyph { visible: !loopRange.narrow; icon: 'loop'; width: 15; anchors.verticalCenter: parent.verticalCenter; tint: win.studio.loopEnabled ? S.amber : S.dim }
                Entry {
                    height: 28; width: loopRange.narrow ? 32 : 53; numeric: true; pixels: 12; base: S.recess; tint: S.sub
                    value: String(1 + win.studio.loopStartQuarterNotes / 4); hint: '双击设置循环起点（小节）'
                    onCommit: next => win.studio.setLoop(true, Math.max(0,(Number(next) - 1) * 4), win.studio.loopEndQuarterNotes)
                }
                Glyph { icon: 'go'; width: 13; anchors.verticalCenter: parent.verticalCenter; tint: S.dim }
                Entry {
                    height: 28; width: loopRange.narrow ? 32 : 53; numeric: true; pixels: 12; base: S.recess; tint: S.sub
                    value: String(1 + win.studio.loopEndQuarterNotes / 4); hint: '双击设置循环终点（不包含此小节）'
                    onCommit: next => win.studio.setLoop(true, win.studio.loopStartQuarterNotes, (Number(next) - 1) * 4)
                }
                Separator {}
            }
            Pad {
                objectName: 'display.settings'
                icon: 'grid'; flat: true; checked: displayMenu.visible
                label: win.wide ? '显示  ' + displayMenu.percent + '%' : '显示'
                hint: '显示设置 · 信息密度与文字大小'
                onClicked: displayMenu.open()
            }
            Pad {
                icon: 'branch'; label: '协作'; accent: S.lilac; checked: win.collaboration; hint: '协作与版本    F6'
                objectName: 'sidebar.collaboration'
                onClicked: win.collaboration = !win.collaboration
            }
        }
    }
    Item {
        id: body
        parent: desk
        readonly property bool floatingRail: width < 1010
        y: toolbar.y + toolbar.height + 1; width: parent.width; height: parent.height - y - footer.height - 1
        Item {
            id: upper
            width: body.width - (rail.visible && !body.floatingRail ? rail.width + 1 : 0)
            height: body.height - lower.height - 4
            readonly property int maximum: Math.max(0, win.tracks.length * win.rowSize - height + headers.headerHeight)
            onMaximumChanged: if (arrange.scrollY > maximum * win.textScale) win.scrollTo(maximum)
            LibraryPane {
                id: library
                width: visible ? S.clamp(Math.round(desk.width * 0.14), 180, 310) : 0
                height: parent.height; visible: win.browser
                studio: win.studio; tracks: win.tracks; trackColors: win.colors; track: win.track; snap: win.snap
                rowHeight: Math.round((desk.width >= 2000 ? 36 : 31) * win.densityScale)
                onOpenClip: id => win.openClip(id)
                onInsertedDevice: id => win.chooseDevice(win.studio.selectedTrackId, id)
            }
            TrackHeaders {
                id: headers
                x: library.width + (library.visible ? 2 : 0)
                width: S.clamp(Math.round(desk.width * 0.155), 205, 278); height: parent.height
                studio: win.studio; tracks: win.tracks; trackColors: win.colors
                scrollY: arrange.scrollY / win.textScale
                rowHeight: win.rowSize; headerHeight: Math.round(34 * win.densityScale)
                onScroll: value => win.scrollTo(value)
                onAddTrack: kind => win.addTrack(kind)
                onRemoveTrack: id => confirm.ask('移除轨道与所属片段？', () => win.studio.dispatchOperation('track.remove',{track_id:id}))
            }
            Rectangle {
                id: timeline
                x: headers.x + headers.width + 1; width: parent.width - x - (vertical.visible ? 9 : 0)
                height: parent.height; clip: true; color: S.recess
                Timeline.Arrangement {
                    id: arrange
                    objectName: 'timeline.arrange'
                    transformOrigin: Item.TopLeft; scale: 1 / win.textScale
                    width: parent.width * win.textScale; height: parent.height * win.textScale
                    studio: win.studio; textScale: win.textScale; densityScale: win.densityScale
                    rowHeight: win.rowSize * win.textScale
                    headerHeight: headers.headerHeight * win.textScale
                    trackColors: win.colors
                    toolMode: win.tool; snapQuarterNotes: win.snap; independentCopy: win.independent
                    onEditClip: (clipId, scope) => win.openClip(clipId)
                    onVisibleStartQuarterNotesChanged: if (piano && piano.visible) piano.visibleStartQuarterNotes = visibleStartQuarterNotes
                    onPixelsPerQuarterChanged: if (piano && piano.visible) piano.pixelsPerQuarter = pixelsPerQuarter
                }
                TapHandler { onPressedChanged: if (pressed) win.pianoTarget = false }
                Pad {
                    visible: !win.tracks.length && !win.studio.loading
                    anchors.centerIn: parent; label: '添加乐器轨道'; icon: 'plus'
                    onClicked: win.addTrack('instrument')
                }
            }
            ScrollBar {
                id: vertical
                anchors.right: parent.right; y: headers.headerHeight
                width: 9; height: parent.height - y; visible: upper.maximum > 0
                orientation: Qt.Vertical; active: true
                size: height / (height + upper.maximum)
                position: headers.scrollY / (height + upper.maximum)
                onPositionChanged: if (pressed) win.scrollTo(position * (height + upper.maximum))
            }
        }
        MouseArea {
            y: upper.height; width: upper.width; height: 4
            enabled: !win.collapsed; cursorShape: Qt.SplitVCursor
            hoverEnabled: true; preventStealing: true
            onPositionChanged: event => {
                if (!pressed) return
                const ratio = 1 - mapToItem(body,0,event.y).y / body.height
                win.workspace = 0
                if (win.compose) win.pianoRatio = S.clamp(ratio,0.18,0.78)
                else win.lowerRatio = S.clamp(ratio,0.18,0.78)
            }
            Rectangle { anchors.fill: parent; color: parent.containsMouse ? S.amber : S.edge }
        }
        Item {
            id: lower
            anchors.bottom: parent.bottom; width: upper.width
            readonly property real ratio: win.workspace !== 0 ? 0.6 : win.compose ? win.pianoRatio : win.lowerRatio
            readonly property bool paired: width >= 2020 && win.tracks.length > 0 && !win.compose
            readonly property int rackWidth: paired ? Math.round(width * (win.editor === 'rack' ? 0.69 : 0.41)) : width
            height: win.collapsed ? tabs.height : S.clamp(Math.round(body.height * ratio), win.compose ? 285 : 184, body.height - 135)
            Rectangle {
                id: tabs
                width: parent.width; height: Math.round(38 * win.densityScale); color: '#292e35'
                Row {
                    id: editors
                    x: 8; anchors.verticalCenter: parent.verticalCenter; spacing: 4
                    Repeater {
                        model: [['rack','设备链'],['piano','钢琴卷帘'],['mix','混音台']]
                        delegate: Pad {
                            required property var modelData
                            icon: modelData[0]; label: modelData[1]; checked: win.editor === icon && !win.collapsed; flat: true
                            onClicked: { win.editor = icon; win.collapsed = false; win.workspace = 0 }
                        }
                    }
                    Separator {}
                    Rectangle { width: 4; height: 16; color: win.accent; radius: 1; anchors.verticalCenter: parent.verticalCenter }
                    Ink {
                        height: 28; width: Math.max(0, (lower.paired ? lower.rackWidth : tabs.width) - editors.x - x - (win.compose ? 183 : 52))
                        text: S.title(win.track?.name) + (win.compose && win.pattern ? '    /    ' + win.pattern.name : '')
                        color: win.accent; font.pixelSize: 13
                    }
                }
                Row {
                    visible: lower.paired && !win.collapsed
                    x: lower.rackWidth + 10; anchors.verticalCenter: parent.verticalCenter; spacing: 7
                    Glyph { icon: 'mix'; width: 16; anchors.verticalCenter: parent.verticalCenter }
                    Ink { text: '混音台'; font.pixelSize: 12; color: S.sub }
                }
                Row {
                    anchors.right: parent.right; anchors.rightMargin: 8; anchors.verticalCenter: parent.verticalCenter; spacing: 6
                    Pad {
                        visible: win.compose; checked: win.independent; icon: win.independent ? 'copy' : 'link'
                        label: win.independent ? '仅改此处' : '共享乐句'
                        objectName: 'pattern.scope'
                        enabled: !!win.pattern
                        hint: '切换音符编辑范围'
                        onClicked: {
                            win.independent = !win.independent
                            win.studio.editClip(win.studio.selectedClipId, win.independent ? 'this_copy' : 'shared')
                        }
                    }
                    Pad { icon: win.collapsed ? 'up' : 'down'; hint: '折叠 / 展开编辑器'; flat: true; onClicked: win.collapsed = !win.collapsed }
                }
            }
            Rectangle {
                y: tabs.height + 1; height: parent.height - y; width: parent.width
                visible: !win.collapsed; color: S.recess; clip: true
                DeviceRack {
                    id: rack
                    width: lower.rackWidth; height: parent.height
                    visible: win.editor === 'rack' || lower.paired
                    densityScale: win.densityScale
                    studio: win.studio; track: win.track; trackColor: win.accent
                    onNavigate: (trackId,deviceId) => win.chooseDevice(trackId,deviceId)
                }
                PhraseInspector {
                    visible: piano.visible
                    width: piano.x - 1; height: parent.height
                    studio: win.studio; instance: win.clip; pattern: win.pattern; accent: win.accent
                    selectedIds: piano.selectedIds; independent: win.independent; densityScale: win.densityScale
                    onChooseNote: (id, at) => {
                        win.pianoTarget = true
                        piano.setSelection([id])
                        const q = S.time(win.clip.start) - S.time(win.clip.source_offset) + at
                        const start = arrange.visibleStartQuarterNotes
                        if (q < start || q >= start + arrange.width / arrange.pixelsPerQuarter)
                            arrange.visibleStartQuarterNotes = Math.max(0,q - 1)
                    }
                    onLocate: (id, start) => {
                        win.openClip(id)
                        arrange.visibleStartQuarterNotes = Math.max(0, start - 1)
                    }
                }
                Timeline.PianoRoll {
                    id: piano
                    objectName: 'timeline.piano'
                    // The piano and arrangement share a physical time origin at every UI scale.
                    transformOrigin: Item.TopLeft; scale: 1 / win.textScale
                    keyboardWidth: Math.round(68 * win.textScale)
                    textScale: win.textScale; densityScale: win.densityScale
                    x: timeline.x - keyboardWidth / win.textScale
                    width: arrange.width + keyboardWidth; height: parent.height * win.textScale
                    visible: win.editor === 'piano' && !!win.pattern
                    onVisibleChanged: if (visible && arrange) {
                        visibleStartQuarterNotes = arrange.visibleStartQuarterNotes
                        pixelsPerQuarter = arrange.pixelsPerQuarter
                    }
                    onVisibleStartQuarterNotesChanged: if (visible && arrange) arrange.visibleStartQuarterNotes = visibleStartQuarterNotes
                    onPixelsPerQuarterChanged: if (visible && arrange) arrange.pixelsPerQuarter = pixelsPerQuarter
                    studio: win.studio; toolMode: win.tool; snapQuarterNotes: win.snap; independentCopy: win.independent
                    TapHandler { onPressedChanged: if (pressed) win.pianoTarget = true }
                }
                Ink { anchors.centerIn: parent; visible: win.compose && !win.pattern; text: '选择乐句或双击 MIDI 片段'; color: S.sub }
                Mixer {
                    x: lower.paired ? lower.rackWidth + 2 : 0
                    width: parent.width - x; height: parent.height; visible: win.editor === 'mix' || lower.paired
                    densityScale: win.densityScale
                    studio: win.studio; tracks: win.tracks; trackColors: win.colors
                }
            }
        }
        Rectangle {
            anchors.fill: parent; color: '#6b08090b'
            visible: body.floatingRail && rail.visible
            MouseArea { anchors.fill: parent; onClicked: win.collaboration = false }
        }
        Collaboration {
            id: rail
            anchors.right: parent.right; width: S.clamp(Math.round(desk.width * 0.23),300,430)
            height: parent.height; visible: win.collaboration; studio: win.studio
            onDismiss: win.collaboration = false
        }
    }
    Rectangle {
        id: footer
        parent: desk
        height: 25; width: parent.width; anchors.bottom: parent.bottom; color: '#1a1d22'
        Ink {
            objectName: 'status.message'
            x: 12; width: parent.width - details.width - 42; height: parent.height
            text: win.studio.errorText || win.studio.statusText
            color: win.studio.errorText ? S.red : S.sub; font.pixelSize: 11
            HoverHandler { id: statusHover }
            ToolTip.visible: statusHover.hovered && truncated; ToolTip.text: text
        }
        Row {
            id: details
            anchors.right: parent.right; anchors.rightMargin: 12; height: parent.height; spacing: 18
            Ink { text: win.tracks.length + ' 轨道    ' + (win.studio.project.clips?.length || 0) + ' 片段'; height: parent.height; color: S.dim; font.pixelSize: 11 }
            Ink { text: win.studio.project.sample_rate ? (win.studio.project.sample_rate / 1000) + ' kHz' : ''; height: parent.height; color: S.sub; numeric: true; font.pixelSize: 11 }
        }
    }
    DockPopup {
        id: confirm
        property var callback
        function ask(question, next) { prompt.text = question; callback = next; open() }
        anchors.centerIn: parent; width: 332; height: 123; padding: 16; modal: true; focus: true
        background: Rectangle { color: S.panel; radius: 6; border.color: S.line }
        Ink { id: prompt; width: parent.width; height: 36; font.pixelSize: 15 }
        Row {
            anchors.right: parent.right; anchors.bottom: parent.bottom; spacing: 8
            Pad { label: '取消'; onClicked: confirm.close() }
            Pad { label: '继续'; checked: true; solid: true; onClicked: { confirm.close(); confirm.callback() } }
        }
    }
    DockPopup {
        id: pathDialog
        function submit() {
            const path = pathField.text.trim()
            if (!path) return
            close()
            win.studio.openProject(path)
        }
        anchors.centerIn: parent; width: 520; height: 160; padding: 18; modal: true; focus: true
        background: Rectangle { color: S.panel; radius: 6; border.color: S.line }
        Ink { text: '打开 .divisi 工程目录'; font.pixelSize: 15 }
        TextField {
            id: pathField
            y: 38; width: parent.width; height: 36
            font.family: S.face; font.pixelSize: 14; color: S.ink; selectByMouse: true
            placeholderText: '输入工程路径'; placeholderTextColor: S.dim
            background: Rectangle { color: S.recess; radius: 4; border.color: pathField.activeFocus ? S.amber : S.line }
            onAccepted: pathDialog.submit()
        }
        Row {
            anchors.right: parent.right; anchors.bottom: parent.bottom; spacing: 8
            Pad { label: '取消'; onClicked: pathDialog.close() }
            Pad { label: '打开'; enabled: !!pathField.text.trim(); checked: true; solid: true; onClicked: pathDialog.submit() }
        }
    }
    component Separator: Rectangle {
        width: 1; height: 17; color: S.line; anchors.verticalCenter: parent.verticalCenter
    }
    component KeyBinding: Shortcut { enabled: win.shortcuts }
    Shortcut { sequence: 'Escape'; enabled: displayMenu.visible; onActivated: displayMenu.close() }
    KeyBinding { sequence: 'Space'; onActivated: transport.togglePlay() }
    KeyBinding { sequence: 'Shift+Space'; onActivated: win.studio.stop() }
    KeyBinding { sequence: 'L'; onActivated: transport.loop() }
    KeyBinding { sequence: 'B'; onActivated: win.showBrowser(!library.visible) }
    KeyBinding { sequence: 'G'; onActivated: win.magnet = !win.magnet }
    KeyBinding { sequence: 'V'; onActivated: win.tool = 'select' }
    KeyBinding { sequence: 'D'; onActivated: win.tool = 'draw' }
    KeyBinding { sequence: 'Ctrl+Z'; onActivated: if (win.studio.canUndo) win.studio.undo() }
    KeyBinding { sequence: 'Ctrl+Shift+Z'; onActivated: if (win.studio.canRedo) win.studio.redo() }
    KeyBinding { sequence: 'Ctrl+D'; onActivated: win.duplicate() }
    KeyBinding { sequence: 'Delete'; onActivated: win.remove() }
    KeyBinding { sequence: 'Ctrl+N'; onActivated: win.trigger('new') }
    KeyBinding { sequence: 'Ctrl+O'; onActivated: win.trigger('open') }
    KeyBinding { sequence: 'Ctrl+S'; onActivated: win.trigger('save') }
    KeyBinding { sequence: 'Ctrl+F'; onActivated: { win.showBrowser(true); library.focusSearch() } }
    KeyBinding { sequence: 'F1'; onActivated: win.setWorkspace(0) }
    KeyBinding { sequence: 'F2'; onActivated: win.setWorkspace(1) }
    KeyBinding { sequence: 'F3'; onActivated: win.setWorkspace(2) }
    KeyBinding { sequence: 'F4'; onActivated: win.setWorkspace(3) }
    KeyBinding { sequence: 'F6'; onActivated: win.collaboration = !win.collaboration }
}
