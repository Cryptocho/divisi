pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import QtQuick.Dialogs
import QtQuick.Layouts
import "Style.js" as S

Flickable {
    id: root
    objectName: 'access.scope'
    required property var host
    required property var studio
    required property var branches
    required property bool panelActive
    required property real densityScale
    readonly property int gap: Math.round(12 * densityScale)
    readonly property bool split: width >= 810
    readonly property var names: branches.map(b => b.name)
    property int page: 0
    property var reads: []
    property var writes: []
    property var merges: []
    property var confirmation: null
    readonly property bool canWrite: writes.length > 0 || create.checked
    readonly property bool obsolete: reads.some(name => !names.includes(name))
    readonly property bool canRender: !!host?.renderAvailable
    readonly property bool canScript: !!host?.scriptAvailable
    readonly property var available: host?.capabilities || {}
    readonly property bool transport: !!available.localFileRefs || !!available.inlineMedia
    readonly property bool mediaSelected: audio.checked || image.checked
    readonly property var liveTrack: studio?.project?.tracks?.find(t => t.id === studio.selectedTrackId) || null
    readonly property string liveBranch: studio?.branchName || ''
    readonly property var liveDevices: liveTrack
        ? (liveTrack.device_ids || []).map(id => studio.project.devices.find(d => d.id === id)).filter(Boolean) : []
    readonly property var liveParameters: {
        const parameters = []
        const devices = liveDevices || []
        for (let deviceIndex = 0; deviceIndex < devices.length; ++deviceIndex) {
            const device = devices[deviceIndex]
            const catalog = studio.deviceCatalog ? studio.deviceCatalog[device.kind] : null
            if (!catalog) continue
            for (let specIndex = 0; specIndex < catalog.length; ++specIndex) {
                const spec = catalog[specIndex]
                if (spec.read_only || spec.readOnly) continue
                parameters.push({ address: device.id + '/' + spec.key, deviceId: device.id,
                                  parameterId: spec.key, deviceName: device.name || device.id,
                                  parameterName: spec.name || spec.key })
            }
        }
        return parameters
    }
    readonly property var liveParameterChoices: {
        const choices = [{ address: '', label: '不限定单一设备参数' }]
        for (let index = 0; index < liveParameters.length; ++index) {
            const parameter = liveParameters[index]
            choices.push({ address: parameter.address,
                           label: parameter.deviceName + ' · ' + parameter.parameterName })
        }
        return choices
    }
    property string liveParameterAddress: ''
    property bool useLiveTimeRange: false
    property var liveOperations: []
    readonly property var liveTimeRange: {
        if (studio?.loopEnabled) {
            const start = musicalTime(studio.loopStartQuarterNotes)
            const end = musicalTime(studio.loopEndQuarterNotes)
            return start && end && start.numerator >= 0 && qnValue(end) > qnValue(start)
                ? { startQn: start, endQn: end, source: '活动循环' } : null
        }
        const clip = studio?.project?.clips?.find(c =>
            c.id === studio.selectedClipId && c.track_id === liveTrack?.id)
        if (!clip) return null
        const start = musicalTime(clip.start)
        const length = musicalTime(clip.length)
        if (!start || !length || start.numerator < 0 || qnValue(length) <= 0) return null
        const end = addMusicalTime(start, length)
        return end ? { startQn: start, endQn: end, source: '当前片段' } : null
    }
    readonly property bool liveSelectionStale: {
        const selected = confirmation?.liveEditScope
        if (!selected) return false
        const parameter = liveParameters.find(p => p.address === liveParameterAddress)
        const range = useLiveTimeRange ? liveTimeRange : null
        return selected.branch !== liveBranch || selected.trackId !== liveTrack?.id ||
            selected.deviceId !== (parameter?.deviceId || undefined) ||
            selected.parameterId !== (parameter?.parameterId || undefined) ||
            selected.startQn?.numerator !== (range?.startQn?.numerator) ||
            selected.startQn?.denominator !== (range?.startQn?.denominator) ||
            selected.endQn?.numerator !== (range?.endQn?.numerator) ||
            selected.endQn?.denominator !== (range?.endQn?.denominator)
    }
    readonly property string problem: {
        if (!host?.running) return '请先开启本机服务'
        if (!identity.text.trim()) return '请填写客户端标识'
        if (identity.text !== identity.text.trim() || unsafe(identity.text)) return '标识不能有首尾空格或控制字符'
        try {
            if (encodeURIComponent(identity.text).replace(/%../g, 'x').length > 128) return '标识不能超过 128 个 UTF-8 字节'
        } catch (error) { return '标识包含无效字符' }
        if (!reads.length) return '至少选一个可读取的分支'
        if (obsolete) return '分支已变更，请清空后重新选择'
        if ((observe.checked && !available.observe) || (monitor.checked && !available.sharedMonitor)
                || (audio.checked && !available.audio) || (image.checked && !available.image)
                || (refs.checked && !available.localFileRefs) || (chunks.checked && !available.inlineMedia))
            return '服务能力已变化，请清空后重新选择'
        if (mediaSelected && !refs.checked && !chunks.checked) return '请指定媒体交付方式'
        if (render.checked && (!canRender || !validPath(directory.text))) return '请指定已存在的绝对导出目录'
        if (execute.checked && (!canScript || !canWrite)) return '执行脚本需要可写分支和隔离环境'
        if (liveEdit.checked) {
            if (!liveBranch || !names.includes(liveBranch)) return '当前工程分支已变更，请重新选择'
            if (!reads.includes(liveBranch)) return '现场编辑分支必须同时加入可读范围'
            if (!liveTrack?.id) return '请先在工程中选择一条有效轨道'
            if (!liveOperations.length) return '至少勾选一种明确允许的现场操作'
            if (writes.length || create.checked || rewind.checked || merges.length || render.checked || execute.checked)
                return '现场范围不能与通用写入、候选创建/回退、合并、导出或脚本权限混用'
            if (liveBranch === 'main' && !liveMainWrite.checked) return '对 main 的现场写入需另行勾选高风险选项'
            if (liveBranch !== 'main' && liveMainWrite.checked) return '仅 main 可使用高风险主线写入选项'
            if (liveParameterAddress && !hasLiveParameter(liveParameterAddress))
                return '所选设备参数已不属于当前轨道'
            if (liveOperations.includes('track.notes') && liveParameterAddress)
                return '轨道音符编辑不能与单一设备参数范围混用'
            if (useLiveTimeRange && liveOperations.includes('parameter.set'))
                return '限时授权不能包含无时间边界的基础参数设置'
            if (useLiveTimeRange && !liveTimeRange) return '当前没有有效的活动循环或片段范围'
        }
        if (confirmation?.liveEditScope && liveSelectionStale) return '工程分支/选择在核对后已变化，请返回重新核对'
        if (!validPath(destination.text) || destination.text.endsWith('/')) return '请指定新授权文件的绝对路径'
        return ''
    }
    clip: true
    contentWidth: width
    contentHeight: (confirmation ? review.height : form.height) + 2 * gap
    boundsBehavior: Flickable.StopAtBounds
    ScrollBar.vertical: ScrollBar {}
    Keys.onEscapePressed: if (confirmation) back()
    Keys.onDownPressed: contentY = Math.max(0, Math.min(contentHeight - height, contentY + 42))
    Keys.onUpPressed: contentY = Math.max(0, contentY - 42)

    function qnValue(time) { return Number(time.numerator) / Number(time.denominator) }
    function musicalTime(value) {
        if (value && typeof value === 'object') {
            const numerator = Number(value.numerator)
            const denominator = Number(value.denominator)
            if (Number.isSafeInteger(numerator) && Number.isSafeInteger(denominator) && denominator > 0)
                return { numerator: numerator, denominator: denominator }
            return null
        }
        if (typeof value !== 'number' || !Number.isFinite(value)) return null
        const text = String(value)
        const match = /^(-?)(\d+)(?:\.(\d+))?$/.exec(text)
        if (!match || (match[3] || '').length > 9) return null
        const denominator = Math.pow(10, (match[3] || '').length)
        const numerator = Number((match[1] || '') + match[2] + (match[3] || ''))
        if (!Number.isSafeInteger(numerator) || !Number.isSafeInteger(denominator)) return null
        return reduceMusicalTime({ numerator: numerator, denominator: denominator })
    }
    function reduceMusicalTime(value) {
        let numerator = Number(value.numerator)
        let denominator = Number(value.denominator)
        if (!Number.isSafeInteger(numerator) || !Number.isSafeInteger(denominator) || denominator <= 0)
            return null
        let a = Math.abs(numerator), b = denominator
        while (b) { const remainder = a % b; a = b; b = remainder }
        const divisor = a || 1
        numerator /= divisor; denominator /= divisor
        return { numerator: numerator, denominator: denominator }
    }
    function addMusicalTime(left, right) {
        return reduceMusicalTime({ numerator: left.numerator * right.denominator +
                                   right.numerator * left.denominator,
                                   denominator: left.denominator * right.denominator })
    }
    function formatMusicalTime(value) {
        if (!value) return ''
        return (qnValue(value).toFixed(6).replace(/\.?0+$/, '') || '0')
    }
    function liveScopeLabel(scope) {
        if (!scope) return ''
        const operations = (scope.operations || []).map(name => ({
            'parameter.set': '设置设备参数（parameter.set）',
            'automation.points': '编辑自动化点（automation.points）',
            'track.notes': '编辑本轨音符（track.notes）'
        }[name] || '未识别操作'))
        let label = scope.branch + ' · 轨道 ' + scope.trackId
        if (scope.deviceId && scope.parameterId)
            label += ' · 参数 ' + scope.deviceId + '/' + scope.parameterId
        if (scope.startQn && scope.endQn)
            label += ' · QN [' + formatMusicalTime(scope.startQn) + ', ' +
                formatMusicalTime(scope.endQn) + ')'
        label += ' · ' + operations.join('、')
        if (scope.mainWriteOptIn) label += ' · 明确授权 main 现场写入'
        return label
    }
    function dismissSensitiveConfirmation() {
        closeDialogs()
        confirmation = null
        if (mainConfirm) mainConfirm.checked = false
        destination.text = ''
        directory.text = ''
    }
    function resetAuthority() {
        clearDraft()
    }
    function invalidateReview() {
        if (confirmation) dismissSensitiveConfirmation()
    }
    function issueScope() {
        if (!confirmation) return null
        const result = Object.assign({}, confirmation)
        if (result.liveEditScope) {
            result.liveEditScope = Object.assign({}, result.liveEditScope, {
                confirmedMainWrite: result.liveEditScope.mainWriteOptIn && mainConfirm.checked === true
            })
        }
        return result
    }
    function unsafe(value) { return /[\u0000-\u001f\u007f-\u009f\u2028-\u202e\u2066-\u2069]/.test(value) }
    function validPath(value) {
        return value.startsWith('/') && !unsafe(value) && !value.split('/').some(part => part === '.' || part === '..')
    }
    function localPath(url) {
        const value = url.toString()
        try { return value.startsWith('file:///') ? decodeURIComponent(value.slice(7)) : '' }
        catch (error) { return '' }
    }
    function reveal(item) {
        const y = item.mapToItem(contentItem, 0, 0).y
        if (y < contentY) contentY = Math.max(0, y - gap)
        else if (y + item.height > contentY + height)
            contentY = Math.max(0, Math.min(contentHeight - height, y + item.height + gap - height))
    }
    function toggle(list, name) { return list.includes(name) ? list.filter(n => n !== name) : list.concat(name) }
    function setLiveOperation(name, selected) {
        const alreadySelected = liveOperations.includes(name)
        if (selected === alreadySelected) return
        liveOperations = selected ? liveOperations.concat(name) :
            liveOperations.filter(operation => operation !== name)
    }
    function hasLiveParameter(address) {
        for (let index = 0; index < liveParameters.length; ++index) {
            if (liveParameters[index].address === address) return true
        }
        return false
    }
    function liveParameterChoiceIndex() {
        for (let index = 0; index < liveParameterChoices.length; ++index) {
            if (liveParameterChoices[index].address === liveParameterAddress) return index
        }
        return 0
    }
    function selectRead(name) {
        reads = toggle(reads, name)
        if (!reads.includes(name)) {
            writes = writes.filter(n => n !== name)
            merges = merges.filter(n => n !== name)
        }
    }
    function back() {
        confirmation = null
        mainConfirm.checked = false
        contentY = 0
    }
    function clearDraft() {
        closeDialogs()
        back()
        reads = []; writes = []; merges = []; page = 0
        identity.text = destination.text = directory.text = ''
        liveEdit.checked = liveMainWrite.checked = false
        liveParameterSet.checked = liveAutomationPoints.checked = liveTrackNotes.checked = false
        useRange.checked = false
        liveParameterAddress = ''; useLiveTimeRange = false; liveOperations = []
        render.checked = execute.checked = false
        create.checked = rewind.checked = observe.checked = monitor.checked = false
        audio.checked = image.checked = refs.checked = chunks.checked = false
    }
    function reviewDraft() {
        if (problem || host.busy || !panelActive) return
        const scope = { clientIdentity: identity.text,
                         readableBranches: reads.slice(),
                         writableBranches: liveEdit.checked ? [] : writes.slice(),
                         mergeTargets: liveEdit.checked ? [] : merges.slice(),
                         createBranch: create.checked, rewind: rewind.checked, observe: observe.checked,
                         sharedMonitor: monitor.checked, media: { audio: audio.checked, image: image.checked,
                             structuredData: true, localFileRefs: refs.checked, inlineMedia: chunks.checked } }
        if (liveEdit.checked) {
            const selectedParameter = liveParameters.find(p => p.address === liveParameterAddress)
            const range = useLiveTimeRange ? liveTimeRange : null
            scope.liveEditScope = {
                branch: liveBranch, trackId: liveTrack.id, operations: liveOperations.slice(),
                mainWriteOptIn: liveMainWrite.checked, confirmedMainWrite: false
            }
            if (selectedParameter) {
                scope.liveEditScope.deviceId = selectedParameter.deviceId
                scope.liveEditScope.parameterId = selectedParameter.parameterId
            }
            if (range) {
                scope.liveEditScope.startQn = range.startQn
                scope.liveEditScope.endQn = range.endQn
            }
        }
        if (canRender && render.checked) scope.exportDirectory = directory.text
        if (canScript && execute.checked) scope.execute = true
        mainConfirm.checked = false
        confirmation = scope
        contentY = 0
        forceActiveFocus()
    }
    function capabilities() {
        const c = confirmation
        if (!c) return ''
        const list = ['结构化数据']
        if (c.liveEditScope) list.push('现场限定：' + liveScopeLabel(c.liveEditScope))
        if (c.createBranch) list.push('新建并写入私有候选')
        if (c.rewind) list.push('从旧版创建候选')
        if (c.observe) list.push('观测分析')
        if (c.media.audio) list.push('传出音频')
        if (c.media.image) list.push('传出图像')
        if (c.media.localFileRefs) list.push('本机媒体引用')
        if (c.media.inlineMedia) list.push('内联媒体分块')
        if (c.sharedMonitor) list.push('共享监听事件与关注位置')
        if (c.execute) list.push('隔离执行脚本')
        return list.join('、')
    }
    onCanWriteChanged: if (!canWrite) execute.checked = false
    onMediaSelectedChanged: if (!mediaSelected) refs.checked = chunks.checked = false
    onCanRenderChanged: if (!canRender && render.checked) { back(); render.checked = false }
    onCanScriptChanged: if (!canScript && execute.checked) { back(); execute.checked = false }
    onNamesChanged: if (page * 6 >= names.length) page = 0
    function closeDialogs() { saveDialog.close(); exportDialog.close() }
    onVisibleChanged: if (!visible) dismissSensitiveConfirmation()
    onPanelActiveChanged: if (!panelActive) dismissSensitiveConfirmation()
    Component.onDestruction: closeDialogs()
    Connections {
        target: root.host ?? null
        function onAuthorityEpochChanged() { root.resetAuthority() }
        function onGrantIssued(id) { root.resetAuthority() }
        function onDraftDiscarded() { root.resetAuthority() }
    }
    Connections {
        target: root.studio ?? null
        function onProjectEpochChanged() { root.resetAuthority() }
        function onProjectChanged() { root.invalidateReview() }
        function onSelectionChanged() { root.invalidateReview() }
        function onRevisionChanged() { root.invalidateReview() }
        function onLoopChanged() { root.invalidateReview() }
    }
    FileDialog {
        id: saveDialog
        objectName: 'access.fileDialog'
        title: '在工程外的私有目录中新建授权文件'
        fileMode: FileDialog.SaveFile
        options: FileDialog.DontConfirmOverwrite
        onAccepted: if (root.panelActive && root.visible && !root.confirmation)
            destination.text = root.localPath(selectedFile)
    }
    FolderDialog {
        id: exportDialog
        objectName: 'access.exportDialog'
        title: '仅允许客户端在此目录导出'
        onAccepted: if (root.panelActive && root.visible && !root.confirmation && render.checked)
            directory.text = root.localPath(selectedFolder)
    }

    component Action: Pad {
        opacity: enabled ? 1 : 0.66
        onActiveFocusChanged: if (activeFocus) root.reveal(this)
    }
    component Option: Action {
        property bool risky: false
        icon: checked ? 'check' : 'plus'
        accent: risky ? S.amber : S.lilac
        Accessible.role: Accessible.CheckBox
        Accessible.checked: checked
        onClicked: checked = !checked
    }
    component Note: Ink {
        Layout.fillWidth: true
        color: S.sub; font.pixelSize: 12; wrapMode: Text.Wrap
    }
    component Field: TextInput {
        id: input
        required property string prompt
        Layout.fillWidth: true; Layout.minimumWidth: 100; Layout.preferredWidth: 140
        Layout.preferredHeight: 30
        color: S.ink; font.family: S.face; font.pixelSize: 13
        selectionColor: S.amber; selectedTextColor: S.edge
        clip: true; activeFocusOnTab: true; selectByMouse: true
        leftPadding: 8; rightPadding: 8
        verticalAlignment: TextInput.AlignVCenter
        Accessible.name: prompt
        onActiveFocusChanged: if (activeFocus) root.reveal(this)
        Rectangle {
            z: -1; anchors.fill: parent; radius: 3; color: S.recess
            border.color: input.activeFocus ? S.amber : S.line
        }
        Ink {
            visible: !input.text && !input.inputMethodComposing
            anchors.fill: parent; anchors.leftMargin: 8; anchors.rightMargin: 8
            text: input.prompt; color: S.dim; font.pixelSize: 12
        }
    }
    GridLayout {
        id: form
        x: root.gap; y: x; width: root.width - 2 * x
        columns: root.split ? 2 : 1
        columnSpacing: root.gap * 2; rowSpacing: root.gap
        uniformCellWidths: true
        visible: !root.confirmation
        enabled: !!root.host && !root.host.busy
        ColumnLayout {
            Layout.fillWidth: true; Layout.alignment: Qt.AlignTop
            spacing: root.gap * 0.6
            RowLayout {
                Ink { text: '新授权'; font.pixelSize: 15; font.weight: Font.DemiBold }
                Ink { Layout.fillWidth: true; text: '先选读取范围，再开放写入与合并'; color: S.sub; font.pixelSize: 12 }
                Action { objectName: 'access.clear'; label: '清空'; flat: true; onClicked: root.clearDraft() }
            }
            RowLayout {
                Ink { text: '客户端标识' }
                Field { id: identity; objectName: 'access.identity'; prompt: '与连接参数完全一致' }
            }
            Rectangle { Layout.fillWidth: true; implicitHeight: 1; color: S.line }
            RowLayout {
                Glyph { icon: 'branch'; tint: S.lilac }
                Ink { Layout.fillWidth: true; text: '工程分支'; font.weight: Font.DemiBold }
                Action { visible: root.names.length > 6; objectName: 'access.previous'; icon: 'left'; hint: '上一页'; enabled: root.page > 0; onClicked: root.page-- }
                Ink { visible: root.names.length > 6; text: (root.page + 1) + ' / ' + Math.ceil(root.names.length / 6); numeric: true }
                Action { visible: root.names.length > 6; objectName: 'access.next'; icon: 'right'; hint: '下一页'; enabled: (root.page + 1) * 6 < root.names.length; onClicked: root.page++ }
            }
            Note { visible: !root.names.length; text: '没有可供授权的分支，请先打开工程。' }
            Repeater {
                model: root.names.slice(root.page * 6, root.page * 6 + 6)
                delegate: RowLayout {
                    id: branch
                    required property string modelData
                    readonly property bool read: root.reads.includes(modelData)
                    readonly property bool main: modelData === 'main'
                    Layout.fillWidth: true
                    spacing: 4
                    Ink {
                        Layout.fillWidth: true; Layout.minimumWidth: 70
                        text: branch.modelData; color: branch.read ? S.ink : S.sub
                        wrapMode: Text.WrapAnywhere
                    }
                    Action {
                        objectName: 'access.read:' + branch.modelData
                        label: '读取'; icon: checked ? 'check' : 'plus'; checked: branch.read; accent: S.lilac
                        hint: '读取此分支及其版本历史'
                        onClicked: root.selectRead(branch.modelData)
                    }
                    Item { visible: branch.main; Layout.preferredWidth: writeButton.implicitWidth }
                    Action {
                        id: writeButton
                        visible: !branch.main
                        objectName: 'access.write:' + branch.modelData
                        label: '写入'; icon: checked ? 'check' : 'plus'; checked: root.writes.includes(branch.modelData)
                        enabled: branch.read && !branch.main
                        hint: '允许直接编辑并提交到此分支'
                        onClicked: root.writes = root.toggle(root.writes, branch.modelData)
                    }
                    Action {
                        objectName: 'access.merge:' + branch.modelData
                        label: '合入此处'; icon: checked ? 'check' : 'plus'; checked: root.merges.includes(branch.modelData)
                        enabled: branch.read
                        hint: '允许将其他可读分支的变更合入此分支'
                        onClicked: root.merges = root.toggle(root.merges, branch.modelData)
                    }
                }
            }
            Note { visible: root.merges.includes('main'); text: '允许合入主线会直接改变 main。'; color: S.amber }
            RowLayout {
                Option {
                    id: create
                    objectName: 'access.create'; label: '创建并写入私有候选'
                    onCheckedChanged: if (!checked) rewind.checked = false
                }
                Option { id: rewind; objectName: 'access.rewind'; label: '从旧版创建候选'; enabled: create.checked; risky: true }
            }
        }
        ColumnLayout {
            Layout.fillWidth: true; Layout.alignment: Qt.AlignTop
            spacing: root.gap * 0.6
            Ink { text: '独立权限'; font.pixelSize: 15; font.weight: Font.DemiBold; Layout.preferredHeight: 28 }
            RowLayout {
                Option {
                    id: observe
                    objectName: 'access.observe'; label: '观测分析'
                    enabled: !!root.available.observe
                    onCheckedChanged: if (!checked) audio.checked = image.checked = false
                }
                Option {
                    id: monitor; objectName: 'access.monitor'; label: '共享监听事件'
                    enabled: !!root.available.sharedMonitor
                }
            }
            Note { text: '观测可只返回指标。共享监听允许接收事件、发布关注位置，不会接管播放。' }
            RowLayout {
                Option {
                    id: audio; objectName: 'access.audio'; label: '传出音频'; risky: true
                    enabled: observe.checked && !!root.available.audio && root.transport
                }
                Option {
                    id: image; objectName: 'access.image'; label: '传出图像'; risky: true
                    enabled: observe.checked && !!root.available.image && root.transport
                }
            }
            RowLayout {
                visible: root.mediaSelected
                Ink { text: '交付方式'; font.pixelSize: 12; color: S.sub }
                Option {
                    id: refs; objectName: 'access.refs'; label: '本机引用'; risky: true
                    visible: !!root.available.localFileRefs
                }
                Option {
                    id: chunks; objectName: 'access.inline'; label: '内联分块'; risky: true
                    visible: !!root.available.inlineMedia
                }
            }
            Note {
                visible: refs.checked
                text: '允许传送本机缓存文件的引用。请仅向可信客户端开放。'
                color: S.amber
            }
            RowLayout {
                visible: root.canRender || root.canScript
                Option {
                    id: render
                    objectName: 'access.render'; label: '指定目录导出'; risky: true
                    visible: root.canRender
                    onCheckedChanged: if (!checked) directory.text = ''
                }
                Option {
                    id: execute
                    objectName: 'access.execute'; label: '隔离执行脚本'; risky: true
                    visible: root.canScript; enabled: root.canWrite
                }
            }
            Note {
                visible: root.canScript && !root.canWrite
                text: '脚本需要写入权限，可选择仅在私有候选中试作。'
            }
            Note {
                visible: execute.checked
                color: S.amber
                text: '外部代码在隔离环境生成提案，不自动提交。仅向可信客户端开放。'
            }
            RowLayout {
                visible: render.checked
                Field { id: directory; objectName: 'access.exportDirectory'; prompt: '仅限已存在的导出目录' }
                Action { objectName: 'access.chooseDirectory'; icon: 'folder'; label: '选目录'; onClicked: exportDialog.open() }
            }
            Note {
                visible: render.checked
                text: '允许将音频或 MIDI 写入此目录，与媒体传出权限无关。'
                color: S.amber
            }
            Rectangle { Layout.fillWidth: true; implicitHeight: 1; color: S.line }
            Ink { text: '私有授权文件'; font.weight: Font.DemiBold }
            RowLayout {
                Field { id: destination; objectName: 'access.file'; prompt: '工程外的新文件路径' }
                Action { objectName: 'access.chooseFile'; icon: 'folder'; label: '选文件'; onClicked: saveDialog.open() }
            }
            Note { text: '仅新建，不覆盖。文件只限当前用户读写（0600），请勿随工程分享。' }
            RowLayout {
                Note { objectName: 'access.problem'; text: root.problem; color: root.obsolete ? S.red : S.sub }
                Action {
                    objectName: 'access.review'
                    label: '核对授权'; icon: 'right'; checked: true; solid: true
                    enabled: !root.problem
                    onClicked: root.reviewDraft()
                }
            }
        }
        ColumnLayout {
            Layout.fillWidth: true
            Layout.columnSpan: root.split ? 2 : 1
            spacing: root.gap * 0.55
            Rectangle {
                Layout.fillWidth: true
                implicitHeight: liveDetails.implicitHeight + 2 * root.gap
                color: '#24212a'
                radius: 4
                border.color: liveEdit.checked ? S.amber : S.line
                ColumnLayout {
                    id: liveDetails
                    x: root.gap; y: root.gap
                    width: parent.width - 2 * root.gap
                    spacing: root.gap * 0.55
                    RowLayout {
                        Option {
                            id: liveEdit
                            objectName: 'access.liveEdit'
                            label: '只授予受限现场编辑'
                            risky: true
                        }
                        Note {
                            text: '默认关闭。只允许所列操作命中这一条轨道；不授予整分支通用写入。'
                            color: liveEdit.checked ? S.amber : S.sub
                        }
                    }
                    RowLayout {
                        visible: liveEdit.checked
                        Ink { text: '目标'; color: S.sub }
                        Note {
                            objectName: 'access.live.target'
                            text: '分支 ' + (root.liveBranch || '未选择') + '　·　轨道 ' +
                                  (root.liveTrack ? (root.liveTrack.name || root.liveTrack.id) + ' [' + root.liveTrack.id + ']' : '请在工程中选择轨道')
                            color: root.liveTrack ? S.ink : S.red
                        }
                    }
                    RowLayout {
                        visible: liveEdit.checked
                        spacing: root.gap
                        Note { text: '明确允许'; color: S.sub }
                        Option {
                            id: liveParameterSet
                            objectName: 'access.live.op.parameterSet'
                            label: '设置参数'; hint: '仅允许 parameter.set'; checked: false
                            onCheckedChanged: root.setLiveOperation('parameter.set', checked)
                        }
                        Option {
                            id: liveAutomationPoints
                            objectName: 'access.live.op.automationPoints'
                            label: '编辑自动化点'; hint: '仅允许 automation.points'; checked: false
                            onCheckedChanged: root.setLiveOperation('automation.points', checked)
                        }
                        Option {
                            id: liveTrackNotes
                            objectName: 'access.live.op.trackNotes'
                            label: '编辑本轨音符'; hint: '仅允许 track.notes'; checked: false
                            onCheckedChanged: root.setLiveOperation('track.notes', checked)
                        }
                    }
                    RowLayout {
                        visible: liveEdit.checked
                        Note { text: '设备参数（可选）'; color: S.sub }
                        ComboBox {
                            objectName: 'access.live.parameter'
                            Layout.fillWidth: true
                            Layout.minimumWidth: 150
                            model: root.liveParameterChoices
                            textRole: 'label'
                            currentIndex: root.liveParameterChoiceIndex()
                            enabled: liveEdit.checked && root.liveParameters.length > 0
                            onActivated: index => {
                                const choice = root.liveParameterChoices[index]
                                root.liveParameterAddress = choice ? choice.address : ''
                            }
                        }
                    }
                    RowLayout {
                        visible: liveEdit.checked
                        Option {
                            id: useRange
                            objectName: 'access.live.range'
                            label: '限定 QN 时间范围'
                            checked: false
                            enabled: !!root.liveTimeRange
                            onCheckedChanged: root.useLiveTimeRange = checked
                        }
                        Note {
                            objectName: 'access.live.rangeSelection'
                            text: root.liveTimeRange
                                ? root.liveTimeRange.source + '　[' + root.formatMusicalTime(root.liveTimeRange.startQn) +
                                  ', ' + root.formatMusicalTime(root.liveTimeRange.endQn) + ') QN'
                                : '在工程中启用循环，或选择此轨道上的片段'
                            color: root.useLiveTimeRange ? S.amber : S.sub
                        }
                    }
                    RowLayout {
                        visible: liveEdit.checked && root.liveBranch === 'main'
                        Option {
                            id: liveMainWrite
                            objectName: 'access.live.mainWrite'
                            label: '允许现场写入 main'
                            risky: true
                            checked: false
                            enabled: liveEdit.checked
                        }
                        Note {
                            text: '高风险：仅限上方轨道/操作/范围。签发前还必须在核对页再次单独确认。'
                            color: S.amber
                        }
                    }
                    Note {
                        visible: liveEdit.checked
                        text: '现场授权绑定当前工程分支和已选轨道。范围限制可写的音乐内容及明确控制连线；既有发送、侧链和混响尾音仍会正常响。未选参数或时间范围时，仅在该轨道上按所选操作开放；此模式不提供合并、候选回退、导出、脚本或其他通用写权限。'
                        color: S.sub
                    }
                }
            }
        }
    }
    ColumnLayout {
        id: review
        x: root.gap; y: x; width: root.width - 2 * x
        visible: !!root.confirmation; enabled: !root.host?.busy
        spacing: root.gap
        Ink { text: '核对授权范围'; font.pixelSize: 15; font.weight: Font.DemiBold }
        Note { text: '客户端　' + identity.text; color: S.ink; font.pixelSize: 14 }
        Note { text: '读取　' + root.reads.join('、') + '\n写入　' + (root.writes.join('、') || '无') + '\n合入　' + (root.merges.join('、') || '无'); color: S.ink; font.pixelSize: 13 }
        Note { text: '能力　' + root.capabilities(); color: S.lilac; font.pixelSize: 13 }
        Rectangle {
            visible: !!root.confirmation?.liveEditScope?.mainWriteOptIn
            Layout.fillWidth: true
            implicitHeight: mainConfirmRow.implicitHeight + root.gap
            color: '#392c21'
            radius: 3
            RowLayout {
                id: mainConfirmRow
                x: root.gap / 2; y: root.gap / 2
                width: parent.width - root.gap
                Option {
                    id: mainConfirm
                    objectName: 'access.live.mainConfirm'
                    label: '我确认：仅按上述受限范围直接写入 main'
                    risky: true
                    enabled: !!root.confirmation?.liveEditScope?.mainWriteOptIn
                }
                Note {
                    text: '这不会开放其他轨道、参数、时间或通用主线写操作。'
                    color: S.amber
                }
            }
        }
        Note {
            visible: !!root.confirmation?.liveEditScope
            text: '授权内容已锁定到核对时的当前分支与轨道。工程选择或版本变化会取消本次核对。'
            color: S.amber
        }
        Note { visible: !!root.confirmation?.exportDirectory; text: '允许导出到　' + directory.text; color: S.amber }
        Note { visible: !!root.confirmation?.execute; text: '允许在隔离环境中执行客户端提供的脚本。'; color: S.amber }
        Note { text: '新建私有文件　' + destination.text }
        Note { text: '持有文件和标识的本机客户端可重复连接，直到撤销、停用或更换工程。'; color: S.amber }
        Note { text: root.problem; color: S.red; visible: !!text }
        RowLayout {
            Action { id: change; objectName: 'access.back'; label: '返回修改'; onClicked: root.back() }
            Action {
                objectName: 'access.issue'
                label: '签发并保存'; icon: 'save'; checked: true; solid: true
                enabled: root.panelActive && !!root.confirmation && !root.problem &&
                         (!root.confirmation.liveEditScope?.mainWriteOptIn || mainConfirm.checked)
                onClicked: if (enabled && root.panelActive && root.visible)
                    root.host.issue(root.issueScope(), destination.text)
        }
    }
}
}
