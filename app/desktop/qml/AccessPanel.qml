pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import "Style.js" as S

Rectangle {
    id: root
    objectName: "access.panel"
    required property var studio
    required property bool panelActive
    property real densityScale: 1
    readonly property var host: studio?.access
    readonly property bool running: !!host?.running
    readonly property bool compact: width < 1030
    readonly property int gap: Math.round(10 * densityScale)
    readonly property string contextKey: JSON.stringify([
        String(studio?.project?.id || ""), Number(studio?.projectEpoch || 0),
        Number(host?.authorityEpoch || 0)
    ])
    readonly property string policy: host?.anonymousPolicy || ''
    readonly property bool anonymous: ['readOnlyMain', 'privateCandidates', 'legacyCandidates'].includes(policy)
    readonly property string policyText: {
        if (!host) return '本机服务不可用'
        if (policy === 'legacyCandidates')
            return '命令行兼容：同一用户无需授权也能读 main、写私有候选、观测和协商媒体。撤销授权不影响匿名权限。'
        if (policy === 'privateCandidates')
            return '同一用户可匿名读 main、写私有候选，不开放观测或媒体。撤销授权不影响匿名权限。'
        if (policy === 'readOnlyMain')
            return '同一用户可匿名只读 main，不传出媒体。撤销授权不影响匿名权限。'
        if (policy === 'grantsOnly') return '仅限本机当前用户   ·   只接受已授权的客户端'
        return '未报告匿名访问策略'
    }
    readonly property string support: {
        const c = host?.capabilities || {}
        const labels = []
        if (c.structuredData) labels.push('结构化数据')
        if (c.observe) labels.push('观测分析')
        if (c.audio) labels.push('音频')
        if (c.image) labels.push('图像')
        if (c.localFileRefs) labels.push('本机引用')
        if (c.inlineMedia) labels.push('内联分块')
        if (c.sharedMonitor) labels.push('共享监听事件')
        return labels.join('、')
    }
    property bool showLog: false
    property bool help: false
    onContextKeyChanged: { help = false; showLog = false }
    color: S.panel
    clip: true
    Connections {
        target: root.host ?? null
        function onGrantIssued(id) {
            root.help = false
            root.showLog = root.compact
            activity.contentY = 0
        }
        function onDraftDiscarded() { root.help = false; root.showLog = false }
    }

    ColumnLayout {
        anchors.fill: parent
        spacing: 0
        RowLayout {
            Layout.fillWidth: true
            Layout.margins: root.gap
            spacing: root.gap
            Glyph { icon: 'link'; tint: S.lilac }
            Ink { text: '本机接入'; font.pixelSize: 15; font.weight: Font.DemiBold }
            Rectangle {
                implicitWidth: 7; implicitHeight: 7; radius: 4
                color: root.running ? S.mint : S.dim
            }
            Ink {
                objectName: 'access.state'
                text: !root.host ? '不可用' : root.host.busy ? '处理中' : root.running ? '已开启' : '已关闭'
                color: root.running ? S.mint : S.sub
            }
            Pad {
                objectName: 'access.start'
                visible: !root.running
                enabled: !!root.host && !root.host.busy
                label: '开启服务'; checked: true; solid: true
                onClicked: if (enabled && visible) root.host.start()
            }
            Pad {
                objectName: 'access.stop'
                visible: root.running
                enabled: !root.host?.busy
                label: '停用并撤销全部'; tint: S.red
                onClicked: if (enabled && visible) root.host.stop()
            }
            Ink {
                Layout.fillWidth: true
                objectName: root.compact ? '' : 'access.policy'
                color: root.anonymous ? S.amber : S.sub
                font.pixelSize: 12; wrapMode: Text.Wrap
                text: root.compact ? '' : root.policyText
            }
            Pad {
                objectName: 'access.scopeTab'
                visible: root.compact
                label: '新授权'; checked: !root.showLog && !root.help; accent: S.lilac
                onClicked: { root.help = false; root.showLog = false }
            }
            Pad {
                objectName: 'access.activityTab'
                visible: root.compact
                label: '管理与活动'; checked: root.showLog && !root.help; accent: S.lilac
                onClicked: { root.help = false; root.showLog = true }
            }
            Pad {
                objectName: 'access.help'
                icon: root.help ? 'left' : 'go'
                label: root.help ? '返回' : '连接说明'; checked: root.help; accent: S.lilac
                onClicked: root.help = !root.help
            }
        }
        Ink {
            objectName: root.compact ? 'access.policy' : ''
            visible: root.compact
            Layout.fillWidth: true
            Layout.leftMargin: root.gap; Layout.rightMargin: root.gap
            bottomPadding: 4; font.pixelSize: 12; wrapMode: Text.Wrap
            text: root.policyText
            color: root.anonymous ? S.amber : S.sub
        }
        Rectangle { Layout.fillWidth: true; implicitHeight: 1; color: S.line }
        Ink {
            objectName: 'access.status'
            Layout.fillWidth: true
            Layout.leftMargin: root.gap; Layout.rightMargin: root.gap
            topPadding: 4; bottomPadding: 4
            font.pixelSize: 12
            wrapMode: Text.Wrap
            text: root.host?.errorText || root.host?.statusText || ''
            visible: !!text
            color: root.host?.errorText ? S.red : S.mint
        }
        RowLayout {
            visible: !root.help
            Layout.fillWidth: true; Layout.fillHeight: true
            spacing: 0
            AccessScope {
                visible: !root.compact || !root.showLog
                Layout.fillWidth: true; Layout.fillHeight: true
                host: root.host; branches: root.studio?.branches || []; studio: root.studio
                densityScale: root.densityScale
                panelActive: root.panelActive && !root.help && (!root.compact || !root.showLog)
            }
            Rectangle { visible: !root.compact; Layout.fillHeight: true; implicitWidth: 1; color: S.line }
            AccessActivity {
                id: activity
                visible: !root.compact || root.showLog
                Layout.fillHeight: true
                Layout.preferredWidth: root.compact ? root.width : Math.max(348, Math.round(root.width / 3))
                host: root.host; studio: root.studio; densityScale: root.densityScale
            }
        }
        Flickable {
            id: guide
            objectName: 'access.guide'
            visible: root.help
            Layout.fillWidth: true; Layout.fillHeight: true
            clip: true
            contentWidth: width; contentHeight: steps.height + 4 * root.gap
            boundsBehavior: Flickable.StopAtBounds
            ScrollBar.vertical: ScrollBar {}
            activeFocusOnTab: true
            Keys.onDownPressed: contentY = Math.max(0, Math.min(contentHeight - height, contentY + 42))
            Keys.onUpPressed: contentY = Math.max(0, contentY - 42)
            Keys.onEscapePressed: root.help = false
            function reveal(item) {
                const pos = item.mapToItem(contentItem, 0, 0).y
                if (pos < contentY || pos + item.height > contentY + height)
                    contentY = Math.max(0, Math.min(pos - root.gap, contentHeight - height))
            }
            Column {
                id: steps
                x: root.gap * 2; y: x
                width: Math.min(820, guide.width - 4 * x)
                spacing: root.gap
                Ink { text: '连接本机工程  /  MCP · CLI · Python'; font.pixelSize: 16; font.weight: Font.DemiBold }
                Row {
                    visible: !root.running && typeof root.host?.setAnonymousPolicy === 'function'
                    enabled: !root.host?.busy
                    spacing: 6
                    Ink { height: 28; text: '启动策略'; color: S.sub }
                    Repeater {
                        model: [{key:'grantsOnly', label:'仅授权客户端'},
                                {key:'readOnlyMain', label:'匿名只读 main'},
                                {key:'privateCandidates', label:'匿名私有候选'}]
                        delegate: Pad {
                            required property var modelData
                            objectName: 'access.policy.' + modelData.key
                            label: modelData.label; checked: root.policy === modelData.key
                            accent: modelData.key === 'grantsOnly' ? S.lilac : S.amber
                            onActiveFocusChanged: if (activeFocus) guide.reveal(this)
                            onClicked: if (visible && enabled) root.host.setAnonymousPolicy(modelData.key)
                        }
                    }
                }
                Ink {
                    objectName: 'access.support'
                    visible: root.running
                    width: parent.width; wrapMode: Text.Wrap; color: S.sub
                    text: '服务支持　' + (root.support || '未报告可用能力') + '。实际可用范围取决于授权及连接协商。'
                }
                Ink {
                    width: parent.width; wrapMode: Text.Wrap; color: S.sub
                    text: '开启服务后，将下方套接字地址传给客户端。地址只用于定位本机服务，不是授权凭据。'
                }
                Rectangle {
                    width: parent.width; height: 36; color: S.recess; radius: 3
                    border.color: socket.activeFocus ? S.amber : S.line
                    TextInput {
                        id: socket
                        objectName: 'access.socket'
                        anchors.fill: parent; anchors.margins: 7
                        readOnly: true; selectByMouse: true; activeFocusOnTab: root.running; clip: true
                        onActiveFocusChanged: if (activeFocus) guide.reveal(this)
                        verticalAlignment: TextInput.AlignVCenter
                        text: root.running ? root.host.socketPath : '尚未开启服务'
                        color: root.running ? S.mint : S.dim; font.family: S.mono; font.pixelSize: 13
                        selectionColor: S.amber; selectedTextColor: S.edge
                    }
                }
                Ink {
                    width: parent.width; wrapMode: Text.Wrap; color: S.sub
                    text: '在「新授权」填写客户端标识，勾选允许访问的分支和能力。将授权文件保存在工程外的私有目录，只交给指定客户端。'
                }
                Ink {
                    width: parent.width; wrapMode: Text.Wrap; color: S.sub
                    text: '完整构建（full）附带以下命令。将引号内的示例文字替换为实际值；客户端标识须与授权完全一致。'
                }
                Ink {
                    width: parent.width; wrapMode: Text.Wrap; color: S.lilac; font.family: S.mono
                    text: 'divisi-cli agent --socket "套接字地址" --client-identity "客户端标识" --grant-file "授权文件路径" shell'
                }
                Ink {
                    width: parent.width; wrapMode: Text.Wrap; color: S.lilac; font.family: S.mono
                    text: 'divisi-cli mcp --socket "套接字地址" --client-identity "客户端标识" --grant-file "授权文件路径"'
                }
                Ink {
                    width: parent.width; wrapMode: Text.Wrap; color: S.sub
                    text: '第一条命令打开交互式客户端，第二条启动 MCP 服务。Python SDK 可用 divisi.sdk.read_grant_file 读取授权文件。不要在命令行、聊天或工程里粘贴文件内容。'
                }
                Ink {
                    width: parent.width; wrapMode: Text.Wrap; color: S.amber
                    text: '断开连接不会撤销授权。撤销或停用后，请自行删除失效的授权文件。已传出的媒体和已完成的导出无法收回。'
                }
            }
        }
    }
}
