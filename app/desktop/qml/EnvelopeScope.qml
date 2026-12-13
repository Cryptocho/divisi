import QtQuick
import "Style.js" as S

Rectangle {
    id: root
    required property var studio
    required property var device
    required property var track
    readonly property var routes: (studio.project.modulations || []).filter(m => m.source_device_id === device?.id)
    readonly property var sourceTrack: S.byId(studio.project.tracks,device?.sidechain_track_id) || track
    readonly property string stream: studio.revisionId + ':' + (device?.id || '')
    readonly property var level: {
        if (!visible) return null
        for (const m of routes) {
            const signal = studio.parameterReadouts[m.target.device_id + '/' + m.target.key]
            const value = S.sourceValue(signal?.source,device.id)
            if (Number.isFinite(value)) return value
        }
        return studio.parameterReadouts[device?.id + '/out']?.effective
    }
    signal navigate(string trackId,string deviceId)
    color: '#14181c'; radius: 4; border.color: S.edge
    onStreamChanged: if (trace) { trace.points = []; trace.requestPaint() }
    onVisibleChanged: if (!visible && trace) trace.points = []
    Ink {
        x: 11; height: 29; width: parent.width - 80; font.pixelSize: 12
        text: (root.device?.sidechain_track_id ? '侧链   ' : '输入   ') + S.title(root.sourceTrack?.name)
    }
    Ink {
        anchors.right: parent.right; anchors.rightMargin: 11; height: 29; numeric: true; color: S.mint
        text: Number.isFinite(root.level) ? root.level.toFixed(3) : '—'
    }
    Canvas {
        id: trace
        x: 10; y: 29; width: parent.width - 20; height: Math.max(0,parent.height - 59)
        property var points: []
        onPaint: {
            const c = getContext('2d')
            c.reset()
            c.fillStyle = '#2e343b'
            for (let i = 0; i < 4; ++i) {
                c.fillRect(Math.floor(width * i / 4), 0, 1, height)
                c.fillRect(0, Math.floor(height * i / 4), width, 1)
            }
            if (points.length < 2) return
            const end = points[points.length-1].ms
            c.strokeStyle = S.mint; c.lineWidth = 1.75; c.beginPath()
            for (const p of points) {
                const x = width * (1 - (end - p.ms) / 4000)
                const y = 1 + (height - 2) * (1 - S.clamp(p.value,0,1))
                c.lineTo(x,y)
            }
            c.stroke()
        }
        Timer {
            interval: 40; repeat: true
            running: root.visible && root.studio.playing && Number.isFinite(root.level)
            onTriggered: {
                const now = Date.now()
                trace.points.push({ms:now,value:root.level})
                while (trace.points.length && (trace.points[0].ms < now - 4000 || trace.points.length > 120)) trace.points.shift()
                trace.requestPaint()
            }
        }
        Ink {
            anchors.centerIn: parent; visible: !Number.isFinite(root.level)
            text: '暂无包络读数'; font.pixelSize: 12; color: S.dim
        }
    }
    Ink {
        x: 10; anchors.bottom: parent.bottom; width: parent.width - 20; height: 29
        text: root.routes.length ? '输出   →   ' + root.routes[0].target.device_id + '/' + root.routes[0].target.key : '没有输出连线'
        font.pixelSize: 11; color: root.routes.length ? S.mint : S.dim
        HoverHandler { enabled: !!root.routes.length; cursorShape: Qt.PointingHandCursor }
        TapHandler {
            enabled: !!root.routes.length
            onTapped: {
                const id = root.routes[0].target.device_id
                const host = root.studio.project.tracks.find(t => t.device_ids.includes(id))
                if (host) root.navigate(host.id,id)
            }
        }
    }
}
