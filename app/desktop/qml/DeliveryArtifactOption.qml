pragma ComponentBehavior: Bound
import QtQuick

Pad {
    id: root
    required property var studio
    property real densityScale: 1
    property bool optionEnabled: true
    signal toggled(bool checked)

    enabled: optionEnabled
    flat: true
    solid: checked
    pixels: 12
    height: 28 * densityScale
    onClicked: root.toggled(!root.checked)
}
