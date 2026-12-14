pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import "Style.js" as S

Rectangle {
    id: root
    required property var studio
    required property var instance
    required property var pattern
    required property color accent
    property real densityScale: 1
    property string ghostTrackId: ""
    property int rootPitchClass: -1
    property var selectedIds: []
    property bool independent: false
    readonly property var notes: pattern?.notes || []
    readonly property var note: visible && selectedIds.length === 1 ? S.byId(notes,selectedIds[0]) : null
    signal chooseNote(string id, real at)
    readonly property var musicTime: studio?.musicTime || null
    readonly property var uses: (studio.project.clips || []).filter(c => c.pattern_id === pattern?.id)
        .sort((a,b) => clipStart(a) - clipStart(b))
    readonly property var instrumentTracks: (studio && studio.project && studio.project.tracks
        ? studio.project.tracks : []).filter(track => track.kind === "instrument" &&
            String(track.id) !== String(instance?.track_id || ""))
    readonly property var ghostTrackChoices: [{id:"",label:"幽灵声部：关闭"}].concat(
        instrumentTracks.map(track => ({id:String(track.id),
            label:"幽灵声部："+String(track.name || track.id)})))
    readonly property var rootPitchChoices: [
        {value:-1,label:"根音：关闭"}, {value:0,label:"根音：C"}, {value:1,label:"根音：C♯"},
        {value:2,label:"根音：D"}, {value:3,label:"根音：D♯"}, {value:4,label:"根音：E"},
        {value:5,label:"根音：F"}, {value:6,label:"根音：F♯"}, {value:7,label:"根音：G"},
        {value:8,label:"根音：G♯"}, {value:9,label:"根音：A"}, {value:10,label:"根音：A♯"},
        {value:11,label:"根音：B"}
    ]
    readonly property int ghostTrackChoiceIndex: {
        for (var i = 0; i < ghostTrackChoices.length; ++i)
            if (ghostTrackChoices[i].id === ghostTrackId) return i
        return 0
    }
    readonly property int rootPitchChoiceIndex: {
        for (var i = 0; i < rootPitchChoices.length; ++i)
            if (rootPitchChoices[i].value === rootPitchClass) return i
        return 0
    }
    readonly property bool narrow: width < 250
    property int repeats: 1
    signal locate(string id, real start)
    color: S.panel; clip: true
    function update(fields) { studio.dispatchOperation('clip.update',{clip_id:instance.id,fields:fields}) }
    function time(q) { return {numerator:Math.round(q * 960), denominator:960} }
    function preciseTime(q) { const denominator = 1000000000; return {numerator:Math.round(q * denominator), denominator:denominator} }
    function clipRange(clip) {
        const range = clip && musicTime ? musicTime.clipRange(clip) : null
        return range && range.valid ? range : null
    }
    function clipStart(clip) {
        const range = clipRange(clip)
        return range ? Number(range.start) : S.time(clip?.start)
    }
    function barValue(qn) {
        if (!musicTime || !Number.isFinite(qn) || qn < 0) return NaN
        const position = musicTime.positionAt(qn)
        const length = Number(position.barEnd) - Number(position.barStart)
        return position.valid && length > 0
            ? Number(position.bar) + (qn - Number(position.barStart)) / length : NaN
    }
    function barText(qn) {
        const value = barValue(qn)
        return Number.isFinite(value) ? String(Number(value.toFixed(12))) : '—'
    }
    function qnAtBar(bar) {
        if (!musicTime || !Number.isFinite(bar) || bar < 1) return NaN
        const qn = Number(musicTime.quarterNotesAtBar(bar))
        return Number.isFinite(qn) && qn >= 0 ? qn : NaN
    }
    function startFieldsForBar(bar) {
        const qn = qnAtBar(bar)
        if (!Number.isFinite(qn)) return null
        const fields = {start:preciseTime(qn)}
        if (instance?.timebase === 'absolute') {
            const text = String(musicTime.frameAtQuarterNotes(qn,0))
            if (!/^\d+$/.test(text) || !Number.isSafeInteger(Number(text))) return null
            fields.absolute_frame_anchor = Number(text)
        }
        return fields
    }
    function editNote(fields) {
        if (!note || !pattern || !instance) return
        const args = {pattern_id:pattern.id, note_id:note.id, fields:fields, scope:independent ? 'clip' : 'shared'}
        if (independent) {
            args.clip_id = instance.id
            args.new_pattern_id = 'pattern.' + Date.now()
        }
        studio.dispatchOperation('note.update',args)
    }
    function copy() {
        const prefix = 'clip.' + Date.now() + '.'
        const ids = []
        for (let i = 0; i < repeats; ++i) ids.push(prefix + i)
        studio.dispatchOperation('clip.repeat',{clip_id:instance.id,scope:'shared',spacing:instance.length,ids:ids})
    }
    function clearStaleGhostTrack() {
        if (!ghostTrackId) return
        for (var i = 0; i < instrumentTracks.length; ++i)
            if (String(instrumentTracks[i].id) === ghostTrackId) return
        ghostTrackId = ""
    }
    onInstanceChanged: clearStaleGhostTrack()
    Component.onCompleted: clearStaleGhostTrack()
    Connections {
        target: root.studio
        ignoreUnknownSignals: true
        function onProjectChanged() { root.clearStaleGhostTrack() }
        function onProjectPathChanged() {
            root.ghostTrackId = ""
            root.rootPitchClass = -1
        }
    }
    Flickable {
        anchors.fill: parent; anchors.margins: 8
        contentHeight: content.height; clip: true; boundsBehavior: Flickable.StopAtBounds
        ScrollBar.vertical: ScrollBar { width: 6 }
        Column {
            id: content
            width: parent.width - 6; spacing: Math.round(6 * root.densityScale)
            Entry {
                width: parent.width; tint: root.accent
                value: root.pattern?.name || ''
                hint: '双击重命名共享乐句'
                onCommit: text => root.studio.dispatchOperation('pattern.update',{pattern_id:root.pattern.id, scope:'shared', fields:{name:text}})
            }
            Grid {
                id: grid
                columns: root.narrow ? 1 : 2; columnSpacing: 6; rowSpacing: 5
                readonly property int cellWidth: Math.floor((content.width - (columns - 1) * columnSpacing) / columns)
                Field {
                    preciseDisplay: true
                    label: '起始'; value: root.barText(root.clipStart(root.instance)); hint: '起始小节（按当前拍号）'
                    onCommit: v => { const fields = root.startFieldsForBar(Number(v)); if (fields) root.update(fields) }
                }
                Field {
                    label: '拍数'; value: String(S.time(root.instance?.length)); hint: '长度（四分音符数）'
                    onCommit: v => root.update({length:root.time(Math.max(1/960,Number(v)))})
                }
                Field {
                    label: '移调'; value: String(root.instance?.transpose ?? 0); hint: '片段移调（半音）'
                    onCommit: v => root.update({transpose:Math.round(Number(v))})
                }
                Pad {
                    width: grid.cellWidth; height: 23; pixels: 12; glyphSize: 14
                    label: '片段循环'; icon: 'loop'; checked: !!root.instance?.loop
                    onClicked: root.update({loop:!checked})
                }
                Field {
                    label: '次数'; value: String(root.repeats); hint: '追加副本数  1–32'
                    onCommit: v => root.repeats = S.clamp(Math.floor(Number(v)),1,32)
                }
                Pad {
                    width: grid.cellWidth; height: 23; pixels: 12; glyphSize: 14
                    icon: 'copy'; label: '追加引用'; hint: '在片段末尾追加共享引用'; onClicked: root.copy()
                }
            }
            Grid {
                columns: root.narrow ? 1 : 2; columnSpacing: 6; rowSpacing: 5
                ComboBox {
                    id: ghostTrackPicker
                    width: grid.cellWidth; height: 24
                    model: root.ghostTrackChoices; textRole: "label"
                    currentIndex: root.ghostTrackChoiceIndex
                    onActivated: function(index) { root.ghostTrackId = root.ghostTrackChoices[index].id }
                    contentItem: Ink {
                        x: 8; y: 0; width: Math.max(0, parent.width - 28); height: parent.height
                        text: ghostTrackPicker.displayText; color: S.sub; font.pixelSize: 11
                        elide: Text.ElideRight; verticalAlignment: Text.AlignVCenter
                    }
                    indicator: Ink {
                        x: parent.width - width - 6; width: 12; height: parent.height
                        text: "▾"; color: S.sub; font.pixelSize: 10
                        horizontalAlignment: Text.AlignHCenter; verticalAlignment: Text.AlignVCenter
                    }
                    background: Rectangle { color: S.recess; border.color: S.line; radius: 3 }
                    delegate: ItemDelegate {
                        id: ghostTrackDelegate
                        required property var modelData
                        width: ghostTrackPicker.width; height: 24
                        contentItem: Ink {
                            text: ghostTrackDelegate.modelData.label; color: S.sub; font.pixelSize: 11
                            elide: Text.ElideRight; verticalAlignment: Text.AlignVCenter
                        }
                        background: Rectangle { color: ghostTrackDelegate.highlighted ? S.line : S.panel }
                    }
                }
                ComboBox {
                    id: rootPitchPicker
                    width: grid.cellWidth; height: 24
                    model: root.rootPitchChoices; textRole: "label"
                    currentIndex: root.rootPitchChoiceIndex
                    onActivated: function(index) { root.rootPitchClass = root.rootPitchChoices[index].value }
                    contentItem: Ink {
                        x: 8; y: 0; width: Math.max(0, parent.width - 28); height: parent.height
                        text: rootPitchPicker.displayText; color: S.sub; font.pixelSize: 11
                        elide: Text.ElideRight; verticalAlignment: Text.AlignVCenter
                    }
                    indicator: Ink {
                        x: parent.width - width - 6; width: 12; height: parent.height
                        text: "▾"; color: S.sub; font.pixelSize: 10
                        horizontalAlignment: Text.AlignHCenter; verticalAlignment: Text.AlignVCenter
                    }
                    background: Rectangle { color: S.recess; border.color: S.line; radius: 3 }
                    delegate: ItemDelegate {
                        id: rootPitchDelegate
                        required property var modelData
                        width: rootPitchPicker.width; height: 24
                        contentItem: Ink {
                            text: rootPitchDelegate.modelData.label; color: S.sub; font.pixelSize: 11
                            elide: Text.ElideRight; verticalAlignment: Text.AlignVCenter
                        }
                        background: Rectangle { color: rootPitchDelegate.highlighted ? S.line : S.panel }
                    }
                }
            }
            Rectangle { height: 1; width: content.width; color: S.line }
            Ink {
                width: content.width; font.pixelSize: 12; color: S.sub
                text: '音符    ' + root.selectedIds.length + ' / ' + root.notes.length
            }
            Grid {
                visible: !!root.note; columns: grid.columns; columnSpacing: 6; rowSpacing: 5
                Field {
                    label: '音高'; value: String(root.note?.pitch ?? 0); hint: 'MIDI 音高  0–127'
                    onCommit: v => root.editNote({pitch:S.clamp(Math.round(Number(v)),0,127)})
                }
                Field {
                    label: '力度'; value: String(root.note?.velocity ?? 0); hint: '力度  0–1'
                    onCommit: v => root.editNote({velocity:S.clamp(Number(v),0,1)})
                }
                Field {
                    label: '起拍'; value: String(S.time(root.note?.start)); hint: '乐句内相对起点（拍）'
                    onCommit: v => root.editNote({start:root.time(Math.max(0,Number(v)))})
                }
                Field {
                    label: '时值'; value: String(S.time(root.note?.length)); hint: '音符长度（拍）'
                    onCommit: v => root.editNote({length:root.time(Math.max(1/960,Number(v)))})
                }
            }
            ListView {
                id: events
                visible: root.width >= 260 && root.height >= 360 && !!root.notes.length
                width: content.width; height: Math.max(94,root.height - 330)
                model: visible ? root.notes.length : 0
                clip: true; boundsBehavior: Flickable.StopAtBounds
                ScrollBar.vertical: ScrollBar { width: 7 }
                delegate: Rectangle {
                    id: eventRow
                    required property int index
                    readonly property var dataNote: root.notes[index]
                    readonly property bool selected: root.selectedIds.includes(dataNote.id)
                    width: events.width - 7; height: Math.round(25 * root.densityScale); radius: 3
                    color: selected ? Qt.alpha(root.accent,0.14) : hover.hovered ? S.hover : index % 2 ? S.panel : S.recess
                    Ink {
                        x: 6; height: parent.height; color: root.accent; numeric: true; font.pixelSize: 12
                        text: ['C','C#','D','D#','E','F','F#','G','G#','A','A#','B'][eventRow.dataNote.pitch % 12]
                              + (Math.floor(eventRow.dataNote.pitch/12) - 1)
                    }
                    Ink {
                        x: 50; width: Math.min(120,parent.width - 126); height: parent.height; numeric: true; font.pixelSize: 11
                        text: S.bars(root.clipStart(root.instance) - S.time(root.instance?.source_offset)
                                     + S.time(eventRow.dataNote.start),root.musicTime)
                    }
                    Ink {
                        visible: parent.width >= 365
                        x: 164; width: parent.width - x - 80; height: parent.height; numeric: true
                        text: S.fmt(S.time(eventRow.dataNote.length),'拍') + '   ·   ' + S.fmt(eventRow.dataNote.velocity, '')
                        font.pixelSize: 11; color: S.sub
                    }
                    Rectangle {
                        x: parent.width - 70; width: Math.round(62 * eventRow.dataNote.velocity); height: 4
                        anchors.verticalCenter: parent.verticalCenter; color: root.accent
                    }
                    HoverHandler { id: hover; cursorShape: Qt.PointingHandCursor }
                    TapHandler { onTapped: root.chooseNote(eventRow.dataNote.id, S.time(eventRow.dataNote.start)) }
                }
            }
            Rectangle { height: 1; width: content.width; color: S.line }
            Ink { font.pixelSize: 12; color: S.sub; text: '共享引用    ' + root.uses.length }
            Repeater {
                model: root.uses
                delegate: Pad {
                    required property var modelData
                    width: content.width; height: 26; flat: true; checked: root.instance?.id === modelData.id
                    alignLeft: true; accent: root.accent; icon: 'link'; glyphSize: 14; pixels: 12
                    label: root.barText(root.clipStart(modelData)) + ' 小节'
                    hint: modelData.id
                    onClicked: root.locate(modelData.id,root.clipStart(modelData))
                    Ink {
                        visible: !root.narrow; width: Math.max(0,parent.width - 118); x: 110; height: parent.height
                        text: S.title(S.byId(root.studio.project.tracks,parent.modelData.track_id)?.name)
                        font.pixelSize: 12; color: S.sub
                    }
                }
            }
        }
    }
    component Field: Item {
        id: field
        required property string label
        required property string value
        property alias hint: input.hint
        property bool preciseDisplay: false
        signal commit(string next)
        width: grid.cellWidth; height: 23
        Ink { width: 35; height: parent.height; font.pixelSize: 12; text: field.label; color: S.sub }
        Entry {
            id: input
            value: field.value
            x: 37; width: parent.width - x
            singleClick: true; numeric: true; pixels: 12; base: S.recess
            display: field.preciseDisplay ? field.value : String(Number(Number(value).toFixed(3)))
            onCommit: text => field.commit(text)
        }
    }
}
