pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import "Style.js" as S

Item {
    id: root
    required property var studio
    required property string automationId
    property real densityScale: 1
    required property real pointAt
    required property real value
    required property real minValue
    property string unit: ""
    property bool stepped: false
    required property real maxValue
    required property real timeOrigin
    required property real visibleStartQuarterNotes
    required property real pixelsPerQuarter
    required property real snapQuarterNotes
    required property real laneTop
    required property real laneHeight
    property bool logarithmic: false
    property bool selected: false
    property real previewAt: 0
    property real previewValue: 0
    property bool dragging: false
    property bool movedDuringDrag: false
    property real pressX: 0
    property real pressY: 0
    property string initialHead: ""
    property string initialBranch: ""

    signal selectedPoint()
    signal moved(real oldAt, real newAt, real newValue, string expectedHead, string branch, bool cancelled)

    readonly property real shownAt: dragging ? previewAt : pointAt
    readonly property real shownValue: dragging ? previewValue : value
    readonly property real fraction: {
        if (logarithmic && minValue > 0 && maxValue > minValue)
            return Math.max(0, Math.min(1, Math.log(Math.max(minValue, shownValue) / minValue) /
                Math.log(maxValue / minValue)))
        return Math.max(0, Math.min(1, (shownValue - minValue) / Math.max(0.000000001, maxValue - minValue)))
    }

    width: Math.max(12, Math.round(13 * densityScale))
    height: width
    x: timeOrigin + (shownAt - visibleStartQuarterNotes) * pixelsPerQuarter - width / 2
    y: laneTop + (1 - fraction) * laneHeight - height / 2
    z: dragging || selected ? 4 : 3
    activeFocusOnTab: true
    objectName: "automationPoint:" + String(pointAt)
    Accessible.role: Accessible.Slider
    Accessible.name: "自动化点 " + shownAt.toFixed(3) + " QN，" + S.fmt(shownValue, unit)

    function quantizeAt(qn) {
        const value = Math.max(0, Number(qn) || 0)
        const snapped = snapQuarterNotes > 0
            ? Math.round(value / snapQuarterNotes) * snapQuarterNotes : value
        return Math.max(0, Math.round(snapped * 960) / 960)
    }
    function valueAtY(y) {
        const f = Math.max(0, Math.min(1, 1 - (y - laneTop) / Math.max(1, laneHeight)))
        const value = logarithmic && minValue > 0
            ? minValue * Math.pow(maxValue / minValue, f)
            : minValue + (maxValue - minValue) * f
        return stepped ? Math.max(minValue, Math.min(maxValue, Math.round(value))) : value
    }
    function cancelDrag() {
        if (!dragging) return
        dragging = false
        movedDuringDrag = false
        moved(pointAt, pointAt, value, initialHead, initialBranch, true)
    }

    Keys.onEscapePressed: cancelDrag()
    Component.onDestruction: if (dragging) cancelDrag()

    Rectangle {
        anchors.fill: parent
        radius: width / 2
        color: root.dragging ? S.amber : root.selected ? S.ink : S.mint
        border.color: root.dragging || root.selected ? S.edge : S.panel
        border.width: 2
    }

    MouseArea {
        id: mouse
        anchors.fill: parent
        preventStealing: true
        hoverEnabled: true
        ToolTip.visible: containsMouse && !root.dragging
        ToolTip.delay: 500
        ToolTip.text: root.shownAt.toFixed(3) + " QN  ·  " + S.fmt(root.shownValue, root.unit) + "  ·  拖动编辑，Esc 取消"
        cursorShape: root.dragging ? Qt.ClosedHandCursor : Qt.OpenHandCursor
        onPressed: event => {
            root.forceActiveFocus(Qt.MouseFocusReason)
            root.selectedPoint()
            root.dragging = true
            root.movedDuringDrag = false
            root.previewAt = root.pointAt
            root.previewValue = root.value
            root.pressX = event.x
            root.pressY = event.y
            root.initialHead = root.studio.revisionId
            root.initialBranch = root.studio.branchName
            root.studio.beginEditGesture("automation.point", {
                automation_id: root.automationId,
                expected_head: root.initialHead,
                branch: root.initialBranch,
                unit: root.unit
            }, {at: root.pointAt, value: root.value})
        }
        onPositionChanged: event => {
            if (!root.dragging) return
            const p = mouse.mapToItem(root.parent, event.x, event.y)
            const rawAt = root.visibleStartQuarterNotes + (p.x - root.timeOrigin) / Math.max(0.000001, root.pixelsPerQuarter)
            const nextAt = root.quantizeAt(rawAt)
            const nextValue = Math.max(root.minValue, Math.min(root.maxValue, root.valueAtY(p.y)))
            root.previewAt = nextAt
            root.previewValue = nextValue
            root.studio.updateEditGesture({at: nextAt, value: nextValue})
            if (Math.abs(event.x - root.pressX) + Math.abs(event.y - root.pressY) > 1) root.movedDuringDrag = true
        }
        onReleased: {
            if (!root.dragging) return
            root.dragging = false
            if (root.movedDuringDrag)
                root.moved(root.pointAt, root.previewAt, root.previewValue, root.initialHead, root.initialBranch, false)
            else
                root.studio.cancelEditGesture()
            root.movedDuringDrag = false
        }
        onCanceled: root.cancelDrag()
    }
}
