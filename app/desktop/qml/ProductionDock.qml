pragma ComponentBehavior: Bound
import QtQuick
import "Style.js" as S

Item {
    id: root
    required property var studio
    required property var track
    required property var device
    required property var instance
    required property color accent
    required property string parameterKey
    required property string editor
    required property real densityScale
    required property real timeOrigin
    required property real startQN
    required property real pxPerQN
    required property real snap
    readonly property bool keyboardActive: editor === 'performance'
        && !!(performancePanelLoader.item as PerformancePanel)?.keyboardActive
    objectName: visible ? 'panel.' + editor : ''
    signal navigate(string trackId, string deviceId)
    signal viewportRequested(real start, real scale)
    signal importRequested(string kind)
    Loader {
        id: routingPanelLoader
        anchors.fill: parent
        visible: root.visible && root.editor === 'routing'
        active: false
        onVisibleChanged: if (visible) active = true
        Component.onCompleted: if (visible) active = true
        sourceComponent: routing
    }
    Loader {
        id: audioPanelLoader
        anchors.fill: parent
        visible: root.visible && root.editor === 'audio' && !!root.instance?.asset_id
        active: false
        onVisibleChanged: if (visible) active = true
        Component.onCompleted: if (visible) active = true
        sourceComponent: audio
    }
    Loader {
        id: importAudioLoader
        anchors.fill: parent
        visible: root.visible && root.editor === 'audio' && !root.instance?.asset_id
        active: false
        onVisibleChanged: if (visible) active = true
        Component.onCompleted: if (visible) active = true
        sourceComponent: importAudio
    }
    Loader {
        id: deliveryPanelLoader
        anchors.fill: parent
        visible: root.visible && root.editor === 'delivery'
        active: false
        onVisibleChanged: if (visible) active = true
        Component.onCompleted: if (visible) active = true
        sourceComponent: delivery
    }
    Loader {
        id: performancePanelLoader
        anchors.fill: parent
        visible: root.visible && root.editor === 'performance'
        active: false
        onVisibleChanged: if (visible) active = true
        Component.onCompleted: if (visible) active = true
        sourceComponent: performance
    }
    Loader {
        id: recordingPanelLoader
        anchors.fill: parent
        visible: root.visible && root.editor === 'recording'
        active: false
        onVisibleChanged: if (visible) active = true
        Component.onCompleted: if (visible) active = true
        sourceComponent: recording
    }

    clip: true
    enabled: visible
    AutomationPanel {
        visible: root.visible && root.editor === 'automation'
        enabled: visible
        anchors.fill: parent
        studio: root.studio; track: root.track; device: root.device; parameterKey: root.parameterKey
        accent: root.accent; densityScale: root.densityScale
        timeOrigin: root.timeOrigin; visibleStartQuarterNotes: root.startQN
        pixelsPerQuarter: root.pxPerQN; snapQuarterNotes: root.snap
        onViewportRequested: (start, scale) => root.viewportRequested(start, scale)
    }
    Component {
        id: routing
        RoutingPanel {
            studio: root.studio; track: root.track; device: root.device
            accent: root.accent; densityScale: root.densityScale
            onNavigate: (trackId, deviceId) => root.navigate(trackId, deviceId)
        }
    }
    Component {
        id: audio
        AudioEditor {
            studio: root.studio; track: root.track; audioClip: root.instance
            accent: root.accent; densityScale: root.densityScale
            timeOrigin: root.timeOrigin; visibleStartQuarterNotes: root.startQN
            pixelsPerQuarter: root.pxPerQN; snapQuarterNotes: root.snap
            onViewportRequested: (start, scale) => root.viewportRequested(start, scale)
        }
    }
    Component {
        id: importAudio
        Item {
            Column {
                anchors.centerIn: parent; spacing: 15
                Ink { anchors.horizontalCenter: parent.horizontalCenter; color: S.sub; text: '双击音频片段，或从文件导入' }
                Row {
                    spacing: 8
                    Pad { icon: 'wave'; label: '导入音频'; onClicked: root.importRequested('audio') }
                    Pad { icon: 'scope'; label: '导入参考曲'; onClicked: root.importRequested('reference') }
                }
            }
        }
    }
    Component {
        id: delivery
        DeliveryPanel {
            studio: root.studio; densityScale: root.densityScale
        }
    }
    Component {
        id: performance
        PerformancePanel {
            studio: root.studio; track: root.track; accent: root.accent; densityScale: root.densityScale
        }
    }
    Component {
        id: recording
        AudioRecordPanel {
            studio: root.studio; densityScale: root.densityScale; accent: root.accent
            panelSelected: recordingPanelLoader.visible
        }
    }
}
