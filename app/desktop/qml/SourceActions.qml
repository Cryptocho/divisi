pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import QtQuick.Dialogs
import "Style.js" as S

Item {
    id: root
    required property var studio
    required property var track
    required property real snap
    readonly property bool modal: dialog.visible || browseFile.visible || browseFolder.visible
    readonly property var project: studio.project
    readonly property var tracks: project.tracks || []
    readonly property var devices: project.devices || []
    readonly property var assets: project.assets || []
    property var pending: null
    property string importing: ''
    signal created(string trackId, string deviceId, string clipId, bool draw)

    function uid(type) { return studio.newEntityId(type) }
    function position() {
        const grid = snap || 1/960
        const qn = Math.max(0,Math.round(studio.playheadQuarterNotes/grid) * grid)
        const denominator = 1000000000
        return {numerator:Math.round(qn * denominator),denominator:denominator}
    }
    function frameAt(qn) {
        if (!studio.musicTime || !Number.isFinite(qn)) return NaN
        const text = String(studio.musicTime.frameAtQuarterNotes(qn,0))
        if (!/^\d+$/.test(text)) return NaN
        const frame = Number(text)
        return Number.isSafeInteger(frame) && frame >= 0 ? frame : NaN
    }
    function qnAtFrame(frame) {
        if (!studio.musicTime || !Number.isSafeInteger(frame) || frame < 0) return NaN
        const qn = Number(studio.musicTime.quarterNotesAtFrame(String(frame),0))
        return Number.isFinite(qn) && qn >= 0 ? qn : NaN
    }
    function timeObject(qn) {
        const denominator = 1000000000
        return {numerator:Math.round(qn * denominator),denominator:denominator}
    }
    // Wait for the exact committed IDs before transferring keyboard and track selection.
    function reveal() {
        const p = pending
        if (!p) return
        if (p.projectId !== project.id || p.branch !== studio.branchName) { pending = null; return }
        if (!S.byId(tracks,p.trackId) || (p.deviceId && !S.byId(devices,p.deviceId)) || (p.clipId && !S.byId(project.clips,p.clipId))) return
        pending = null
        created(p.trackId,p.deviceId,p.clipId,p.draw)
    }
    function target(trackId,deviceId,clipId,draw) {
        pending = {projectId:project.id,branch:studio.branchName,trackId:trackId,deviceId:deviceId || '',clipId:clipId || '',draw:!!draw}
    }
    function send(ops,label,trackId,deviceId,clipId,draw) {
        target(trackId,deviceId,clipId,draw)
        studio.dispatchBatch(ops,label,studio.revisionId,studio.branchName)
    }
    Connections {
        target: root.studio
        function onProjectChanged() { if (root.pending) Qt.callLater(root.reveal) }
        function onServiceResult(method,result) {
            if (!root.importing || method !== (root.importing === 'kit' ? 'instantiateBuiltInKit' : 'importAudioClip')) return
            if (!result.track_id || !(result.clip_id || result.device_id)) return
            root.importing = ''
            root.target(result.track_id,result.device_id,result.clip_id,false)
            Qt.callLater(root.reveal)
        }
        function onOperationFinished(ok,error) {
            if (!ok) { root.importing = ''; root.pending = null }
        }
    }
    function appendTrack(ops,kind,name) {
        const id = uid('track')
        const order = tracks.reduce((n,t) => Math.max(n,t.order + 1),0)
        const label = name + ' ' + (tracks.filter(t => t.kind === kind).length + 1)
        ops.push({op:'track.create',track:{id:id,kind:kind,order:order,name:label}})
        return id
    }
    function appendDevice(ops,trackId,kind) {
        const d = {id:uid('device'),kind:kind,track_id:trackId}
        if (S.instrument(kind)) d.index = 0
        ops.push({op:'device.create',device:d})
        return d.id
    }
    function appendPhrase(ops,trackId) {
        const pid = uid('pattern'), cid = uid('clip')
        const name = '乐句 ' + S.pad((project.patterns?.length || 0) + 1)
        ops.push({op:'pattern.create',pattern:{id:pid,name:name,loop_duration:16,notes:[]}})
        ops.push({op:'clip.create',clip:{id:cid,track_id:trackId,start:position(),length:16,pattern_id:pid}})
        return cid
    }
    function newTrack(kind) {
        const ops = [], type = S.instrument(kind) ? 'instrument' : kind
        const title = S.kinds[kind] || S.deviceName(kind)
        const trackId = appendTrack(ops,type,title)
        const deviceId = S.instrument(kind) ? appendDevice(ops,trackId,kind) : ''
        const clipId = ['synth','modular'].includes(kind) ? appendPhrase(ops,trackId) : ''
        send(ops,'新建' + title + '轨道',trackId,deviceId,clipId,!!clipId)
    }
    function newPhrase(trackId) {
        const owner = S.byId(tracks,trackId)
        if (owner?.kind !== 'instrument') { newTrack('synth'); return }
        const ops = []
        const source = owner.device_ids.map(id => S.byId(devices,id)).find(d => S.instrument(d?.kind))
        const deviceId = source?.id || appendDevice(ops,trackId,'synth')
        const clipId = appendPhrase(ops,trackId)
        send(ops,'新建四小节乐句',trackId,deviceId,clipId,true)
    }
    function insertPattern(pattern) {
        if (track?.kind !== 'instrument') return
        const id = uid('clip'), length = S.time(pattern.duration) > 0 ? pattern.duration : pattern.matches[0]?.length || 4
        send([{op:'clip.create',clip:{id:id,track_id:track.id,pattern_id:pattern.id,start:position(),length:length}}],
             '插入共享乐句',track.id,'',id,false)
    }
    function addDevice(kind) {
        if (!track) return
        const ops = [], id = appendDevice(ops,track.id,kind)
        send(ops,'添加' + S.deviceName(kind),track.id,id)
    }
    function assetName(asset) {
        if (!asset) return ''
        let pad
        for (const d of devices) {
            pad = d.pads?.find(p => p.asset_id === asset.id)
            if (pad) break
        }
        if (pad?.name) return pad.name
        const instance = project.clips?.find(c => c.asset_id === asset.id)
        const label = S.byId(tracks,instance?.track_id)?.name
        return (label || (pad ? '鼓垫 ' + pad.key : '音源')) + ' · ' + asset.id.slice(-8)
    }
    // Absolute clip endpoints use the project clock; source frames keep their native rate.
    function extent(startQN,asset) {
        const rate = Number(project.sample_rate || 0)
        if (!(rate > 0) || !(Number(asset?.frames) > 0) || !(Number(asset?.sample_rate) > 0)) return null
        const anchor = frameAt(startQN)
        const frames = Math.max(1,Math.ceil(Number(asset.frames) * rate / Number(asset.sample_rate)))
        const endFrame = anchor + frames
        if (!Number.isSafeInteger(anchor) || !Number.isSafeInteger(frames) || !Number.isSafeInteger(endFrame)) return null
        const start = qnAtFrame(anchor), end = qnAtFrame(endFrame)
        if (!Number.isFinite(start) || !Number.isFinite(end) || end <= start) return null
        return {anchor:anchor,frames:frames,start:timeObject(start),length:timeObject(end - start)}
    }
    function insertAsset(asset) {
        if (!asset?.frames || !asset.sample_rate) { present('repair',asset?.id); return }
        const start = position(), span = extent(S.time(start),asset)
        if (!span) return
        const ops = [], id = uid('clip')
        const targetId = ['reference','audio'].includes(track?.kind) ? track.id : appendTrack(ops,'audio',assetName(asset))
        ops.push({op:'clip.create',clip:{id:id,track_id:targetId,start:span.start,length:span.length,
            timebase:'absolute',asset_id:asset.id,source_start_frame:0,source_end_frame:asset.frames,
            absolute_frame_anchor:span.anchor,absolute_duration_frames:span.frames}})
        send(ops,'插入音源',targetId,'',id,false)
    }
    function installKit() { present('kit') }
    function present(mode,assetId) {
        dialog.mode = mode
        dialog.branch = studio.branchName
        dialog.head = studio.revisionId
        dialog.owner = track?.kind === mode ? track.id : ''
        dialog.at = S.time(position())
        dialog.assetId = assetId || ''
        dialog.replace = false
        if (mode === 'repair') studio.refreshAssetStatuses()
        pathField.text = mode === 'open' ? studio.projectPath : ''
        dialog.open()
        if (mode !== 'kit') { pathField.forceActiveFocus(); pathField.selectAll() }
    }
    function localPath(url) {
        const encoded = url.toString()
        return encoded.startsWith('file://') ? decodeURIComponent(encoded.slice(7)) : ''
    }
    FileDialog {
        id: browseFile
        title: dialog.titleText
        fileMode: FileDialog.OpenFile
        onAccepted: pathField.text = root.localPath(selectedFile)
    }
    FolderDialog {
        id: browseFolder
        title: dialog.mode === 'open' ? '选择工程目录' : '选择保存位置'
        onAccepted: {
            const base = root.localPath(selectedFolder)
            pathField.text = dialog.mode === 'open' ? base : base + '/' + root.studio.projectName.replace(/\//g,'-') + '.divisi'
            pathField.forceActiveFocus()
        }
    }
    DockPopup {
        id: dialog
        parent: Overlay.overlay
        x: parent ? Math.floor((parent.width - width*scale)/2) : 0
        y: parent ? Math.floor((parent.height - height*scale)/2) : 0
        width: 554; height: mode === 'repair' ? 418 : mode === 'kit' ? 186 : 243
        padding: 19; modal: true; focus: true
        background: Rectangle { color: S.panel; radius: 6; border.color: S.line }
        property string mode: 'open'
        property string branch
        property string head
        property string owner
        property real at
        property bool replace: false
        property string assetId
        readonly property var statusList: root.studio.assetStatuses || []
        readonly property var status: statusList.find(s => s.asset_id === assetId)
        readonly property bool folder: mode === 'open' || mode === 'saveAs'
        readonly property string titleText: ({open:'打开 .divisi 工程目录',saveAs:'工程另存为',audio:'导入音频片段',reference:'导入参考曲',kit:'安装内置鼓组',repair:'修复工程素材'})[mode]
        readonly property string description: {
            switch (mode) {
            case 'open': return '选择或输入包含工程数据的目录。'
            case 'saveAs': return '保存工程副本并切换到新工程。选择父目录后可编辑目标文件夹名。'
            case 'kit': return 'Drop Kit   /   新建乐器轨道，生成并保存鼓组音源、鼓垫和切片。可在鼓架中调整各垫音色。'
            case 'repair': return replace ? '替换会修改全部引用。请确认所选文件可代替原音源。' : '重新链接只接受与原文件 SHA-256 一致的音源。'
            default: return (owner ? S.byId(root.tracks,owner)?.name || '' : mode === 'audio' ? '新建音频轨道' : '新建参考轨道') + '    /    ' + S.bars(at,root.studio.musicTime) + (mode === 'reference' ? '    /    独立监听，不进入混音' : '')
            }
        }
        readonly property bool canSubmit: mode === 'kit' || (!!pathField.text.trim() && (mode !== 'repair' || !!status?.sha256))
        function submit() {
            if (!canSubmit || (mode === 'repair' && replace && !confirmReplace.checked)) return
            const path = pathField.text.trim()
            close()
            if (mode === 'open') root.studio.openProject(path)
            else if (mode === 'saveAs') root.studio.saveProjectAs(path,true)
            else if (mode === 'repair') {
                if (replace) root.studio.replaceAsset(assetId,path,true,branch,head)
                else root.studio.relinkAssetSource(assetId,path,status.sha256,branch,head)
            } else if (mode === 'kit') {
                root.importing = 'kit'
                root.studio.instantiateBuiltInKit('builtin.drop',branch,head,'',0)
            } else {
                root.importing = mode
                root.studio.importAudioClip(path,branch,head,owner,at,0,0,mode === 'reference')
            }
        }
        onOpened: confirmReplace.checked = false
        Ink { text: dialog.titleText; font.pixelSize: 16; font.weight: Font.DemiBold }
        Ink {
            y: 31; width: parent.width; height: 43; wrapMode: Text.Wrap; text: dialog.description
            color: dialog.replace ? S.red : S.sub; font.pixelSize: 13
        }
        ListView {
            id: repairs
            visible: dialog.mode === 'repair'; clip: true; y: 81; width: parent.width; height: 137
            model: visible ? dialog.statusList : []; spacing: 2
            ScrollBar.vertical: ScrollBar { width: 7 }
            delegate: Pad {
                id: file
                required property var modelData
                width: repairs.width - 9; height: 32; flat: true; checked: dialog.assetId === modelData.asset_id
                objectName: 'source.repair:' + modelData.asset_id
                hint: modelData.asset_id + '\nSHA-256: ' + modelData.sha256 + (modelData.message ? '\n' + modelData.message : '')
                onClicked: { dialog.assetId = modelData.asset_id; confirmReplace.checked = false; pathField.clear() }
                Ink {
                    x: 8; width: parent.width - 127; height: parent.height; color: file.foreground
                    text: root.assetName(S.byId(root.assets,file.modelData.asset_id)) + '    ·    ' + (file.modelData.sha256 || '').slice(0,12)
                }
                Ink {
                    anchors.right: parent.right; anchors.rightMargin: 9; height: parent.height
                    color: file.modelData.status === 'available' ? S.mint : S.red
                    text: ({available:'可用',mismatch:'校验失败',missing:'缺失',error:'不可用'})[file.modelData.status] || '检查中'
                }
            }
            Ink { visible: repairs.count === 0; anchors.centerIn: parent; color: S.sub; text: root.assets.length ? '正在检查素材' : '当前工程没有音源文件' }
        }
        Row {
            x: 0; y: 224; spacing: 7; visible: dialog.mode === 'repair'
            Pad { label: '重新链接'; checked: !dialog.replace; onClicked: dialog.replace = false }
            Pad { label: '替换音源'; checked: dialog.replace; accent: S.red; onClicked: dialog.replace = true }
            Pad {
                id: confirmReplace
                visible: dialog.replace; accent: S.red; label: '确认替换所有引用'; icon: checked ? 'diamond' : 'plus'
                objectName: 'source.confirmReplace'; onClicked: checked = !checked
            }
        }
        Row {
            visible: dialog.mode !== 'kit'; y: dialog.mode === 'repair' ? 265 : 93; width: parent.width; spacing: 7
            TextField {
                id: pathField
                objectName: 'source.path'
                width: parent.width - 51; height: 38
                font.family: S.face; font.pixelSize: 14; color: S.ink; selectByMouse: true
                placeholderText: dialog.folder ? '工程文件夹的完整路径' : '音频文件的完整路径'; placeholderTextColor: S.dim
                background: Rectangle { color: S.recess; radius: 4; border.color: pathField.activeFocus ? S.amber : S.line }
                onTextChanged: confirmReplace.checked = false
                onAccepted: dialog.submit()
            }
            Pad {
                objectName: 'source.browse'; icon: 'folder'; width: 44; height: 38; hint: '浏览本地文件'
                onClicked: { if (dialog.folder) browseFolder.open(); else browseFile.open() }
            }
        }
        Row {
            anchors.right: parent.right; anchors.bottom: parent.bottom; spacing: 8
            Pad { label: '取消'; onClicked: dialog.close() }
            Pad {
                objectName: 'source.submit'
                label: ({open:'打开',saveAs:'保存并切换',kit:'生成并安装',repair:dialog.replace ? '替换' : '重新链接'})[dialog.mode] || '导入'
                checked: true; solid: true; accent: dialog.replace ? S.red : S.amber
                enabled: dialog.canSubmit && (!dialog.replace || confirmReplace.checked); onClicked: dialog.submit()
            }
        }
    }
}
