import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

ColumnLayout {
    id: panel
    required property var editor
    readonly property var info: appModel.inspector
    readonly property bool rangeEditable: appModel.attributeView === 1 || appModel.attributeView === 3
    readonly property bool editReady: appModel.hasScene && !appModel.loading &&
                                     !(editor.gaussianSelection?.busy ?? false) &&
                                     !(editor.gaussianSelection?.dragging ?? false)
    readonly property bool selectionEditable: editReady && (editor.gaussianSelection?.count ?? 0) > 0
    readonly property int shDegree: panel.info.shDegree ?? 0
    property bool invalidRange: false
    property bool rangeEdited: false
    property bool invalidEditInput: false
    spacing: 16
    objectName: "inspectorPanel"
    function vector(value) { return value ? value.map(x => Number(x).toPrecision(5)).join("  ") : "不可用" }
    function applyRange() {
        if (!rangeEditable) { invalidRange = false; return }
        if (!rangeMinimum.text.trim() || !rangeMaximum.text.trim()) { invalidRange = true; return }
        invalidRange = !appModel.setAttributeRange(Number(rangeMinimum.text), Number(rangeMaximum.text))
        if (!invalidRange) syncRange()
    }
    function syncRange() {
        rangeMinimum.text = Number(appModel.attributeMinimum).toPrecision(5)
        rangeMaximum.text = Number(appModel.attributeMaximum).toPrecision(5)
        invalidRange = false
        rangeEdited = false
    }
    Component.onCompleted: syncRange()
    Connections { target: appModel; function onRenderSettingsChanged() { panel.syncRange() } }
    ColumnLayout {
        visible: (editor.selectionMode ?? false) && (editor.gaussianSelection ?? null) !== null
        Layout.fillWidth: true
        RowLayout {
            Layout.fillWidth: true
            Text {
                objectName: "gaussianSelectionCount"
                text: "已选 " + (editor.gaussianSelection?.count ?? 0)
                color: editor.ink
                Layout.fillWidth: true
            }
            UiButton {
                objectName: "invertGaussianSelectionButton"
                text: "反选"
                enabled: panel.editReady
                onClicked: editor.gaussianSelection.invertSelection()
            }
            UiButton {
                objectName: "focusGaussianSelectionButton"
                text: "聚焦"
                enabled: panel.selectionEditable
                onClicked: editor.focusSelection()
            }
            UiButton {
                objectName: "clearGaussianSelectionButton"
                text: "清空"
                enabled: (editor.gaussianSelection?.count ?? 0) > 0 || (editor.gaussianSelection?.busy ?? false)
                onClicked: editor.gaussianSelection.clear()
            }
        }
        Text {
            text: panel.info.format === "FDU 4DGS" ? "FDU 源高斯" : panel.info.frameIndex != null ? "当前帧" : "静态模型"
            color: editor.muted
        }
        Text {
            text: editor.gaussianSelection?.error || (editor.gaussianSelection?.busy ? "正在选择…" : "")
            visible: text.length > 0
            color: editor.muted
        }
        ComboBox {
            id: transformMode
            objectName: "gaussianTransformMode"
            Layout.fillWidth: true
            model: ["世界坐标平移", "绕选区中心旋转", "绕选区中心等比缩放", "不透明度", "基础颜色（线性 RGB）"]
                   .concat(panel.shDegree > 0 ? ["方向性 SH"] : [])
            Accessible.name: "选区变换"
            onCurrentIndexChanged: {
                panel.invalidEditInput = false
                for (let i = 0; i < translationFields.count; ++i) {
                    const field = translationFields.itemAt(i)
                    if (field)
                        field.clear()
                }
            }
        }
        ComboBox {
            id: shCoefficient
            objectName: "gaussianShCoefficient"
            visible: transformMode.currentIndex === 5
            Layout.fillWidth: true
            Accessible.name: "SH 系数"
            model: {
                const indices = []
                for (let i = 1; i < (panel.shDegree + 1) ** 2; ++i)
                    indices.push("SH " + i)
                return indices
            }
        }
        RowLayout {
            Layout.fillWidth: true
            Repeater {
                id: translationFields
                model: ["X", "Y", "Z"]
                TextField {
                    required property string modelData
                    required property int index
                    objectName: "gaussianTranslation" + modelData
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    visible: transformMode.currentIndex < 2 || transformMode.currentIndex >= 4 || index === 0
                    placeholderText: transformMode.currentIndex === 3 ? "不透明度 0–1" :
                                     transformMode.currentIndex === 2 ? "倍率" :
                                     transformMode.currentIndex === 1 ? modelData + "°" :
                                     transformMode.currentIndex >= 4 ? ["R", "G", "B"][index] : modelData
                    Accessible.name: placeholderText
                }
            }
        }
        UiButton {
            objectName: "applyGaussianTranslationButton"
            text: ["应用平移", "应用旋转", "应用缩放", "应用不透明度", "应用颜色", "应用 SH"][transformMode.currentIndex]
            enabled: panel.selectionEditable &&
                     (transformMode.currentIndex < 2 || (translationFields.itemAt(0)?.text.trim() ?? "") !== "") &&
                     (transformMode.currentIndex < 4 || ((translationFields.itemAt(1)?.text.trim() ?? "") !== "" &&
                                                          (translationFields.itemAt(2)?.text.trim() ?? "") !== "")) &&
                     (transformMode.currentIndex !== 5 || shCoefficient.currentIndex >= 0)
            onClicked: {
                const fields = [translationFields.itemAt(0), translationFields.itemAt(1), translationFields.itemAt(2)]
                const values = fields.map(field => Number(field.text))
                const selection = editor.gaussianSelection
                const success = transformMode.currentIndex === 5 ?
                                    selection.setShCoefficient(shCoefficient.currentIndex + 1, ...values) :
                                transformMode.currentIndex === 4 ? selection.setBaseColor(...values) :
                                transformMode.currentIndex === 3 ? selection.setOpacity(values[0]) :
                                transformMode.currentIndex === 2 ? selection.scale(values[0]) :
                                transformMode.currentIndex === 1 ? selection.rotate(values[0], values[1], values[2]) :
                                selection.translate(values[0], values[1], values[2])
                if (success) {
                    panel.invalidEditInput = false
                    fields.forEach(field => field.clear())
                } else {
                    panel.invalidEditInput = !(selection.error && selection.error.length > 0)
                }
            }
        }
        Text {
            visible: panel.invalidEditInput
            text: "请输入有效数值（不透明度/RGB 须在 0–1，缩放倍率须大于 0）"
            color: "#dc746a"; font.pixelSize: 11; wrapMode: Text.WordWrap
            Layout.fillWidth: true
        }
        UiButton {
            visible: transformMode.currentIndex >= 4
            text: "恢复原始系数"
            enabled: panel.selectionEditable && (transformMode.currentIndex !== 5 || shCoefficient.currentIndex >= 0)
            onClicked: editor.gaussianSelection.resetShCoefficient(transformMode.currentIndex === 4 ?
                                                                    0 : shCoefficient.currentIndex + 1)
        }
        UiButton {
            visible: transformMode.currentIndex === 3
            text: "恢复原始不透明度"
            enabled: panel.selectionEditable
            onClicked: editor.gaussianSelection.resetOpacity()
        }
        RowLayout {
            UiButton {
                objectName: "hideGaussianSelectionButton"
                text: "隐藏"
                enabled: panel.selectionEditable
                onClicked: editor.gaussianSelection.hideSelection()
            }
            UiButton {
                objectName: "deleteGaussianSelectionButton"
                text: "删除"
                enabled: panel.selectionEditable
                onClicked: editor.gaussianSelection.deleteSelection()
            }
            UiButton {
                objectName: "restoreGaussianVisibilityButton"
                text: "恢复全部"
                enabled: panel.editReady && (editor.gaussianSelection?.canRestoreVisibility ?? false)
                onClicked: editor.gaussianSelection.restoreVisibility()
            }
        }
        RowLayout {
            UiButton {
                objectName: "cropToGaussianSelectionButton"
                text: "裁剪至选区"
                enabled: panel.selectionEditable
                onClicked: editor.gaussianSelection.cropToSelection()
            }
            UiButton {
                objectName: "clearGaussianCropButton"
                text: "取消裁剪"
                enabled: panel.editReady && (editor.gaussianSelection?.cropped ?? false)
                onClicked: editor.gaussianSelection.clearCrop()
            }
        }
        UiButton {
            objectName: "saveGaussianEditsButton"
            text: (appModel.gaussianEditsDirty ?? false) ? "保存编辑 *" : "保存编辑"
            enabled: (appModel.canSaveGaussianEdits ?? false) && (appModel.gaussianEditsDirty ?? false)
                     && !(editor.gaussianSelection?.dragging ?? false)
            onClicked: appModel.saveGaussianEditDocument()
        }
        Text {
            text: appModel.gaussianEditStatus ?? ""
            visible: text.length > 0
            wrapMode: Text.WordWrap
            Layout.fillWidth: true
            color: editor.muted
        }
    }
    Repeater {
        model: [["名称", panel.info.name], ["格式", panel.info.format], ["表示", panel.info.representation],
                ["Gaussian", panel.info.gaussians], ["SH 阶数", panel.info.shDegree]]
        RowLayout {
            required property var modelData
            Layout.fillWidth: true
            Text { text: modelData[0]; color: editor.muted; font.pixelSize: 11; Layout.fillWidth: true }
            Text {
                text: modelData[1] ?? "不可用"
                Layout.preferredWidth: 166; Layout.minimumWidth: 166; Layout.maximumWidth: 166
                horizontalAlignment: Text.AlignRight; elide: Text.ElideMiddle
                color: editor.ink; font.pixelSize: 11; font.family: "Consolas"
                Accessible.name: modelData[0] + " " + text
            }
        }
    }
    Text {
        objectName: "inspectorPath"
        Layout.fillWidth: true
        text: panel.info.path ?? "不可用"; elide: Text.ElideMiddle
        color: editor.muted; font.pixelSize: 11
        Accessible.name: text
        HoverHandler { id: pathHover }
        ToolTip.visible: pathHover.hovered
        ToolTip.text: text
    }
    ColumnLayout {
        visible: panel.info.frameIndex != null
        Layout.fillWidth: true; spacing: 8
        RowLayout {
            Layout.fillWidth: true
            Text { text: "已确认帧"; color: editor.muted; font.pixelSize: 11; Layout.fillWidth: true }
            Text {
                objectName: "inspectorFrame"
                Layout.preferredWidth: 166; Layout.minimumWidth: 166; Layout.maximumWidth: 166
                text: (panel.info.frameIndex ?? "—") + " · " + Number(panel.info.frameTime ?? 0).toFixed(3) + " s"
                horizontalAlignment: Text.AlignRight; color: editor.ink; font.pixelSize: 11; font.family: "Consolas"
            }
        }
        Text {
            Layout.fillWidth: true; text: panel.info.framePath ?? ""; elide: Text.ElideMiddle
            color: editor.muted; font.pixelSize: 11; Accessible.name: text
        }
    }
    Rectangle { Layout.fillWidth: true; height: 1; color: editor.rule }
    Repeater {
        model: [["中心最小", panel.info.boundsMinimum], ["中心最大", panel.info.boundsMaximum]]
        ColumnLayout {
            required property var modelData
            Layout.fillWidth: true; spacing: 7
            Text { text: modelData[0]; color: editor.muted; font.pixelSize: 11 }
            Text {
                Layout.fillWidth: true; text: panel.vector(modelData[1]); horizontalAlignment: Text.AlignRight
                color: editor.ink; font.pixelSize: 11; font.family: "Consolas"
                Accessible.name: modelData[0] + " " + text + (modelData[1] ? "" : " " + (panel.info.boundsUnavailableReason ?? ""))
            }
        }
    }
    Text {
        objectName: "inspectorBoundsScope"
        visible: (panel.info.boundsPartial ?? false) || panel.info.boundsUnavailableReason != null
        text: (panel.info.boundsPartial ?? false) ? "范围基于已解码预览" : panel.info.boundsUnavailableReason ?? ""
        color: editor.muted
        font.pixelSize: 11
    }
    Repeater {
        model: (editor.selectionMode ?? false) && (editor.gaussianSelection?.count ?? 0) > 0 ?
               [["选区中心最小", editor.gaussianSelection?.selectionBounds.minimum],
                ["选区中心最大", editor.gaussianSelection?.selectionBounds.maximum]] : []
        ColumnLayout {
            required property var modelData
            Layout.fillWidth: true; spacing: 7
            Text { text: modelData[0]; color: editor.muted; font.pixelSize: 11 }
            Text {
                Layout.fillWidth: true; text: panel.vector(modelData[1]); horizontalAlignment: Text.AlignRight
                color: editor.ink; font.pixelSize: 11; font.family: "Consolas"
            }
        }
    }
    RowLayout {
        Layout.fillWidth: true
        Text { text: "跨帧 ID"; color: editor.muted; font.pixelSize: 11; Layout.fillWidth: true }
        Text {
            text: panel.info.format === "FDU 4DGS" ? "FDU 源高斯" :
                  (panel.info.hasStableIds ?? false) ? "已跟踪序列 ID" : "不支持"
            color: editor.ink; font.pixelSize: 11
        }
    }
    Rectangle { Layout.fillWidth: true; height: 1; color: editor.rule }
    ComboBox {
        objectName: "attributeViewCombo"
        Accessible.name: "属性可视化"
        Layout.fillWidth: true; implicitHeight: 34
        enabled: panel.info.name != null
        model: ["正常", "深度", "不透明度", "尺度"]
        currentIndex: appModel.attributeView
        onActivated: appModel.attributeView = currentIndex
        palette.base: "#111820"; palette.text: editor.ink; palette.button: "#1a2430"; palette.buttonText: editor.ink
    }
    RowLayout {
        objectName: "attributeRangeRow"
        Layout.fillWidth: true; spacing: 8
        Repeater {
            model: ["最小", "最大"]
            Text { required property string modelData; text: modelData; color: editor.muted; font.pixelSize: 11; Layout.fillWidth: true }
        }
    }
    RowLayout {
        Layout.fillWidth: true; spacing: 8
        TextField {
            id: rangeMinimum; objectName: "attributeMinimumInput"; Accessible.name: "可视化范围最小值"
            Layout.preferredWidth: 135; Layout.minimumWidth: 135; Layout.maximumWidth: 135; implicitHeight: 32
            enabled: panel.rangeEditable; selectByMouse: true; color: editor.ink; font.family: "Consolas"; font.pixelSize: 11
            opacity: enabled ? 1 : 0.4
            horizontalAlignment: Text.AlignRight
            onTextEdited: panel.rangeEdited = true
            onEditingFinished: { if (panel.rangeEdited) { panel.rangeEdited = false; panel.applyRange() } }
            background: Rectangle { color: "#111820"; border.color: panel.invalidRange ? "#dc746a" : editor.rule; radius: 2 }
        }
        TextField {
            id: rangeMaximum; objectName: "attributeMaximumInput"; Accessible.name: "可视化范围最大值"
            Layout.preferredWidth: 135; Layout.minimumWidth: 135; Layout.maximumWidth: 135; implicitHeight: 32
            enabled: panel.rangeEditable; selectByMouse: true; color: editor.ink; font.family: "Consolas"; font.pixelSize: 11
            opacity: enabled ? 1 : 0.4
            horizontalAlignment: Text.AlignRight
            onTextEdited: panel.rangeEdited = true
            onEditingFinished: { if (panel.rangeEdited) { panel.rangeEdited = false; panel.applyRange() } }
            background: Rectangle { color: "#111820"; border.color: panel.invalidRange ? "#dc746a" : editor.rule; radius: 2 }
        }
    }
    Text {
        visible: panel.invalidRange; Layout.fillWidth: true
        text: appModel.attributeView === 3 ? "范围须大于零，且最小值小于最大值" : "最小值须小于最大值"
        color: "#dc746a"; font.pixelSize: 11; wrapMode: Text.WordWrap
    }
}
