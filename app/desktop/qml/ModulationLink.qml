pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import "Style.js" as S

Rectangle {
    id: root
    required property var studio
    required property var modulation
    required property var sourceOptions
    required property var targetOptions
    property real densityScale: 1
    property var readout: ({})
    signal rejected(string message)
    signal inspectRequested(string deviceId)

    implicitHeight: Math.round(82 * densityScale)
    radius: 5
    color: S.light
    objectName: "modulationLink:" + modulation.id

    readonly property string sourceAddress: modulation.source_device_id + "/" + (modulation.source_port || "out")
    readonly property string targetAddress: (modulation.target?.device_id || "") + "/" + (modulation.target?.key || "")
    readonly property var targetSpec: targetOptions.find(item => item.value === targetAddress)
    readonly property string modulationUnit: ["octave", "exponential"].includes(modulation.mapping) ? "octave" : (targetSpec?.unit || "")
    readonly property var liveSource: {
        const sources = readout.source || []
        const port = modulation.source_port || "out"
        const exact = sources.find(item => item.source_device_id === modulation.source_device_id && item.source_port === port)
        if (exact) return exact
        const ports = sourceOptions.filter(item => item.deviceId === modulation.source_device_id)
        if (ports.length !== 1) return null
        return sources.find(item => item.source_device_id === modulation.source_device_id && item.source_port === undefined)
    }
    readonly property string liveText: {
        if (!liveSource || !Number.isFinite(Number(liveSource.value))) return "尚无此端口的实时观测"
        const raw = Number(liveSource.value)
        const input = modulation.bipolar ? raw * 2 - 1 : raw
        if (["octave", "exponential"].includes(modulation.mapping)) {
            const octaves = modulation.amount * input
            return "源 " + S.fmt(raw, "") + "  ·  " + S.fmt(octaves, "octave") + "  ·  ×" + Math.pow(2, octaves).toFixed(3)
        }
        return "源 " + S.fmt(raw, "") + "  ·  贡献 " + S.fmt(modulation.amount * input, targetSpec?.unit)
    }

    function update(fields) {
        studio.dispatchOperation("modulation.update", {id: modulation.id, fields: fields})
    }

    RoutePicker {
        id: source
        x: 7; y: 6
        width: Math.max(150, Math.floor((parent.width - 24) * 0.48))
        height: Math.round(28 * root.densityScale)
        studio: root.studio
        densityScale: root.densityScale
        options: root.sourceOptions
        value: root.sourceAddress
        placeholder: "来源端口不可用"
        onChosen: (value, option) => {
            root.update({source: value})
            root.inspectRequested(option.deviceId)
        }
    }

    RoutePicker {
        id: target
        x: source.x + source.width + 7; y: source.y
        width: Math.max(150, parent.width - x - 7)
        height: source.height
        studio: root.studio
        densityScale: root.densityScale
        options: root.targetOptions
        value: root.targetAddress
        placeholder: "目标参数不可用"
        onChosen: (value, option) => {
            const prior = root.modulation.mapping
            const mapping = prior === "octave" && option.unit === "Hz" ? "octave"
                : ["linear", "unipolar"].includes(prior) ? prior : "linear"
            root.update({target: value, mapping: mapping,
                unit: mapping === "octave" ? "octave" : option.unit,
                bipolar: mapping === "unipolar" ? false : root.modulation.bipolar})
            root.inspectRequested(option.deviceId)
        }
    }

    Row {
        x: 7; y: source.y + source.height + 5
        height: parent.height - y - 5
        spacing: 5
        Entry {
            width: 110; height: parent.height
            numeric: true; singleClick: true; pixels: 11; base: S.recess
            value: String(root.modulation.amount)
            display: S.fmt(root.modulation.amount, root.modulationUnit)
            hint: "调制深度（带目标参数物理单位）"
            onCommit: text => {
                const amount = Number(text)
                if (Number.isFinite(amount)) root.update({depth: amount})
                else root.rejected("调制深度必须是有限数值")
            }
        }
        Pad {
            width: 70; height: parent.height
            label: root.modulation.bipolar ? "双极" : "单极"
            checked: root.modulation.bipolar
            accent: S.lilac; pixels: 11
            hint: "切换源信号的单极/双极映射"
            onClicked: {
                const bipolar = !root.modulation.bipolar
                const mapping = root.modulation.mapping === "unipolar" ? (bipolar ? "linear" : "unipolar") : root.modulation.mapping
                root.update({bipolar: bipolar, mapping: mapping})
            }
        }
        Pad {
            width: 86; height: parent.height
            label: root.modulation.mapping === "octave" ? "倍频程"
                : root.modulation.mapping === "exponential" ? "exp2 / 倍频程" : root.modulation.mapping
            accent: S.mint; pixels: 11
            hint: "线性目标使用加法；Hz目标可切换倍频程 exp2 映射"
            onClicked: {
                const choices = root.targetSpec?.unit === "Hz"
                    ? ["linear", "unipolar", "octave"] : ["linear", "unipolar"]
                const index = choices.indexOf(root.modulation.mapping)
                const mapping = choices[(index + 1 + choices.length) % choices.length]
                root.update({mapping: mapping, unit: mapping === "octave" ? "octave" : root.targetSpec.unit,
                    bipolar: mapping === "unipolar" ? false : root.modulation.bipolar})
            }
        }
        Ink {
            width: Math.max(80, root.width - 7 - 110 - 5 - 70 - 5 - 86 - 5 - 42 - 12)
            height: parent.height
            text: root.liveText
            color: root.liveSource ? S.mint : S.dim
            font.pixelSize: 10
            elide: Text.ElideRight
            verticalAlignment: Text.AlignVCenter
            ToolTip.visible: liveHover.hovered
            ToolTip.text: root.liveText + "  ·  实际有效值 " + S.fmt(root.readout.effective, root.targetSpec?.unit)
            HoverHandler { id: liveHover }
        }
    }

    Pad {
        x: parent.width - width - 6
        y: parent.height - height - 5
        width: 34; height: Math.round(25 * root.densityScale)
        icon: "delete"
        tint: S.red; flat: true
        hint: "移除此调制连线"
        onClicked: root.studio.dispatchOperation("modulation.disconnect", {id: root.modulation.id})
    }
}
