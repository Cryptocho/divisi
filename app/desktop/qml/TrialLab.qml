pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import "Style.js" as S

Item {
    id: root
    required property var studio
    required property real densityScale
    readonly property var workspace: studio?.trialWorkspace || null
    readonly property var project: studio?.project || ({})
    readonly property var tracks: project.tracks || []
    readonly property var clips: project.clips || []
    readonly property var audioTracks: tracks.filter(t => t.kind === "audio")
    readonly property var referenceTracks: tracks.filter(t => t.kind === "reference")
    readonly property var audioClips: clips.filter(c => !!c.asset_id && !!root.trackFor(c.track_id))
    readonly property var referenceClips: audioClips.filter(c => root.trackFor(c.track_id)?.kind === "reference")
    readonly property var candidateClips: audioClips.filter(c => root.trackFor(c.track_id)?.kind === "audio")
    readonly property var targetTracks: audioTracks
    readonly property var selectedReference: root.clipFor(root.referenceClipId)
    readonly property var selectedProposal: (workspace?.referenceReport?.ranked_candidates || [])
        .find(c => root.referenceResultCurrent && c.candidate_id === root.selectedProposalId) || null
    readonly property bool trialBranch: !!workspace && !!workspace.branch && workspace.branch !== "main"
    readonly property bool verifiedCurrent: !!workspace?.faustVerified &&
        workspace.activeJobId === root.verifiedJobId && root.verifiedSource === root.faustSource &&
        root.verifiedTrackId === root.faustTrackId && root.verifiedClipId === root.faustClipId &&
        workspace.branch === root.verifiedBranch && workspace.head === root.verifiedHead &&
        workspace.faustReport?.state_round_trip_verified === true
    readonly property var faustParameters: verifiedCurrent ? (workspace.faustReport.parameters || []) : []
    readonly property int gap: Math.max(6, Math.round(8 * densityScale))
    property string referenceClipId: {
        const selected = root.clipFor(studio?.selectedClipId || "")
        return selected && root.trackFor(selected.track_id)?.kind === "reference" ? selected.id : ""
    }
    property string faustTrackId: {
        const selected = root.trackFor(studio?.selectedTrackId || "")
        return selected?.kind === "audio" ? selected.id : ""
    }
    property string faustClipId: {
        const selected = root.clipFor(studio?.selectedClipId || "")
        return selected && selected.track_id === root.faustTrackId ? selected.id : ""
    }
    property string targetTrackId: {
        const selected = root.trackFor(studio?.selectedTrackId || "")
        return selected?.kind === "audio" ? selected.id : ""
    }
    property string faustSource: "gain = hslider(\"gain\", 0.8, 0, 2, 0.01);\ncrossfeed = hslider(\"crossfeed\", 0.15, 0, 0.5, 0.01);\nprocess = _ * gain + _ * crossfeed, _ * crossfeed + _ * gain;"
    property string pendingFaustJobId: ""
    property string pendingFaustSource: ""
    property string pendingFaustTrackId: ""
    property string pendingFaustClipId: ""
    property string pendingFaustBranch: ""
    property string pendingFaustHead: ""
    property string verifiedJobId: ""
    property string verifiedSource: ""
    property string verifiedTrackId: ""
    property string verifiedClipId: ""
    property string verifiedBranch: ""
    property string verifiedHead: ""
    property var parameterValues: ({})
    property bool parameterDirty: false
    property bool authorizationChecked: false
    property var candidateClipIds: []
    property string referenceDownbeatFrameText: ""
    property string referenceFirstBeatText: ""
    property string referenceEndBeatText: ""
    property string referenceFramesPerBeatText: ""
    property var candidateAlignmentInputs: ({})
    property string selectedProposalId: ""
    property string pendingReferenceJobId: ""
    property string pendingReferenceSearchContextKey: ""
    property string referenceResultContextKey: ""
    readonly property string referenceSearchContextKey: JSON.stringify([
        referenceClipId, candidateClipIds, referenceDownbeatFrameText,
        referenceFirstBeatText, referenceEndBeatText, referenceFramesPerBeatText,
        candidateAlignmentInputs, String(workspace?.branch || ""), String(workspace?.head || "")
    ])
    readonly property bool referenceResultCurrent: !!workspace?.referenceReady &&
        !!referenceResultContextKey && referenceResultContextKey === referenceSearchContextKey
    property real columnWidth: Math.min(Math.max(0, width - 24), 1040)
    signal importRequested(string kind)

    function trackFor(id) { return tracks.find(t => t.id === id) || null }
    function clipFor(id) { return clips.find(c => c.id === id && !!c.asset_id) || null }
    function clipLabel(clip) {
        if (!clip) return ""
        const track = trackFor(clip.track_id)
        const role = track?.kind === "reference" ? "参考" : "候选音频"
        return role + " · " + (track?.name || clip.track_id) + " · " + String(clip.id).slice(-8)
    }
    function toggleCandidate(id) {
        const next = candidateClipIds.slice()
        const index = next.indexOf(id)
        if (index >= 0) {
            next.splice(index, 1)
            const alignments = Object.assign({}, candidateAlignmentInputs)
            delete alignments[id]
            candidateAlignmentInputs = alignments
        }
        else if (id !== referenceClipId && next.length < 16) next.push(id)
        candidateClipIds = next
        selectedProposalId = ""
    }
    function candidateAlignmentInput(id, field) {
        const inputs = candidateAlignmentInputs[id] || ({})
        return String(inputs[field] || "")
    }
    function setCandidateAlignmentInput(id, field, value) {
        const alignments = Object.assign({}, candidateAlignmentInputs)
        const alignment = Object.assign({}, alignments[id] || {})
        alignment[field] = String(value)
        alignments[id] = alignment
        candidateAlignmentInputs = alignments
    }
    function clearReferenceAlignmentInputs() {
        referenceDownbeatFrameText = ""
        referenceFirstBeatText = ""
        referenceEndBeatText = ""
        referenceFramesPerBeatText = ""
        candidateAlignmentInputs = ({})
        if (scroller) scroller.forceActiveFocus()
    }
    function alignmentInteger(text, signed) {
        const value = String(text || "").trim()
        if (!(signed ? /^-?[0-9]+$/.test(value) : /^[0-9]+$/.test(value)))
            return null
        const number = Number(value)
        return Number.isSafeInteger(number) ? number : null
    }
    function alignmentBeatRange(firstText, endText, framesText) {
        const firstValue = String(firstText || "").trim()
        const endValue = String(endText || "").trim()
        const framesValue = String(framesText || "").trim()
        if (!firstValue && !endValue && !framesValue) return ({ state: "absent" })
        if (!firstValue || !endValue || !framesValue) return ({ state: "invalid" })
        const first = Number(firstValue)
        const end = Number(endValue)
        const frames = Number(framesValue)
        if (!Number.isFinite(first) || !Number.isFinite(end) || !Number.isFinite(frames) ||
                first < 0 || end <= first || frames <= 0)
            return ({ state: "invalid" })
        return {
            state: "valid",
            value: { first_beat: first, end_beat: end, frames_per_beat: frames }
        }
    }
    function referenceAlignmentOptions() {
        const options = {}
        const referenceFrame = String(referenceDownbeatFrameText).trim()
        if (referenceFrame) {
            const frame = alignmentInteger(referenceFrame, false)
            if (frame === null) return null
            options.reference_first_downbeat_frame = frame
        }
        const referenceRange = alignmentBeatRange(
            referenceFirstBeatText, referenceEndBeatText, referenceFramesPerBeatText)
        if (referenceRange.state === "invalid") return null
        if (referenceRange.state === "valid" && !referenceFrame) return null
        if (referenceRange.state === "valid")
            options.reference_beat_range = referenceRange.value
        const candidateAlignments = {}
        for (const clipId of candidateClipIds) {
            const inputs = candidateAlignmentInputs[clipId] || ({})
            const alignment = {}
            const downbeat = String(inputs.firstDownbeatFrame || "").trim()
            if (downbeat) {
                const frame = alignmentInteger(downbeat, false)
                if (frame === null) return null
                alignment.first_downbeat_frame = frame
            }
            const beatRange = alignmentBeatRange(
                inputs.firstBeat, inputs.endBeat, inputs.framesPerBeat)
            if (beatRange.state === "invalid") return null
            if (beatRange.state === "valid" && !downbeat) return null
            if (beatRange.state === "valid") alignment.beat_range = beatRange.value
            const adjustmentText = String(inputs.alignmentAdjustmentFrames || "").trim()
            if (adjustmentText) {
                const adjustment = alignmentInteger(adjustmentText, true)
                const rate = Number(project.sample_rate || 0)
                if (adjustment === null || rate <= 0 || Math.abs(adjustment) > rate * 60)
                    return null
                alignment.alignment_adjustment_frames = adjustment
            }
            if (Object.keys(alignment).length) candidateAlignments[clipId] = alignment
        }
        if (Object.keys(candidateAlignments).length)
            options.candidate_alignments = candidateAlignments
        return options
    }
    readonly property bool referenceAlignmentValid: referenceAlignmentOptions() !== null
    function clearFaustVerification() {
        pendingFaustJobId = ""
        pendingFaustSource = ""
        pendingFaustTrackId = ""
        pendingFaustClipId = ""
        pendingFaustBranch = ""
        pendingFaustHead = ""
        verifiedJobId = ""
        verifiedSource = ""
        verifiedTrackId = ""
        verifiedClipId = ""
        verifiedBranch = ""
        verifiedHead = ""
        parameterValues = ({})
        parameterDirty = false
        authorizationChecked = false
    }
    function invalidateFaustInput() {
        const jobId = String(workspace?.activeJobId || "")
        if (jobId && (jobId === pendingFaustJobId || jobId === verifiedJobId))
            workspace.cancel(jobId)
        clearFaustVerification()
    }
    function presetForRevalidation() {
        if (!verifiedCurrent || !parameterDirty) return ({})
        return {
            formatVersion: 1,
            sourceSha256: String(workspace.faustReport.source_sha256 || ""),
            parameters: faustParameters.map(p => ({
                id: p.id,
                value: Object.prototype.hasOwnProperty.call(parameterValues, p.id)
                    ? Number(parameterValues[p.id]) : Number(p.value)
            }))
        }
    }
    function runFaust() {
        if (!trialBranch || !authorizationChecked || !faustTrackId || !faustClipId ||
                !faustSource.trim() || String(sourceEditor.text) !== faustSource) return
        const source = faustSource
        const trackId = faustTrackId
        const clipId = faustClipId
        const branch = String(workspace.branch)
        const head = String(workspace.head)
        const preset = presetForRevalidation()
        const jobId = workspace.startFaustTest(trackId, clipId, source, preset, true)
        authorizationChecked = false
        if (!jobId) return
        pendingFaustJobId = String(jobId)
        pendingFaustSource = source
        pendingFaustTrackId = trackId
        pendingFaustClipId = clipId
        pendingFaustBranch = branch
        pendingFaustHead = head
        verifiedJobId = ""
        parameterDirty = false
    }
    function updateParameter(id, value) {
        const next = Object.assign({}, parameterValues)
        next[id] = Number(value)
        parameterValues = next
        parameterDirty = true
    }
    function applySelectedProposal() {
        if (!selectedProposal?.usable_for_timbre_proposal ||
                !(selectedProposal?.bands || []).length || !targetTrackId || !referenceResultCurrent) return
        workspace.applyReferenceProposal(String(workspace.activeJobId), selectedProposalId, targetTrackId)
    }
    function syncReferenceAlignmentFields() {
        if (referenceDownbeatInput && referenceDownbeatInput.text !== referenceDownbeatFrameText)
            referenceDownbeatInput.text = referenceDownbeatFrameText
        if (referenceFirstBeatInput && referenceFirstBeatInput.text !== referenceFirstBeatText)
            referenceFirstBeatInput.text = referenceFirstBeatText
        if (referenceEndBeatInput && referenceEndBeatInput.text !== referenceEndBeatText)
            referenceEndBeatInput.text = referenceEndBeatText
        if (referenceFramesPerBeatInput && referenceFramesPerBeatInput.text !== referenceFramesPerBeatText)
            referenceFramesPerBeatInput.text = referenceFramesPerBeatText
    }
    function ancestorsVisible() {
        let item = root
        while (item) {
            if (!item.visible) return false
            item = item.parent
        }
        return true
    }
    onReferenceDownbeatFrameTextChanged: syncReferenceAlignmentFields()
    onReferenceFirstBeatTextChanged: syncReferenceAlignmentFields()
    onReferenceEndBeatTextChanged: syncReferenceAlignmentFields()
    onReferenceFramesPerBeatTextChanged: syncReferenceAlignmentFields()
    onFaustSourceChanged: {
        if (sourceEditor && sourceEditor.text !== faustSource)
            sourceEditor.text = faustSource
        authorizationChecked = false
    }
    onAuthorizationCheckedChanged: {
        if (faustAuthorization && faustAuthorization.checked !== authorizationChecked)
            faustAuthorization.checked = authorizationChecked
    }
    function uncertaintyText(items) {
        const labels = {
            shortOverlap: "重叠过短",
            lowSignal: "信号较弱",
            ambiguousAlignment: "对齐存在歧义",
            possibleMixedMaterialInterference: "完整混音可能受鼓/人声干扰"
        }
        return (items || []).map(item => labels[item] || String(item)).join("；")
    }
    function alignmentText(match) {
        const alignment = match?.alignment
        if (!alignment || !project.sample_rate) return "未找到有效对齐"
        const frames = Number(alignment.candidate_minus_reference_frames || 0)
        const seconds = frames / Number(project.sample_rate)
        return "候选−参考偏移 " + (frames >= 0 ? "+" : "") + frames + " 帧（" + seconds.toFixed(3) + " 秒）" +
            (alignment.downbeat_anchored ? " · 强拍锚定" : " · 自动对齐")
    }
    function bandSummary(match) {
        const bands = match?.bands || []
        return bands.length ? bands.map(b => Number(b.center_hz).toFixed(0) + " Hz " +
            (Number(b.gain_db) >= 0 ? "+" : "") + Number(b.gain_db).toFixed(1) + " dB").join("  ·  ")
            : "无可用频段建议；仍可试听匹配结果"
    }

    component SectionTitle: Ink {
        width: form.width; height: 22; color: S.ink
        font.pixelSize: 13; font.weight: Font.DemiBold
    }
    component NoteText: Ink {
        width: form.width; wrapMode: Text.Wrap; color: S.sub
        font.pixelSize: 11
    }
    component TrialPad: Pad {
        pixels: 13
        glyphSize: 17
    }
    component Select: AnalysisPicker {
        width: form.width; height: Math.max(30, 30 * root.densityScale)
        pixels: 13
    }
    component AlignmentInput: TextField {
        selectByMouse: true
        font.family: S.mono
        font.pixelSize: Math.max(12, Math.min(13, Math.round(13 * root.densityScale)))
        color: S.ink
        placeholderTextColor: S.sub
        Accessible.name: placeholderText
        Accessible.description: placeholderText
        ToolTip.visible: hovered || activeFocus
        ToolTip.delay: 500
        ToolTip.text: placeholderText
        implicitHeight: Math.max(25, 27 * root.densityScale)
        background: Rectangle {
            color: S.recess
            border.color: parent.activeFocus ? S.amber : S.line
            radius: 3
        }
    }
    clip: true
    Flickable {
        id: scroller
        anchors.fill: parent
        clip: true
        contentWidth: width
        contentHeight: form.implicitHeight + 22
        boundsBehavior: Flickable.StopAtBounds
        ScrollBar.vertical: ScrollBar { width: 7 }
        Column {
            id: form
            x: Math.max(12, Math.round((root.width - width) / 2)); y: 9; width: root.columnWidth
            spacing: root.gap

            Rectangle {
                width: form.width; height: 60; radius: 4
                color: root.trialBranch ? "#20312d" : "#382527"
                border.color: root.trialBranch ? S.mint : S.red
                Column {
                    x: 9; y: 5; width: parent.width - 18; spacing: 2
                    Ink {
                        objectName: "trial.identity"
                        width: parent.width; height: 24
                        text: "工程试验分支：" + (root.workspace?.branch || "未就绪")
                        color: root.trialBranch ? S.mint : S.red; font.weight: Font.DemiBold
                        font.pixelSize: 13
                    }
                    Ink {
                        width: parent.width; height: 20; color: S.sub; font.pixelSize: 10
                        text: "固定 HEAD " + String(root.workspace?.head || "—").slice(0, 14) +
                            "  ·  结果过期即作废；主分支只读"
                        elide: Text.ElideMiddle
                    }
                }
            }
            NoteText {
                text: "在主 Studio 中创建/切换试验分支后使用。仅对当前工程已导入的片段运行本地分析；没有自动发现候选、自动应用或自动打印。"
            }

            SectionTitle { text: "参考对照  ·  明确选择，不改工程" }
            Row {
                width: form.width; spacing: 6
                Select {
                    objectName: "trial.reference.clip"
                    width: parent.width - importReference.width - 6
                    placeholder: "请选择工程内的参考音频片段"
                    options: root.referenceClips.map(c => ({value:c.id,label:root.clipLabel(c),detail:c.id}))
                    value: root.referenceClipId
                    enabled: !root.workspace?.busy
                    onChosen: next => {
                        if (root.referenceClipId !== next) root.clearReferenceAlignmentInputs()
                        root.referenceClipId = next
                        root.selectedProposalId = ""
                    }
                }
                TrialPad {
                    id: importReference
                    objectName: "trial.import.reference"
                    width: Math.max(106, 112 * root.densityScale); height: Math.max(28, 30 * root.densityScale)
                    label: "导入参考曲"; icon: "scope"; accent: S.lilac
                    enabled: root.trialBranch && !root.workspace?.busy
                    hint: "通过 Studio 原有本地导入流程，导入到工程的独立参考轨"
                    onClicked: root.importRequested("reference")
                }
            }
            NoteText {
                visible: !root.referenceClips.length
                text: "尚无参考音频。请先在试验分支导入参考曲；导入完成后从上方列表明确选择片段。"
            }
            NoteText {
                text: "参考对齐（可选；帧相对所选片段解码/裁切后的音频，拍范围坐标相对强拍锚点）："
            }
            Row {
                width: form.width; spacing: 5
                AlignmentInput {
                    id: referenceDownbeatInput
                    objectName: "trial.reference.alignment.downbeat"
                    width: (parent.width - 15) / 4
                    placeholderText: "参考强拍帧"
                    enabled: !root.workspace?.busy
                    text: root.referenceDownbeatFrameText
                    onTextEdited: root.referenceDownbeatFrameText = text
                }
                AlignmentInput {
                    id: referenceFirstBeatInput
                    objectName: "trial.reference.alignment.firstBeat"
                    width: (parent.width - 15) / 4
                    placeholderText: "首拍"
                    enabled: !root.workspace?.busy
                    text: root.referenceFirstBeatText
                    onTextEdited: root.referenceFirstBeatText = text
                }
                AlignmentInput {
                    id: referenceEndBeatInput
                    objectName: "trial.reference.alignment.endBeat"
                    width: (parent.width - 15) / 4
                    placeholderText: "末拍（不含）"
                    enabled: !root.workspace?.busy
                    text: root.referenceEndBeatText
                    onTextEdited: root.referenceEndBeatText = text
                }
                AlignmentInput {
                    id: referenceFramesPerBeatInput
                    objectName: "trial.reference.alignment.framesPerBeat"
                    width: (parent.width - 15) / 4
                    placeholderText: "每拍帧数"
                    enabled: !root.workspace?.busy
                    text: root.referenceFramesPerBeatText
                    onTextEdited: root.referenceFramesPerBeatText = text
                }
            }
            NoteText { text: "候选片段（可多选；仅分析下列工程音频，不扫描文件夹）：" }
            Row {
                width: form.width; spacing: 6
                TrialPad {
                    objectName: "trial.candidate.clear"
                    width: 80; height: Math.max(28, 30 * root.densityScale)
                    label: "清空选择"; flat: true
                    enabled: root.candidateClipIds.length > 0 && !root.workspace?.busy
                    onClicked: {
                        root.candidateClipIds = []
                        root.candidateAlignmentInputs = ({})
                    }
                }
                TrialPad {
                    objectName: "trial.import.candidate"
                    width: Math.max(106, 112 * root.densityScale); height: Math.max(28, 30 * root.densityScale)
                    label: "导入候选音频"; icon: "wave"
                    enabled: root.trialBranch && !root.workspace?.busy
                    hint: "通过 Studio 原有本地导入流程，导入到工程音频轨"
                    onClicked: root.importRequested("audio")
                }
                Ink {
                    objectName: "trial.candidate.selectionCount"
                    property int count: root.candidateClipIds.length
                    width: Math.max(0, parent.width - 80 - 6 - 112 * root.densityScale - 6)
                    height: Math.max(28, 30 * root.densityScale); color: S.sub
                    font.pixelSize: 10
                    text: count + " 个候选已选择"
                }
            }
            ListView {
                id: candidateList
                objectName: "trial.candidate.list"
                width: form.width; height: Math.min(contentHeight, 4 * Math.max(66, 70 * root.densityScale))
                clip: true; interactive: contentHeight > height; spacing: 2
                model: root.candidateClips
                delegate: Column {
                    id: candidateRow
                    required property var modelData
                    required property int index
                    readonly property bool selected: root.candidateClipIds.includes(modelData.id)
                    width: ListView.view.width - 8
                    height: selected ? Math.max(62, 66 * root.densityScale) : Math.max(27, 29 * root.densityScale)
                    spacing: 3
                    Pad {
                        width: parent.width; height: Math.max(26, 28 * root.densityScale)
                        objectName: "trial.candidate:" + candidateRow.modelData.id
                        label: root.clipLabel(candidateRow.modelData)
                        checked: candidateRow.selected
                        enabled: !root.workspace?.busy &&
                            (checked || root.candidateClipIds.length < 16)
                        accent: S.amber; flat: true
                        hint: checked ? "已纳入本次参考分析" : "点击加入本次分析；可选填锚点/拍范围/帧偏移"
                        onClicked: root.toggleCandidate(candidateRow.modelData.id)
                    }
                    Row {
                        width: parent.width; height: Math.max(26, 27 * root.densityScale)
                        spacing: 4
                        visible: candidateRow.selected
                        onVisibleChanged: {
                            if (visible || !candidateAdjustmentInput) return
                            candidateDownbeatInput.text = ""
                            candidateFirstBeatInput.text = ""
                            candidateEndBeatInput.text = ""
                            candidateFramesPerBeatInput.text = ""
                            candidateAdjustmentInput.text = ""
                        }
                        AlignmentInput {
                            id: candidateDownbeatInput
                            objectName: "trial.candidate.alignment.downbeat:" + candidateRow.modelData.id
                            width: (parent.width - 16) / 5
                            placeholderText: "强拍帧"
                            enabled: !root.workspace?.busy
                            onTextEdited: root.setCandidateAlignmentInput(
                                candidateRow.modelData.id, "firstDownbeatFrame", text)
                            Binding {
                                target: candidateDownbeatInput; property: "text"
                                value: root.candidateAlignmentInput(candidateRow.modelData.id, "firstDownbeatFrame")
                                when: !candidateDownbeatInput.activeFocus
                                restoreMode: Binding.RestoreNone
                            }
                        }
                        AlignmentInput {
                            id: candidateFirstBeatInput
                            objectName: "trial.candidate.alignment.firstBeat:" + candidateRow.modelData.id
                            width: (parent.width - 16) / 5
                            placeholderText: "首拍"
                            enabled: !root.workspace?.busy
                            onTextEdited: root.setCandidateAlignmentInput(
                                candidateRow.modelData.id, "firstBeat", text)
                            Binding {
                                target: candidateFirstBeatInput; property: "text"
                                value: root.candidateAlignmentInput(candidateRow.modelData.id, "firstBeat")
                                when: !candidateFirstBeatInput.activeFocus
                                restoreMode: Binding.RestoreNone
                            }
                        }
                        AlignmentInput {
                            id: candidateEndBeatInput
                            objectName: "trial.candidate.alignment.endBeat:" + candidateRow.modelData.id
                            width: (parent.width - 16) / 5
                            placeholderText: "末拍（不含）"
                            enabled: !root.workspace?.busy
                            onTextEdited: root.setCandidateAlignmentInput(
                                candidateRow.modelData.id, "endBeat", text)
                            Binding {
                                target: candidateEndBeatInput; property: "text"
                                value: root.candidateAlignmentInput(candidateRow.modelData.id, "endBeat")
                                when: !candidateEndBeatInput.activeFocus
                                restoreMode: Binding.RestoreNone
                            }
                        }
                        AlignmentInput {
                            id: candidateFramesPerBeatInput
                            objectName: "trial.candidate.alignment.framesPerBeat:" + candidateRow.modelData.id
                            width: (parent.width - 16) / 5
                            placeholderText: "帧/拍"
                            enabled: !root.workspace?.busy
                            onTextEdited: root.setCandidateAlignmentInput(
                                candidateRow.modelData.id, "framesPerBeat", text)
                            Binding {
                                target: candidateFramesPerBeatInput; property: "text"
                                value: root.candidateAlignmentInput(candidateRow.modelData.id, "framesPerBeat")
                                when: !candidateFramesPerBeatInput.activeFocus
                                restoreMode: Binding.RestoreNone
                            }
                        }
                        AlignmentInput {
                            id: candidateAdjustmentInput
                            objectName: "trial.candidate.alignment.adjustment:" + candidateRow.modelData.id
                            width: (parent.width - 16) / 5
                            placeholderText: "偏移帧 ±"
                            enabled: !root.workspace?.busy
                            onTextEdited: root.setCandidateAlignmentInput(
                                candidateRow.modelData.id, "alignmentAdjustmentFrames", text)
                            Binding {
                                target: candidateAdjustmentInput; property: "text"
                                value: root.candidateAlignmentInput(
                                    candidateRow.modelData.id, "alignmentAdjustmentFrames")
                                when: !candidateAdjustmentInput.activeFocus
                                restoreMode: Binding.RestoreNone
                            }
                        }
                    }
                }
            }
            NoteText {
                text: "候选手动偏移是自动匹配结果上的帧增量（正值将候选移后）；部分填写的拍范围不会提交。"
            }
            NoteText { visible: !root.candidateClips.length; text: "尚无候选音频；请在试验分支导入本地候选片段。" }
            TrialPad {
                objectName: "trial.reference.search"
                width: form.width; height: Math.max(30, 32 * root.densityScale)
                label: root.workspace?.busy ? "正在准备…" : "仅分析所选参考与候选"
                icon: "analyze"; accent: S.lilac
                enabled: root.trialBranch && !root.workspace?.busy && !!root.selectedReference &&
                    root.candidateClipIds.length > 0 && !root.candidateClipIds.includes(root.referenceClipId) &&
                    root.referenceAlignmentValid
                hint: "每次至多处理 16 个明确选择的候选；边界与采样率会严格校验"
                onClicked: {
                    root.selectedProposalId = ""
                    root.referenceResultContextKey = ""
                    const options = root.referenceAlignmentOptions()
                    root.pendingReferenceSearchContextKey =
                        options !== null ? root.referenceSearchContextKey : ""
                    const jobId = options !== null
                        ? root.workspace?.startReferenceSearch(
                            root.referenceClipId, root.candidateClipIds, options)
                        : ""
                    root.pendingReferenceJobId = String(jobId || "")
                    if (!jobId) root.pendingReferenceSearchContextKey = ""
                }
            }
            NoteText {
                visible: !root.referenceAlignmentValid
                color: S.red
                text: "对齐参数不完整或无效；拍范围须与强拍帧锚点一起填写，且末拍大于首拍。"
            }
            NoteText {
                objectName: "trial.reference.status"
                visible: !!root.workspace?.referenceReady || !!root.workspace?.busy || !!root.workspace?.errorText
                color: root.workspace?.errorText ? S.red : S.sub
                text: root.workspace?.errorText || (root.workspace?.referenceReady &&
                    !root.referenceResultCurrent
                    ? "对齐输入已更改；请重新分析后使用结果。"
                    : root.workspace?.referenceReady
                    ? "参考匹配算法 v" +
                        String(root.workspace?.referenceReport?.algorithm_version || "—") +
                        " · " + String(root.workspace?.statusText || "")
                    : root.workspace?.statusText || "")
            }
            NoteText {
                objectName: "trial.reference.algorithm"
                visible: root.referenceResultCurrent
                text: "对齐算法版本 " +
                    String(root.workspace?.referenceReport?.algorithm_version || "—") +
                    " · 特征步长 " +
                    String(root.workspace?.referenceReport?.feature_hop_frames || "—") + " 帧"
            }
            NoteText {
                objectName: "trial.reference.resultStatus"
                property bool current: root.referenceResultCurrent
                visible: !!root.workspace?.referenceReady
                color: current ? S.mint : S.amber
                text: current ? "当前对齐输入的分析结果" : "对齐输入已更改；重新分析后才能使用结果"
            }
            TrialPad {
                objectName: "trial.reference.cancel"
                width: form.width; height: Math.max(27, 29 * root.densityScale)
                visible: !!root.workspace?.busy && !!root.workspace?.activeJobId
                label: root.workspace?.committing ? "提交中…" : "取消当前任务"
                flat: true; enabled: visible && !root.workspace?.committing
                onClicked: root.workspace?.cancel(String(root.workspace?.activeJobId || ""))
            }
            ListView {
                objectName: "trial.proposal.list"
                visible: root.referenceResultCurrent
                width: form.width; height: Math.min(contentHeight, 4 * 80)
                clip: true; interactive: contentHeight > height; spacing: 4
                model: visible ? (root.workspace?.referenceReport?.ranked_candidates || []) : []
                delegate: Rectangle {
                    id: proposalRow
                    required property var modelData
                    required property int index
                    readonly property var candidate: modelData
                    width: ListView.view.width - 8; height: 76; radius: 4
                    color: root.selectedProposalId === candidate.candidate_id ? "#30353c" : S.recess
                    border.color: root.selectedProposalId === candidate.candidate_id ? S.lilac : S.line
                    objectName: "trial.proposal.row:" + candidate.candidate_id
                    TrialPad {
                        objectName: "trial.proposal.select:" + proposalRow.candidate.candidate_id
                        anchors.fill: parent; flat: true
                        label: "#" + (proposalRow.index + 1) + "  " + root.clipLabel(root.clipFor(proposalRow.candidate.candidate_id)) +
                            "   ·   匹配 " + (100 * Number(proposalRow.candidate.score || 0)).toFixed(1) +
                            "%  ·  置信度 " + (100 * Number(proposalRow.candidate.confidence || 0)).toFixed(1) + "%"
                        checked: root.selectedProposalId === proposalRow.candidate.candidate_id
                        accent: S.lilac
                        onClicked: root.selectedProposalId = proposalRow.candidate.candidate_id
                    }
                    Ink {
                        x: 10; y: 28; width: parent.width - 20; height: 20
                        color: proposalRow.candidate.usable_for_timbre_proposal ? S.mint : S.amber
                        font.pixelSize: 10
                        text: root.alignmentText(proposalRow.candidate) + "  ·  " + root.bandSummary(proposalRow.candidate)
                        elide: Text.ElideRight
                    }
                    Ink {
                        x: 10; y: 49; width: parent.width - 20; height: 20
                        color: S.sub; font.pixelSize: 10; elide: Text.ElideRight
                        text: "谱形 " + Number(proposalRow.candidate.components?.frequency_envelope || 0).toFixed(2) +
                            " / 节奏亮度 " + Number(proposalRow.candidate.components?.temporal_brightness || 0).toFixed(2) +
                            "  ·  " + (root.uncertaintyText(proposalRow.candidate.uncertainty) || "未标记不确定性")
                    }
                }
            }
            NoteText {
                visible: root.referenceResultCurrent &&
                    !(root.workspace?.referenceReport?.ranked_candidates || []).length
                text: "没有可排序的结果。请确认所选片段具有足够重叠的非静音 PCM。"
            }
            Row {
                width: form.width; spacing: 7
                Select {
                    objectName: "trial.apply.track"
                    width: parent.width - applyProposal.width - 7
                    placeholder: "选择应用建议的目标音频轨"
                    options: root.targetTracks.map(t => ({value:t.id,label:"目标轨 · " + t.name,detail:t.id}))
                    value: root.targetTrackId
                    onChosen: next => root.targetTrackId = next
                }
                TrialPad {
                    id: applyProposal
                    objectName: "trial.proposal.apply"
                    width: Math.max(156, 168 * root.densityScale); height: Math.max(28, 30 * root.densityScale)
                    label: "应用所选 mastering 建议"; icon: "check"; accent: S.lilac
                    enabled: root.trialBranch && !root.workspace?.busy &&
                        !!root.selectedProposal?.usable_for_timbre_proposal &&
                        !!(root.selectedProposal?.bands || []).length &&
                        root.workspace?.referenceReady && !!root.targetTrackId
                    hint: "只把所选匹配的有界 EQ 建议作为普通、可撤销 mastering 设备加入目标轨"
                    onClicked: root.applySelectedProposal()
                }
            }
            NoteText {
                text: "试听与最终选择由制作人决定；系统不会自动应用建议。完整混音可能包含鼓/人声干扰。"
            }

            SectionTitle { text: "受限 Faust  ·  单片段离线验证" }
            NoteText {
                text: "例子是可编辑的立体声增益/串音矩阵。语法只允许有限 slider、数字、输入 _、括号、正负号及 + − ×；不支持 import、外部代码、递归、延迟或其他 UI。单次最多 960,000 帧（48 kHz 时 20 秒），沙盒墙钟/CPU 预算仍受限。"
            }
            Row {
                width: form.width; spacing: 6
                Select {
                    objectName: "trial.faust.track"
                    width: parent.width - importFaustClip.width - 6
                    placeholder: "选择现有音频轨"
                    options: root.audioTracks.map(t => ({value:t.id,label:t.name,detail:t.id}))
                    value: root.faustTrackId
                    onChosen: next => { root.faustTrackId = next; root.faustClipId = ""; root.invalidateFaustInput() }
                }
                TrialPad {
                    id: importFaustClip
                    objectName: "trial.import.faust"
                    width: Math.max(106, 112 * root.densityScale); height: Math.max(28, 30 * root.densityScale)
                    label: "导入音频"; icon: "wave"
                    enabled: root.trialBranch && !root.workspace?.busy
                    hint: "通过 Studio 原有本地导入流程导入候选音频"
                    onClicked: root.importRequested("audio")
                }
            }
            Select {
                objectName: "trial.faust.clip"
                placeholder: "选择一个工程内音频片段"
                options: root.candidateClips.filter(c => c.track_id === root.faustTrackId)
                    .map(c => ({value:c.id,label:root.clipLabel(c),detail:c.id}))
                value: root.faustClipId
                onChosen: next => { root.faustClipId = next; root.invalidateFaustInput() }
            }
            Row {
                width: form.width; spacing: 6
                TrialPad {
                    objectName: "trial.recipe.recover"
                    width: parent.width - loadRecipe.width - 6; height: Math.max(28, 30 * root.densityScale)
                    label: "读取已存配方"; flat: true
                    enabled: !!root.faustTrackId && !!root.faustClipId && !root.workspace?.busy
                    hint: "只读取所选片段里的源码与参数 JSON，不编译、不运行"
                    onClicked: root.workspace?.recoverRecipe(root.faustTrackId, root.faustClipId)
                }
                TrialPad {
                    id: loadRecipe
                    objectName: "trial.recipe.load"
                    width: Math.max(106, 116 * root.densityScale); height: Math.max(28, 30 * root.densityScale)
                    label: "载入编辑框"; flat: true
                    visible: !!root.workspace?.recoveredRecipe?.available
                    enabled: visible
                    hint: "只填入源码，不运行 Faust"
                    onClicked: {
                        root.faustSource = String(root.workspace?.recoveredRecipe?.source || "")
                        root.faustTrackId = String(root.workspace?.recoveredRecipe?.track_id || root.faustTrackId)
                        root.faustClipId = String(root.workspace?.recoveredRecipe?.clip_id || root.faustClipId)
                        root.clearFaustVerification()
                    }
                }
            }
            NoteText {
                objectName: "trial.recipe.status"
                visible: Object.keys(root.workspace?.recoveredRecipe || ({})).length > 0
                color: root.workspace?.recoveredRecipe?.available ? S.mint : S.sub
                text: root.workspace?.recoveredRecipe?.available
                    ? "已读取惰性配方，未执行 · SHA-256 " +
                        String(root.workspace?.recoveredRecipe?.source_sha256 || "").slice(0, 16)
                    : String(root.workspace?.recoveredRecipe?.message || root.workspace?.statusText || "未读取配方")
            }
            TextArea {
                id: sourceEditor
                objectName: "trial.faust.source"
                width: form.width; height: Math.max(104, 118 * root.densityScale)
                text: root.faustSource
                selectByMouse: true; wrapMode: TextEdit.WrapAnywhere
                font.family: S.mono; font.pixelSize: 12
                color: S.ink; placeholderText: "输入受限 Faust 源码"
                background: Rectangle { color: S.recess; border.color: sourceEditor.activeFocus ? S.amber : S.line; radius: 4 }
                onTextChanged: {
                    if (root.faustSource !== text) {
                        root.faustSource = text
                        root.authorizationChecked = false
                    }
                    if (root.verifiedSource !== text) root.invalidateFaustInput()
                }
            }
            CheckBox {
                id: faustAuthorization
                objectName: "trial.faust.authorize"
                width: form.width; height: Math.max(38, 34 * root.densityScale)
                checked: root.authorizationChecked
                onToggled: root.authorizationChecked = checked
                enabled: !root.workspace?.busy
                text: "我明确授权本次在隔离环境运行 Faust"
                font.family: S.face; font.pixelSize: 13
                palette.text: S.ink
                palette.windowText: S.ink
                palette.buttonText: S.ink
                Accessible.name: text
                Accessible.description: "运行 Faust 前必须明确勾选；仅对本次隔离验证授权。"
            }
            Row {
                width: form.width; spacing: 7
                TrialPad {
                    objectName: "trial.faust.run"
                    width: parent.width - cancelFaust.width - 7; height: Math.max(30, 32 * root.densityScale)
                    label: root.workspace?.busy ? "验证处理中…" : root.verifiedCurrent && root.parameterDirty
                        ? "重新运行并验证参数" : "运行并验证 Faust"
                    icon: "play"; accent: S.amber
                    enabled: root.trialBranch && !root.workspace?.busy && !!root.faustTrackId && !!root.faustClipId &&
                        !!root.faustSource.trim() && root.authorizationChecked
                    hint: "每次运行都需要本次明确授权；编译失败、非有限输出或状态往返不匹配均不能展示参数/打印"
                    onClicked: root.runFaust()
                }
                TrialPad {
                    id: cancelFaust
                    objectName: "trial.cancel"
                    width: Math.max(98, 110 * root.densityScale); height: Math.max(30, 32 * root.densityScale)
                    label: root.workspace?.committing ? "提交中…" :
                        root.workspace?.busy ? "取消" : "丢弃结果"; icon: "close"; flat: true
                    visible: !!root.workspace?.activeJobId
                    enabled: !!root.workspace?.activeJobId && !root.workspace?.committing
                    hint: "取消正在进行的任务，或丢弃尚未打印的单次准备结果"
                    onClicked: root.workspace?.cancel(String(root.workspace?.activeJobId || ""))
                }
            }
            NoteText {
                objectName: "trial.faust.status"
                color: root.workspace?.errorText ? S.red : S.sub
                text: root.workspace?.errorText || root.workspace?.statusText || "尚未运行；仅在显式点击并授权后开始"
            }
            NoteText {
                objectName: "trial.faust.run-count"
                text: "本 Studio 会话接受的 Faust 验证请求：" +
                    String(Number(root.workspace?.faustWorkerRuns || 0)) +
                    " 次（非编译次数；状态往返可能调用两次沙盒处理；重开工程不增加）"
            }
            Rectangle {
                objectName: "trial.faust.verified.parameters"
                visible: root.verifiedCurrent
                width: form.width; height: parameterColumn.implicitHeight + 12; radius: 4
                color: "#202d28"; border.color: S.mint
                Column {
                    id: parameterColumn
                    x: 7; y: 5; width: parent.width - 14; spacing: 3
                    Ink {
                        width: parent.width; height: 22; color: S.mint; font.weight: Font.DemiBold
                        text: "已验证参数  ·  " + (root.parameterDirty ? "参数已改，需重新验证" : "状态往返通过")
                    }
                    Repeater {
                        model: root.faustParameters
                        delegate: Row {
                            id: parameterRow
                            required property var modelData
                            width: parameterColumn.width; height: Math.max(28, 31 * root.densityScale); spacing: 6
                            readonly property string parameterId: String(modelData.id)
                            Ink {
                                width: 96; height: parent.height; color: S.ink; font.family: S.mono
                                text: parameterRow.parameterId; elide: Text.ElideRight
                            }
                            Slider {
                                objectName: "trial.faust.parameter:" + parameterRow.parameterId
                                width: parent.width - 154; height: parent.height
                                from: Number(parameterRow.modelData.minimum); to: Number(parameterRow.modelData.maximum)
                                stepSize: Math.max(Number(parameterRow.modelData.step), 0.000001)
                                value: Object.prototype.hasOwnProperty.call(root.parameterValues, parameterRow.parameterId)
                                    ? Number(root.parameterValues[parameterRow.parameterId]) : Number(parameterRow.modelData.value)
                                onMoved: root.updateParameter(parameterRow.parameterId, value)
                            }
                            Ink {
                                width: 48; height: parent.height; color: S.sub; font.family: S.mono
                                text: Number(Object.prototype.hasOwnProperty.call(root.parameterValues, parameterRow.parameterId)
                                    ? root.parameterValues[parameterRow.parameterId] : parameterRow.modelData.value).toFixed(3)
                            }
                        }
                    }
                    Ink {
                        objectName: "trial.faust.verified.readback"
                        width: parent.width; height: Math.max(26, 25 * root.densityScale)
                        color: S.sub; font.pixelSize: 10
                        text: "SHA-256 " + String(root.workspace?.faustReport?.source_sha256 || "—").slice(0, 16) +
                            "  ·  Faust " + String(root.workspace?.faustReport?.faust_version || "—") +
                            "  ·  状态往返已验证"
                        elide: Text.ElideRight
                    }
                    TrialPad {
                        objectName: "trial.faust.print"
                        width: parent.width; height: Math.max(30, 32 * root.densityScale)
                        label: "打印已验证结果到试验片段"; icon: "check"; accent: S.mint
                        enabled: root.trialBranch && root.verifiedCurrent && !root.parameterDirty && !root.workspace?.busy
                        hint: "只提交通过状态往返验证的结果到当前试验分支；原片段保留在撤销历史"
                        onClicked: root.workspace?.commitFaustTrial(String(root.workspace?.activeJobId || ""))
                    }
                }
            }
        }
    }
    Connections {
        target: root.workspace
        function onFaustReady(jobId, report) {
            if (String(jobId) !== root.pendingFaustJobId || !report.state_round_trip_verified) return
            root.verifiedJobId = String(jobId)
            root.verifiedSource = root.pendingFaustSource
            root.verifiedTrackId = root.pendingFaustTrackId
            root.verifiedClipId = root.pendingFaustClipId
            root.verifiedBranch = root.pendingFaustBranch
            root.verifiedHead = root.pendingFaustHead
            root.parameterValues = ({})
            root.parameterDirty = false
        }
        function onReferenceReady(jobId, report) {
            if (String(jobId) !== root.pendingReferenceJobId) return
            root.selectedProposalId = ""
            root.referenceResultContextKey = root.pendingReferenceSearchContextKey
            root.pendingReferenceJobId = ""
            root.pendingReferenceSearchContextKey = ""
        }
        function onJobFailed(jobId) {
            if (String(jobId) === root.pendingFaustJobId) root.clearFaustVerification()
            if (String(jobId) === root.pendingReferenceJobId) {
                root.pendingReferenceJobId = ""
                root.pendingReferenceSearchContextKey = ""
            }
        }
        function onJobCancelled(jobId) {
            if (String(jobId) === root.pendingFaustJobId) root.clearFaustVerification()
            if (String(jobId) === root.pendingReferenceJobId) {
                root.pendingReferenceJobId = ""
                root.pendingReferenceSearchContextKey = ""
            }
        }
    }
    Connections {
        target: root.studio
        function onProjectEpochChanged() {
            root.invalidateFaustInput()
            root.referenceClipId = ""
            root.candidateClipIds = []
            root.selectedProposalId = ""
            root.pendingReferenceJobId = ""
            root.pendingReferenceSearchContextKey = ""
            root.referenceResultContextKey = ""
            root.clearReferenceAlignmentInputs()
            root.faustTrackId = ""
            root.faustClipId = ""
            root.targetTrackId = ""
            root.faustSource = ""
        }
        function onRevisionChanged() {
            root.selectedProposalId = ""
            root.pendingReferenceJobId = ""
            root.pendingReferenceSearchContextKey = ""
            root.referenceResultContextKey = ""
            root.clearReferenceAlignmentInputs()
            root.clearFaustVerification()
        }
        function onProjectChanged() {
            if (!root.clipFor(root.referenceClipId)) root.referenceClipId = ""
            root.candidateClipIds = root.candidateClipIds.filter(id => !!root.clipFor(id))
            root.pendingReferenceJobId = ""
            root.pendingReferenceSearchContextKey = ""
            root.referenceResultContextKey = ""
            root.clearReferenceAlignmentInputs()
            if (!root.clipFor(root.faustClipId)) root.faustClipId = ""
            root.clearFaustVerification()
        }
    }
    onVisibleChanged: {
        if (!root.ancestorsVisible()) root.authorizationChecked = false
    }
    Connections {
        target: root.parent || null
        function onVisibleChanged() {
            if (!root.ancestorsVisible()) root.authorizationChecked = false
        }
    }
    Connections {
        target: root.parent?.parent || null
        function onVisibleChanged() {
            if (!root.ancestorsVisible()) root.authorizationChecked = false
        }
    }
    Component.onCompleted: {
        if (root.selectedReference) root.referenceClipId = root.selectedReference.id
    }
}
