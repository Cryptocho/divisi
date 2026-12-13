import QtQuick
import "Style.js" as S

Text {
    property bool numeric: false
    color: S.ink
    textFormat: Text.PlainText
    font.family: numeric ? S.mono : S.face
    font.pixelSize: 13
    font.weight: Font.Medium
    verticalAlignment: Text.AlignVCenter
    elide: Text.ElideRight
}
