pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import "Style.js" as S

Flickable {
    id: root
    objectName: 'access.log'
    required property var host
    required property var studio
    required property real densityScale
    readonly property int gap: Math.round(12 * densityScale)
    readonly property bool blind: !!studio?.review?.blind
    readonly property var grants: {
        const current = host?.grants || []
        if (!blind) return current
        return current.map(grant => {
            if (!grant.liveEditScope) return grant
            const redacted = Object.assign({}, grant)
            delete redacted.liveEditScope
            redacted.permissions = (grant.permissions || []).filter(permission => permission !== 'writeMain')
            return redacted
        })
    }
    readonly property var events: {
        const current = (host?.activity || []).filter(event => event.epoch === host.epoch)
        if (!blind) return current
        return current.map(event => {
            if (!event.liveEditChange) return event
            const redacted = Object.assign({}, event)
            delete redacted.liveEditChange
            return redacted
        })
    }
    contentWidth: width; contentHeight: ledger.height + 2 * gap
    boundsBehavior: Flickable.StopAtBounds
    clip: true
    activeFocusOnTab: true
    ScrollBar.vertical: ScrollBar {}
    Keys.onDownPressed: contentY = Math.max(0, Math.min(contentHeight - height, contentY + 42))
    Keys.onUpPressed: contentY = Math.max(0, contentY - 42)

    function operation(row) {
        const steps = []
        if (row.sourceMethod && row.sourceMethod !== row.method) steps.push(row.sourceMethod + ' → ' + row.method)
        else steps.push(row.method)
        if (row.outcome === '成功') {
            switch (row.stage) {
            case 'jobAccepted': steps.push('受理'); break
            case 'jobStatus': steps.push('进度'); break
            case 'resultDelivered': steps.push('结果交付'); break
            }
        }
        if (row.outcome) steps.push(row.outcome)
        return steps.join('  ·  ')
    }
    function negotiated(row) {
        if (!row.structuredData) return ''
        const labels = ['结构化数据']
        if (row.observe) labels.push('观测')
        if (row.sharedMonitor) labels.push('共享监听事件')
        if (row.hasAudio) labels.push('音频')
        if (row.hasImage) labels.push('图像')
        if (row.localFileRefs) labels.push('本机引用')
        if (row.inlineMedia) labels.push('内联媒体')
        return '协商能力　' + labels.join('、') + (row.hasAudio ? '' : '  ·  未协商音频接收')
    }
    function delivery(row) {
        if (row.failed || row.stage === 'jobAccepted' || row.stage === 'jobStatus') return ''
        const labels = []
        if (row.metricsDelivered || row.audioDelivery === 'metrics_only' || row.imageDelivery === 'metrics_only')
            labels.push('基于指标')
        function media(state, name) {
            switch (state) {
            case 'generated_not_delivered': labels.push(name + '已生成，未传出'); break
            case 'local_reference_provided': labels.push('已提供' + name + '引用'); break
            case 'chunks_delivered': labels.push('已提供' + name + '分块'); break
            }
        }
        media(row.audioDelivery, '音频')
        media(row.imageDelivery, '图像')
        if (!row.heard && (row.audioDelivery === 'local_reference_provided' || row.audioDelivery === 'chunks_delivered'))
            labels.push('未确认听取')
        return labels.join('   ·   ')
    }
    function qnLabel(value) {
        if (!value || !Number.isFinite(Number(value.numerator)) ||
                !Number.isFinite(Number(value.denominator)) || Number(value.denominator) <= 0) return ''
        return (Number(value.numerator) / Number(value.denominator)).toFixed(6).replace(/\.?0+$/, '')
    }
    function operationLabels(operations) {
        return (operations || []).map(name => ({
            'parameter.set': '设置设备参数（parameter.set）',
            'automation.points': '编辑自动化点（automation.points）',
            'track.notes': '编辑本轨音符（track.notes）'
        }[name] || '未知操作')).join('、')
    }
    function liveScopeText(scope) {
        if (!scope || root.blind) return ''
        let text = scope.branch + ' · 轨道 ' + scope.trackId
        if (scope.deviceId && scope.parameterId)
            text += ' · 参数 ' + scope.deviceId + '/' + scope.parameterId
        if (scope.startQn && scope.endQn)
            text += ' · QN [' + qnLabel(scope.startQn) + ', ' + qnLabel(scope.endQn) + ')'
        text += ' · 允许：' + operationLabels(scope.operations)
        if (scope.mainWriteOptIn && scope.confirmedMainWrite) text += ' · 双重确认 main'
        return text
    }
    function liveChangeText(change) {
        if (!change || root.blind) return ''
        let text = change.branch + ' · 轨道 ' + change.trackId
        if (change.deviceId && change.parameterId)
            text += ' · ' + change.deviceId + '/' + change.parameterId
        if (change.startQn && change.endQn)
            text += ' · QN [' + qnLabel(change.startQn) + ', ' + qnLabel(change.endQn) + ')'
        if (change.revision) text += ' · 修订 ' + change.revision
        text += ' · ' + operationLabels(change.operations)
        return text
    }
    function capabilities(grant) {
        const permissions = grant.permissions || []
        const labels = []
        if (permissions.includes('createBranch')) labels.push('创建并写入私有候选')
        if (permissions.includes('rewind')) labels.push('从旧版创建候选')
        if (permissions.includes('observe')) labels.push('观测分析')
        if (grant.media?.audio) labels.push('音频')
        if (grant.media?.image) labels.push('图像')
        if (grant.media?.localFileRefs) labels.push('本机引用')
        if (grant.media?.inlineMedia) labels.push('内联媒体')
        if (grant.sharedMonitor) labels.push('共享监听事件与关注位置')
        if (permissions.includes('render')) labels.push('指定目录导出')
        if (permissions.includes('execute')) labels.push('执行脚本')
        if (!root.blind && permissions.includes('writeMain') && grant.liveEditScope)
            labels.push('受限现场写入 main')
        return labels.join('、')
    }
    component Detail: Ink {
        Layout.fillWidth: true
        wrapMode: Text.Wrap; font.pixelSize: 12; color: S.sub
    }
    component Rule: Rectangle {
        Layout.fillWidth: true; color: S.line; implicitHeight: 1
    }
    ColumnLayout {
        id: ledger
        x: root.gap; y: x; width: root.width - 2 * x
        spacing: root.gap * 0.65
        RowLayout {
            Layout.preferredHeight: 28
            Glyph { icon: 'link'; tint: S.lilac }
            Ink { text: '有效授权'; font.pixelSize: 15; font.weight: Font.DemiBold }
            Ink { text: root.grants.length; color: S.lilac; numeric: true }
        }
        Detail {
            visible: !root.grants.length
            text: '尚未签发授权。每个客户端可单独设置读取、写入和合并范围。'
        }
        Detail {
            visible: !!root.grants.length
            text: '撤销只停用这份授权并断开关联连接，不能收回已交付的内容。'
        }
        Repeater {
            model: root.grants
            delegate: Rectangle {
                id: grant
                required property var modelData
                objectName: 'access.grant:' + modelData.id
                Layout.fillWidth: true; implicitHeight: record.implicitHeight + 16
                color: S.recess; radius: 4
                ColumnLayout {
                    id: record
                    x: 9; y: 8; width: parent.width - 18
                    spacing: 4
                    RowLayout {
                        Detail { text: grant.modelData.clientIdentity; color: S.ink; font.pixelSize: 14 }
                        Pad {
                            objectName: 'access.revoke:' + grant.modelData.id
                            label: '撤销'; tint: S.red; accent: S.red
                            enabled: !!root.host?.running && !root.host.busy
                            onClicked: if (enabled && root.visible) root.host.revoke(grant.modelData.id)
                            onActiveFocusChanged: if (activeFocus) {
                                const y = mapToItem(root.contentItem, 0, 0).y
                                if (y < root.contentY || y + height > root.contentY + root.height)
                                    root.contentY = Math.max(0, Math.min(y - root.gap, root.contentHeight - root.height))
                            }
                        }
                    }
                    Detail { text: '可读　' + grant.modelData.readableBranches.join('、') }
                    Detail { visible: !!grant.modelData.writableBranches.length; text: '可写　' + grant.modelData.writableBranches.join('、'); color: S.amber }
                    Detail { visible: !!grant.modelData.mergeTargets.length; text: '可合入　' + grant.modelData.mergeTargets.join('、'); color: S.amber }
                    Detail {
                        objectName: 'access.grant.liveScope:' + grant.modelData.id
                        visible: !!grant.modelData.liveEditScope && !root.blind
                        text: '现场限定　' + root.liveScopeText(grant.modelData.liveEditScope)
                        color: S.amber
                    }
                    Detail { text: root.capabilities(grant.modelData); visible: !!text; color: S.lilac }
                }
            }
        }
        Rule { Layout.topMargin: root.gap * 0.5 }
        RowLayout {
            Layout.preferredHeight: 28
            Glyph { icon: 'history'; tint: S.sub }
            Ink { text: '本机活动'; font.pixelSize: 15; font.weight: Font.DemiBold }
        }
        Detail {
            objectName: 'access.hearingNotice'
            text: '仅记录请求摘要。提供音频不代表客户端已听取。'
        }
        Detail { visible: !root.events.length; text: '还没有客户端活动。'; color: S.dim }
        Repeater {
            // Keep delegates alive when the bounded activity window advances.
            model: root.events.length
            delegate: ColumnLayout {
                id: event
                required property int index
                // Only the host's public activity projection, never request bodies or file paths.
                readonly property string clientIdentity: root.events[index]?.clientIdentity ?? ''
                readonly property string method: root.events[index]?.method ?? ''
                readonly property string sourceMethod: root.events[index]?.sourceMethod ?? ''
                readonly property string stage: root.events[index]?.stage ?? ''
                readonly property string outcome: root.events[index]?.outcome ?? ''
                readonly property bool failed: outcome.startsWith('失败')
                readonly property real epoch: root.events[index]?.epoch ?? -1
                readonly property bool heard: root.events[index]?.heard === true
                readonly property bool hasAudio: !!root.events[index]?.capabilities?.audio
                readonly property bool hasImage: !!root.events[index]?.capabilities?.image
                readonly property bool structuredData: !!root.events[index]?.capabilities?.structuredData
                readonly property bool localFileRefs: !!root.events[index]?.capabilities?.localFileRefs
                readonly property bool inlineMedia: !!root.events[index]?.capabilities?.inlineMedia
                readonly property bool observe: !!root.events[index]?.capabilities?.observe
                readonly property bool sharedMonitor: !!root.events[index]?.capabilities?.sharedMonitor
                readonly property string audioDelivery: root.events[index]?.delivery?.audio ?? ''
                readonly property string imageDelivery: root.events[index]?.delivery?.image ?? ''
                readonly property bool metricsDelivered: (root.events[index]?.modalities ?? []).includes('metrics')
                readonly property string timestamp: root.events[index]?.time ?? ''
                readonly property var liveEditChange: root.events[index]?.liveEditChange ?? null
                objectName: 'access.event:' + index
                visible: epoch === root.host?.epoch
                Layout.fillWidth: true; spacing: 3
                Rule {}
                RowLayout {
                    Detail { text: event.clientIdentity; color: S.ink; font.pixelSize: 13 }
                    Ink {
                        text: event.timestamp
                        numeric: true; font.pixelSize: 12; color: S.sub
                    }
                }
                Detail {
                    objectName: 'access.operation:' + event.index
                    text: root.operation(event)
                    color: event.failed ? S.red : S.ink
                }
                Rectangle {
                    objectName: 'access.liveChange:' + event.index
                    visible: !!event.liveEditChange
                    Layout.fillWidth: true
                    implicitHeight: liveChangeDetail.implicitHeight + 8
                    color: '#342b20'; radius: 3; border.color: S.amber
                    Detail {
                        id: liveChangeDetail
                        objectName: 'access.liveChange.detail:' + event.index
                        anchors.fill: parent; anchors.margins: 4
                        text: '现场变更已发布　' + root.liveChangeText(event.liveEditChange)
                        color: S.amber; font.weight: Font.DemiBold
                    }
                }
                Detail {
                    objectName: 'access.negotiated:' + event.index
                    text: root.negotiated(event)
                    visible: !!text
                }
                Detail {
                    objectName: 'access.delivery:' + event.index
                    text: root.delivery(event)
                    visible: !!text; color: S.mint
                }
            }
        }
    }
}
