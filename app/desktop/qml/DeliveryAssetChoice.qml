pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Layouts
import "Style.js" as S

Rectangle {
    id: root
    required property var studio
    property real densityScale: 1
    required property var modelData
    property string decision: ""
    property bool distribution: false
    property string scope: "snapshot"
    signal choiceChanged(string hash, string choice)

    readonly property string stableKey: modelData.validHash ? modelData.hash : (modelData.assetIds?.[0] || "unknown")
    color: S.light
    radius: 5 * densityScale
    border.color: decision === "exclude" ? S.lilac : decision === "include" ? S.mint : S.line
    implicitHeight: details.implicitHeight + 14 * densityScale

    RowLayout {
        id: details
        anchors.fill: parent
        anchors.margins: 7 * root.densityScale
        spacing: 10 * root.densityScale

        ColumnLayout {
            Layout.fillWidth: true
            spacing: 2 * root.densityScale
            Ink {
                Layout.fillWidth: true
                text: root.modelData.name || root.modelData.assetIds?.[0] || "未命名素材"
                color: S.ink
                font.weight: Font.DemiBold
                font.pixelSize: 13
                elide: Text.ElideRight
            }
            Ink {
                Layout.fillWidth: true
                text: root.modelData.validHash
                      ? "SHA-256  " + root.modelData.hash
                      : "无有效 SHA-256 · " + (root.modelData.assetIds?.[0] || "未命名引用")
                color: root.modelData.validHash ? S.mint : S.amber
                numeric: true
                font.pixelSize: 11
                elide: Text.ElideMiddle
            }
            Ink {
                Layout.fillWidth: true
                text: (root.scope === "snapshot" ? "项目绑定" : root.scope === "all" ? "分支/历史绑定" : "历史绑定") +
                      " · " + (root.modelData.names || []).join("；")
                color: S.sub
                font.pixelSize: 11
                wrapMode: Text.Wrap
            }
            Ink {
                Layout.fillWidth: true
                text: "素材 ID · " + (root.modelData.assetIds || []).join(" · ") +
                      "  ·  " + Number(root.modelData.referenceCount || 0) +
                      (root.scope === "snapshot" ? " 个范围内引用" : " 个历史引用")
                color: S.dim
                numeric: true
                font.pixelSize: 11
                wrapMode: Text.Wrap
            }
            Ink {
                Layout.fillWidth: true
                text: root.distribution && root.modelData.validHash && !root.decision
                      ? "待明确选择：纳入素材字节，或排除为仅引用。"
                      : String(root.modelData.reason || "")
                color: root.distribution && root.modelData.validHash && !root.decision ? S.amber : S.sub
                wrapMode: Text.Wrap
                font.pixelSize: 12
            }
        }

        RowLayout {
            visible: root.modelData.validHash && root.distribution
            spacing: 5 * root.densityScale
            Pad {
                objectName: "delivery.asset." + root.stableKey + ".include"
                label: "纳入字节"
                hint: "把此 SHA-256 对应的素材字节写入分发包"
                checked: root.decision === "include"
                solid: checked
                accent: S.mint
                pixels: 12
                Layout.preferredHeight: 28 * root.densityScale
                onClicked: root.choiceChanged(root.modelData.hash, "include")
            }
            Pad {
                objectName: "delivery.asset." + root.stableKey + ".exclude"
                label: "仅引用排除"
                hint: "不打包此 SHA-256 对应的字节；所有同哈希引用均保留为引用"
                checked: root.decision === "exclude"
                solid: checked
                accent: S.lilac
                pixels: 12
                Layout.preferredHeight: 28 * root.densityScale
                onClicked: root.choiceChanged(root.modelData.hash, "exclude")
            }
        }
        Ink {
            visible: root.modelData.validHash && !root.distribution
            text: "个人备份 · 纳入托管素材"
            color: S.mint
            font.pixelSize: 12
        }
        Ink {
            visible: !root.modelData.validHash
            text: "仅保留引用"
            color: S.amber
            font.pixelSize: 12
        }
    }
}
