import QtQuick
import QtQuick.Shapes
import "Style.js" as S

Item {
    id: root
    required property string icon
    property color tint: S.sub
    implicitWidth: 18
    implicitHeight: width
    readonly property bool solid: ['logo', 'play', 'pause', 'stop', 'record', 'pointer', 'diamond'].includes(icon)
    Shape {
        width: 20; height: 20
        anchors.centerIn: parent
        scale: Math.min(root.width, root.height) / 20
        ShapePath {
            fillColor: root.solid ? root.tint : 'transparent'
            strokeColor: root.solid ? 'transparent' : root.tint
            strokeWidth: 1.65
            capStyle: ShapePath.RoundCap
            joinStyle: ShapePath.RoundJoin
            PathSvg {
                path: ({
                    logo: 'M1 5 L5 5 5 15 1 15 Z M7 2 L11 2 11 18 7 18 Z M13 2 L19 2 14 9 13 9 Z M13 11 L14 11 19 18 13 18 Z',
                    play: 'M5 2.5 L17 10 5 17.5 Z', pause: 'M4 3 H8 V17 H4 Z M12 3 H16 V17 H12 Z', stop: 'M4 4 H16 V16 H4 Z',
                    record: 'M10 3 A7 7 0 1 1 10 17 A7 7 0 1 1 10 3 Z',
                    metronome: 'M8 3 H12 L16 17 H4 Z M7 13 H13 M9 13 L16 4',
                    loop: 'M3 9 V7 Q3 5 5 5 H16 L13 2 M17 11 V13 Q17 15 15 15 H4 L7 18',
                    undo: 'M7 3 L3 7 7 11 M4 7 H12 C19 7 19 16 12 16 H9',
                    redo: 'M13 3 L17 7 13 11 M16 7 H8 C1 7 1 16 8 16 H11',
                    pointer: 'M3 2 L17 10 11 11 15 17 12 18 8 12 4 17 Z',
                    pen: 'M3 17 L4 13 14 3 17 6 7 16 Z M12 5 L15 8',
                    piano: 'M3 4 H10 M8 8 H17 M3 12 H7 M10 12 H14 M6 16 H17',
                    keys: 'M2 4 H18 V16 H2 Z M7 4 V16 M13 4 V16 M6 5 V10 H8 V5 M12 5 V10 H14 V5',
                    arrange: 'M2 4 H11 V7 H2 Z M7 10 H18 V13 H7 Z M2 16 H12',
                    mix: 'M4 3 V6 M4 12 V17 M10 3 V10 M10 16 V17 M16 3 V4 M16 10 V17 M2 7 H6 V10 H2 Z M8 11 H12 V14 H8 Z M14 5 H18 V8 H14 Z',
                    rack: 'M2 4 H18 V16 H2 Z M5 10 A2.5 2.5 0 1 1 10 10 A2.5 2.5 0 1 1 5 10 M13 8 H15 M13 12 H15',
                    browser: 'M2 3 H18 V17 H2 Z M8 4 V16 M4.5 7 H5.5 M4.5 10 H5.5',
                    wave: 'M2 9 V11 M5 6 V14 M8 2 V18 M11 7 V13 M14 4 V16 M17 8 V12',
                    route: 'M6 3 V12 Q6 14 8 14 H16 M14 3 V7 Q14 9 12 9 H6 M13 11 L16 14 13 17',
                    branch: 'M5 7 V13 M5 13 C5 7 15 13 15 7 M3 5 A2 2 0 1 1 7 5 A2 2 0 1 1 3 5 M13 5 A2 2 0 1 1 17 5 A2 2 0 1 1 13 5 M3 15 A2 2 0 1 1 7 15 A2 2 0 1 1 3 15',
                    search: 'M3 8 A5.5 5.5 0 1 1 14 8 A5.5 5.5 0 1 1 3 8 M13 12 L18 17',
                    plus: 'M4 10 H16 M10 4 V16', minus: 'M4 10 H16', close: 'M5 5 L15 15 M15 5 L5 15',
                    down: 'M5 8 L10 13 15 8', up: 'M5 12 L10 7 15 12', right: 'M8 5 L13 10 8 15', left: 'M12 5 L7 10 12 15',
                    go: 'M3 10 H16 M11 5 L16 10 11 15', copy: 'M7 6 H17 V17 H7 Z M3 13 V3 H13',
                    delete: 'M3 5 H17 M8 2 H12 M5 6 L6 17 H14 L15 6 M9 8 V14 M11 8 V14',
                    snap: 'M3 4 V11 A7 7 0 0 0 17 11 V4 H13 V11 A3 3 0 0 1 7 11 V4 Z M3 8 H7 M13 8 H17',
                    folder: 'M2 5 H8 L10 7 H18 V16 H2 Z', save: 'M3 3 H14 L17 6 V17 H3 Z M6 3 V8 H13 V3 M7 17 V12 H13 V17',
                    export: 'M3 12 V17 H17 V12 M10 13 V2 M5 7 L10 2 L15 7',
                    analyze: 'M2 15 H18 M3 12 V8 M6.5 12 V3 M10 12 V6 M13.5 12 V5 M17 12 V9',
                    studio: 'M2 4 H18 V14 H12 L8 18 V14 H2 Z M6 8 V10 M10 7 V11 M14 8 V10',
                    compare: 'M2 4 H8 V16 H2 Z M12 4 H18 V16 H12 Z M5 8 V12 M15 7 V13',
                    access: 'M4 9 H16 V17 H4 Z M6 9 V6 A4 4 0 0 1 14 6 V9 M10 12 V14',
                    check: 'M3 10 L8 15 17 5', menu: 'M3 5 H17 M3 10 H17 M3 15 H17',
                    diamond: 'M10 3 L17 10 10 17 3 10 Z', history: 'M2 4 V9 H7 M3 8 A7 7 0 1 1 5 15 M10 6 V10 L13 12',
                    scope: 'M2 10 H5 L8 3 12 17 15 10 H18', grid: 'M3 3 H17 V17 H3 Z M3 10 H17 M10 3 V17',
                    link: 'M8 6 L10 4 A4 4 0 1 1 16 10 L14 12 M6 8 L4 10 A4 4 0 1 0 10 16 L12 14 M7 13 L13 7'
                })[root.icon] || ''
            }
        }
    }
}
