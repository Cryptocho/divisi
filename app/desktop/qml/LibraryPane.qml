pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import "Style.js" as S

Rectangle {
    id: root
    required property var studio
    required property var shortcutsModel
    required property var tracks
    required property var trackColors
    required property var track
    required property var actions
    property int rowHeight: 30
    signal openClip(string id)
    signal selectDevice(string id)
    readonly property var assets: (studio.project.assets || []).filter(a => (a.id + a.uri + actions.assetName(a)).toLowerCase().includes(query))
    readonly property var trackDevices: (track?.device_ids || []).map(id => S.byId(studio.project.devices,id)).filter(Boolean)
    readonly property string query: search.text.toLowerCase().trim()
    readonly property var clips: studio.project.clips || []
    readonly property var patterns: (studio.project.patterns || []).map(p => {
        const matches = clips.filter(c => c.pattern_id === p.id)
        const index = tracks.findIndex(t => t.id === matches[0]?.track_id)
        return {id:p.id, name:p.name, index:index, matches:matches, duration:p.loop_duration, notes:p.notes.length}
    }).filter(p => p.name.toLowerCase().includes(query) || tracks[p.index]?.name.toLowerCase().includes(query))
      .sort((a,b) => a.index - b.index)
    readonly property var catalog: Object.keys(studio.deviceCatalog).filter(kind =>
        (kind + S.deviceName(kind)).toLowerCase().includes(query)).sort()
    function focusSearch() { search.forceActiveFocus(); search.selectAll() }
    color: '#1d2127'
    clip: true
    Rectangle {
        id: input
        x: 9; y: 9; width: parent.width - 18; height: 29; radius: 4; color: S.recess
        border.color: search.activeFocus ? S.amber : S.line
        Glyph { x: 8; width: 15; icon: 'search'; anchors.verticalCenter: parent.verticalCenter }
        Ink { x: 31; height: parent.height; color: S.dim; font.pixelSize: 12; text: '搜索素材'; visible: !search.text && !search.activeFocus }
        TextInput {
            id: search
            x: 31; width: parent.width - 58; height: parent.height
            color: S.ink; selectionColor: S.amber; selectedTextColor: S.edge
            font.family: S.face; font.pixelSize: 13; verticalAlignment: TextInput.AlignVCenter
            selectByMouse: true; clip: true
            Keys.onEscapePressed: { clear(); focus = false }
        }
        Pad {
            anchors.right: parent.right; visible: !!search.text
            flat: true; icon: 'close'; glyphSize: 14; onClicked: search.clear()
        }
    }
    Row {
        id: quick
        x: 8; y: 45; spacing: 3
        Pad {
            objectName: 'source.import'; icon: 'wave'; label: root.width > 225 ? '导入音频' : '导入'
            width: Math.max(68,root.width - 17 - (root.width > 225 ? 149 : 90))
            hint: '导入音频片段    ' + root.shortcutsModel.formatSequence(root.shortcutsModel.sequenceFor('project.audio'))
            onClicked: root.actions.present('audio')
        }
        Pad {
            objectName: 'source.reference'; icon: 'scope'; label: root.width > 225 ? '参考' : ''
            hint: '导入独立参考曲'; width: root.width > 225 ? 71 : 42
            onClicked: root.actions.present('reference')
        }
        Pad {
            objectName: 'source.kit'; icon: 'grid'; label: root.width > 225 ? '鼓组' : ''
            hint: '安装鼓组'; width: root.width > 225 ? 71 : 42
            onClicked: root.actions.installKit()
        }
    }
    Flickable {
        y: quick.y + quick.height + 7; width: parent.width; height: Math.max(0,parent.height - y)
        contentHeight: lists.height + 8; boundsBehavior: Flickable.StopAtBounds; clip: true
        ScrollBar.vertical: ScrollBar { width: 6 }
        Column {
            id: lists
            width: parent.width
            Section { id: media; label: '工程音源'; count: root.assets.length; visible: count > 0 }
            Repeater {
                model: media.expanded ? root.assets : []
                delegate: Rectangle {
                    id: source
                    required property var modelData
                    readonly property string name: root.actions.assetName(modelData)
                    readonly property var existing: root.clips.find(c => c.asset_id === modelData.id)
                    readonly property string lengthText: modelData.sample_rate ? (modelData.frames/modelData.sample_rate).toFixed(2) + ' s' : ''
                    width: lists.width; height: root.rowHeight; color: assetOver.hovered ? S.light : 'transparent'
                    HoverHandler { id: assetOver }
                    Glyph { x: 14; width: 16; icon: 'wave'; tint: S.mint; anchors.verticalCenter: parent.verticalCenter }
                    Ink {
                        x: 38; height: parent.height; width: parent.width - (duration.visible ? 130 : 73)
                        text: source.name; font.pixelSize: 12; color: root.studio.selectedClipId === source.existing?.id ? S.amber : S.ink
                    }
                    Ink {
                        id: duration
                        x: parent.width - 96; width: 58; height: parent.height; visible: source.width >= 259
                        text: source.lengthText; font.pixelSize: 10; numeric: true; color: S.sub; horizontalAlignment: Text.AlignRight
                    }
                    MouseArea {
                        objectName: 'source.asset:' + source.modelData.id
                        width: parent.width - 34; height: parent.height; cursorShape: Qt.PointingHandCursor
                        onClicked: { if (source.existing) root.openClip(source.existing.id); else root.actions.insertAsset(source.modelData) }
                    }
                    Pad {
                        objectName: 'source.insert:' + source.modelData.id
                        anchors.right: parent.right; anchors.rightMargin: 5; anchors.verticalCenter: parent.verticalCenter
                        icon: 'plus'; flat: true; width: 25; height: 24; glyphSize: 14
                        hint: '在播放头处插入音频片段'
                        onClicked: root.actions.insertAsset(source.modelData)
                    }
                    ToolTip.visible: assetOver.hovered && assetOver.point.position.x < width - 34; ToolTip.delay: 550
                    ToolTip.text: name + '    ' + lengthText + '    ' + modelData.sample_rate + ' Hz\n' + modelData.uri
                }
            }
            Section { id: phrases; label: '工程乐句'; count: root.patterns.length }
            Repeater {
                model: phrases.expanded ? root.patterns : []
                delegate: Rectangle {
                    id: pattern
                    required property var modelData
                    readonly property var firstClip: modelData.matches[0]
                    readonly property bool detailed: width >= 265 && height >= 35
                    readonly property bool current: modelData.matches.some(c => c.id === root.studio.selectedClipId)
                    width: lists.width; height: root.rowHeight
                    color: current ? Qt.alpha(S.amber, 0.12) : over.hovered ? S.light : 'transparent'
                    Glyph {
                        x: 14; anchors.verticalCenter: parent.verticalCenter
                        icon: 'piano'; width: 16; tint: root.trackColors[pattern.modelData.index] || S.sub
                    }
                    Ink {
                        x: 38; width: parent.width - 73; height: pattern.detailed ? 19 : parent.height
                        text: pattern.modelData.name; color: pattern.current ? S.amber : S.ink; font.pixelSize: 12
                    }
                    Ink {
                        visible: pattern.detailed
                        x: 38; y: 18; width: parent.width - 73; height: 16; color: S.dim; font.pixelSize: 10
                        text: pattern.modelData.notes + ' 个音符   ·   ' + pattern.modelData.matches.length + ' 处引用'
                    }
                    MouseArea {
                        width: parent.width - 34; height: parent.height
                        enabled: !!pattern.firstClip; cursorShape: Qt.PointingHandCursor
                        onClicked: root.openClip(pattern.firstClip.id)
                    }
                    HoverHandler { id: over }
                    Pad {
                        anchors.right: parent.right; anchors.rightMargin: 5; anchors.verticalCenter: parent.verticalCenter
                        icon: 'plus'; flat: true; width: 25; height: 24; glyphSize: 14
                        enabled: root.track?.kind === 'instrument'
                        hint: '在当前轨播放头处插入共享引用'
                        onClicked: root.actions.insertPattern(pattern.modelData)
                    }
                    ToolTip.visible: over.hovered && over.point.position.x < width - 34
                    ToolTip.text: modelData.name + '    ·    引用 ' + modelData.matches.length
                    ToolTip.delay: 600
                }
            }
            Section { id: plugins; label: '内置设备'; count: root.catalog.length }
            Repeater {
                model: plugins.expanded ? root.catalog : []
                delegate: Rectangle {
                    id: plugin
                    required property string modelData
                    readonly property bool synth: S.instrument(modelData)
                    readonly property var existing: root.trackDevices.find(d => d.kind === modelData)
                    readonly property bool needsTrack: synth && (root.track?.kind !== 'instrument' || root.trackDevices.some(d => S.instrument(d.kind)))
                    width: lists.width; height: root.rowHeight
                    color: deviceHover.hovered ? S.light : 'transparent'
                    Glyph {
                        x: 14; width: 16; icon: plugin.synth ? 'keys' : 'rack'
                        tint: plugin.synth ? S.amber : S.dim; anchors.verticalCenter: parent.verticalCenter
                    }
                    Ink {
                        x: 38; width: parent.width - (kindName.visible ? 180 : 73); height: parent.height
                        text: S.deviceName(plugin.modelData); font.pixelSize: 12; color: '#d8dce2'
                    }
                    Ink {
                        id: kindName
                        visible: plugin.width >= 265
                        x: parent.width - 140; height: parent.height; width: 104
                        text: plugin.modelData.toUpperCase(); font.pixelSize: 10; numeric: true
                        horizontalAlignment: Text.AlignRight; color: S.dim
                    }
                    HoverHandler { id: deviceHover }
                    MouseArea {
                        enabled: !!plugin.existing; width: parent.width - 34; height: parent.height
                        cursorShape: Qt.PointingHandCursor
                        onClicked: root.selectDevice(plugin.existing.id)
                    }
                    Pad {
                        anchors.right: parent.right; anchors.rightMargin: 5; anchors.verticalCenter: parent.verticalCenter
                        icon: 'plus'; flat: true; width: 25; height: 24; glyphSize: 14
                        objectName: 'source.device:' + plugin.modelData
                        enabled: plugin.synth || !!root.track
                        hint: plugin.needsTrack ? '新建' + S.deviceName(plugin.modelData) + '轨道' : '添加到当前轨道'
                        onClicked: {
                            if (plugin.needsTrack) root.actions.newTrack(plugin.modelData)
                            else root.actions.addDevice(plugin.modelData)
                        }
                    }
                }
            }
        }
    }
    component Section: Rectangle {
        required property string label
        required property int count
        property bool expanded: true
        width: lists.width; height: 31; color: head.containsMouse ? S.light : '#242930'
        Glyph { x: 10; width: 14; anchors.verticalCenter: parent.verticalCenter; icon: parent.expanded ? 'down' : 'right' }
        Ink { x: 31; height: parent.height; text: parent.label; color: S.sub; font.pixelSize: 12 }
        Ink {
            anchors.right: parent.right; anchors.rightMargin: 13; height: parent.height
            text: S.pad(parent.count); numeric: true; color: S.dim; font.pixelSize: 11
        }
        MouseArea { id: head; hoverEnabled: true; anchors.fill: parent; onClicked: parent.expanded = !parent.expanded }
    }
}
