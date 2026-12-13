import QtQuick
import QtQuick.Controls

Popup {
    id: root
    // Popup.Item lives on the unscaled window overlay, outside the dock it belongs to.
    readonly property var hostWindow: parent?.Window.window
    scale: hostWindow?.textScale ?? 1
    transformOrigin: Popup.TopLeft
}
