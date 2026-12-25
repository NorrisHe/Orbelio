import QtQuick
import QtQuick.Controls
import QtQuick.Dialogs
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
    property real opacitySliderValue: 1.0
    property color selectedBaseColor: Qt.rgba(1, 1, 1, 1)
    spacing: 16
    objectName: "inspectorPanel"

    function vector(value) { return value ? value.map(x => Number(x).toPrecision(5)).join("  ") : "不可用" }
    function localizedRepresentation(value) {
        if (value === "Static 3DGS") return "静态 3DGS"
        if (value === "PLY Sequence") return "PLY 序列"
        return value ?? "不可用"
    }
    function srgbToLinear(c) {
        return c <= 0.04045 ? c / 12.92 : Math.pow((c + 0.055) / 1.055, 2.4)
    }
    function linearToSrgb(c) {
        const clamped = Math.max(0, Math.min(1, c))
        return clamped <= 0.0031308 ? 12.92 * clamped : 1.055 * Math.pow(clamped, 1 / 2.4) - 0.055
    }
    function syncColorSwatchFromFields() {
        const t0 = (translationFields.itemAt(0)?.text ?? "").trim()
        const t1 = (translationFields.itemAt(1)?.text ?? "").trim()
        const t2 = (translationFields.itemAt(2)?.text ?? "").trim()
        if (!t0 || !t1 || !t2)
            return
        const r = Number(t0)
        const g = Number(t1)
        const b = Number(t2)
        if (Number.isFinite(r) && Number.isFinite(g) && Number.isFinite(b)
            && r >= 0 && r <= 1 && g >= 0 && g <= 1 && b >= 0 && b <= 1) {
            selectedBaseColor = Qt.rgba(linearToSrgb(r), linearToSrgb(g), linearToSrgb(b), 1)
        }
    }
    function applyColorFromSrgb(c) {
        selectedBaseColor = c
        const r = srgbToLinear(c.r)
        const g = srgbToLinear(c.g)
        const b = srgbToLinear(c.b)
        const f0 = translationFields.itemAt(0)
        const f1 = translationFields.itemAt(1)
        const f2 = translationFields.itemAt(2)
        if (f0 && f1 && f2) {
            f0.text = r.toFixed(4)
            f1.text = g.toFixed(4)
            f2.text = b.toFixed(4)
        }
        if (panel.selectionEditable) {
            panel.invalidEditInput = !editor.gaussianSelection.setBaseColor(r, g, b)
        }
    }
    function applyTransformEdit() {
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
            if (transformMode.currentIndex < 3) {
                fields.forEach(field => field.clear())
            } else if (transformMode.currentIndex === 3) {
                panel.opacitySliderValue = Math.max(0, Math.min(1, values[0]))
            } else if (transformMode.currentIndex === 4) {
                panel.syncColorSwatchFromFields()
            }
        } else {
            panel.invalidEditInput = !(selection.error && selection.error.length > 0)
        }
    }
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

    ColorDialog {
        id: baseColorDialog
        title: "选择高斯基础颜色"
        selectedColor: panel.selectedBaseColor
        onVisibleChanged: {
            if ("subDialogOpen" in editor)
                editor.subDialogOpen = visible
        }
        onAccepted: panel.applyColorFromSrgb(selectedColor)
    }

    ColumnLayout {
        visible: (editor.selectionMode ?? false) && (editor.gaussianSelection ?? null) !== null
        Layout.fillWidth: true
        spacing: 8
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
        RowLayout {
            Layout.fillWidth: true
            spacing: 6
            UiButton {
                objectName: "rectSelectToolButton"
                text: "框选"
                outlined: true
                selected: !(editor.lassoTool ?? false)
                Layout.fillWidth: true
                Layout.preferredHeight: 28
                textSize: 12
                onClicked: if ("lassoTool" in editor) editor.lassoTool = false
            }
            UiButton {
                objectName: "lassoSelectToolButton"
                text: "套索 (L)"
                outlined: true
                selected: editor.lassoTool ?? false
                Layout.fillWidth: true
                Layout.preferredHeight: 28
                textSize: 12
                onClicked: if ("lassoTool" in editor) editor.lassoTool = true
            }
            UiButton {
                objectName: "selectAllGaussiansButton"
                text: "全选"
                outlined: true
                enabled: panel.editReady
                Layout.preferredWidth: 52
                Layout.preferredHeight: 28
                textSize: 12
                onClicked: editor.gaussianSelection.selectAll()
            }
        }
        Text {
            text: panel.info.format === "FDU 4DGS" ? "FDU 源高斯" : panel.info.frameIndex != null ? "当前帧" : "静态模型"
            color: editor.muted
            font.pixelSize: 11
        }
        Text {
            text: editor.gaussianSelection?.error || (editor.gaussianSelection?.busy ? "正在选择…" : "")
            visible: text.length > 0
            color: editor.muted
            font.pixelSize: 11
            wrapMode: Text.WordWrap
            Layout.fillWidth: true
        }
        ComboBox {
            id: transformMode
            objectName: "gaussianTransformMode"
            Layout.fillWidth: true
            model: ["世界坐标平移", "绕选区中心旋转", "绕选区中心等比缩放", "不透明度", "基础颜色（线性 RGB）"]
                   .concat(panel.shDegree > 0 ? ["方向性 SH"] : [])
            Accessible.name: "选区变换"
            palette.base: "#111820"; palette.text: editor.ink; palette.button: "#1a2430"; palette.buttonText: editor.ink
            onCurrentIndexChanged: {
                panel.invalidEditInput = false
                editor.gaussianSelection?.clearAttributePreview()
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
            palette.base: "#111820"; palette.text: editor.ink; palette.button: "#1a2430"; palette.buttonText: editor.ink
            model: {
                const indices = []
                for (let i = 1; i < (panel.shDegree + 1) ** 2; ++i)
                    indices.push("SH " + i)
                return indices
            }
        }
        RowLayout {
            Layout.fillWidth: true
            spacing: 6
            Repeater {
                id: translationFields
                model: ["X", "Y", "Z"]
                TextField {
                    required property string modelData
                    required property int index
                    objectName: "gaussianTranslation" + modelData
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    implicitHeight: 32
                    selectByMouse: true
                    color: editor.ink
                    font.family: "Consolas"
                    font.pixelSize: 11
                    visible: transformMode.currentIndex < 2 || transformMode.currentIndex >= 4 || index === 0
                    placeholderText: transformMode.currentIndex === 3 ? "不透明度 0–1" :
                                     transformMode.currentIndex === 2 ? "倍率" :
                                     transformMode.currentIndex === 1 ? modelData + "°" :
                                     transformMode.currentIndex >= 4 ? ["R", "G", "B"][index] : modelData
                    Accessible.name: placeholderText
                    background: Rectangle {
                        color: "#111820"
                        border.color: panel.invalidEditInput ? "#dc746a" : parent.activeFocus ? "#ddb263" : editor.rule
                        radius: 2
                    }
                    onTextEdited: {
                        panel.invalidEditInput = false
                        if (transformMode.currentIndex === 3 && index === 0) {
                            const trimmed = text.trim()
                            if (trimmed !== "") {
                                const parsed = Number(trimmed)
                                if (Number.isFinite(parsed) && parsed >= 0 && parsed <= 1)
                                    panel.opacitySliderValue = parsed
                            }
                        } else if (transformMode.currentIndex === 4) {
                            panel.syncColorSwatchFromFields()
                        }
                    }
                    onAccepted: {
                        if (applyTransformButton.enabled)
                            panel.applyTransformEdit()
                    }
                }
            }
        }
        RowLayout {
            visible: transformMode.currentIndex === 3
            Layout.fillWidth: true
            spacing: 8
            Slider {
                id: opacitySlider
                objectName: "gaussianOpacitySlider"
                Accessible.name: "实时不透明度滑条"
                Layout.fillWidth: true
                from: 0
                to: 1
                stepSize: 0.01
                enabled: panel.selectionEditable
                value: panel.opacitySliderValue
                property bool draggingPreview: false
                onMoved: {
                    panel.opacitySliderValue = value
                    const field = translationFields.itemAt(0)
                    if (field)
                        field.text = value.toFixed(2)
                    if (pressed) {
                        draggingPreview = true
                        editor.gaussianSelection?.previewOpacity(value)
                    } else if (panel.selectionEditable) {
                        editor.gaussianSelection?.setOpacity(value)
                    }
                }
                onPressedChanged: {
                    if (!pressed && draggingPreview) {
                        draggingPreview = false
                        if (panel.selectionEditable)
                            editor.gaussianSelection?.setOpacity(value)
                        else
                            editor.gaussianSelection?.clearAttributePreview()
                    }
                }
                background: Rectangle {
                    x: opacitySlider.leftPadding
                    y: opacitySlider.topPadding + opacitySlider.availableHeight / 2 - 1
                    width: opacitySlider.availableWidth
                    height: 2
                    color: "#41505d"
                    Rectangle {
                        width: opacitySlider.visualPosition * parent.width
                        height: parent.height
                        color: "#ddb263"
                    }
                }
                handle: Rectangle {
                    x: opacitySlider.leftPadding + opacitySlider.visualPosition * (opacitySlider.availableWidth - width)
                    y: opacitySlider.topPadding + (opacitySlider.availableHeight - height) / 2
                    width: 10; height: 14; radius: 2
                    color: "#ddb263"
                }
            }
            Text {
                text: Math.round(opacitySlider.value * 100) + "%"
                color: editor.ink
                font.pixelSize: 11
                font.family: "Consolas"
                Layout.preferredWidth: 34
                horizontalAlignment: Text.AlignRight
            }
        }
        ColumnLayout {
            visible: transformMode.currentIndex === 4
            Layout.fillWidth: true
            spacing: 6
            RowLayout {
                Layout.fillWidth: true
                spacing: 8
                Rectangle {
                    objectName: "gaussianColorSwatch"
                    Layout.preferredWidth: 28
                    Layout.preferredHeight: 28
                    radius: 3
                    color: panel.selectedBaseColor
                    border.color: "#77a1b4c6"
                    MouseArea {
                        anchors.fill: parent
                        enabled: panel.selectionEditable
                        cursorShape: Qt.PointingHandCursor
                        onClicked: baseColorDialog.open()
                    }
                }
                UiButton {
                    objectName: "gaussianColorPickerButton"
                    text: "拾色器…"
                    outlined: true
                    enabled: panel.selectionEditable
                    Layout.fillWidth: true
                    Layout.preferredHeight: 28
                    onClicked: baseColorDialog.open()
                }
            }
            RowLayout {
                Layout.fillWidth: true
                spacing: 6
                Repeater {
                    model: ["#f8fafc", "#ef4444", "#f59e0b", "#22c55e", "#3b82f6", "#a855f7"]
                    Rectangle {
                        required property string modelData
                        Layout.fillWidth: true
                        Layout.preferredHeight: 18
                        radius: 2
                        color: modelData
                        border.color: "#44ffffff"
                        opacity: panel.selectionEditable ? 1 : 0.35
                        MouseArea {
                            anchors.fill: parent
                            enabled: panel.selectionEditable
                            cursorShape: Qt.PointingHandCursor
                            onClicked: panel.applyColorFromSrgb(Qt.color(modelData))
                        }
                    }
                }
            }
        }
        UiButton {
            id: applyTransformButton
            objectName: "applyGaussianTranslationButton"
            Layout.fillWidth: true
            outlined: true
            text: ["应用平移", "应用旋转", "应用缩放", "应用不透明度", "应用颜色", "应用 SH"][transformMode.currentIndex]
            enabled: panel.selectionEditable &&
                     (transformMode.currentIndex < 2 || (translationFields.itemAt(0)?.text.trim() ?? "") !== "") &&
                     (transformMode.currentIndex < 4 || ((translationFields.itemAt(1)?.text.trim() ?? "") !== "" &&
                                                          (translationFields.itemAt(2)?.text.trim() ?? "") !== "")) &&
                     (transformMode.currentIndex !== 5 || shCoefficient.currentIndex >= 0)
            onClicked: panel.applyTransformEdit()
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
            Layout.fillWidth: true
            UiButton {
                objectName: "hideGaussianSelectionButton"
                text: "隐藏"
                Layout.fillWidth: true
                enabled: panel.selectionEditable
                onClicked: editor.gaussianSelection.hideSelection()
            }
            UiButton {
                objectName: "deleteGaussianSelectionButton"
                text: "删除"
                Layout.fillWidth: true
                enabled: panel.selectionEditable
                onClicked: editor.gaussianSelection.deleteSelection()
            }
            UiButton {
                objectName: "restoreGaussianVisibilityButton"
                text: "恢复全部"
                Layout.fillWidth: true
                enabled: panel.editReady && (editor.gaussianSelection?.canRestoreVisibility ?? false)
                onClicked: editor.gaussianSelection.restoreVisibility()
            }
        }
        RowLayout {
            Layout.fillWidth: true
            UiButton {
                objectName: "cropToGaussianSelectionButton"
                text: "裁剪至选区"
                Layout.fillWidth: true
                enabled: panel.selectionEditable
                onClicked: editor.gaussianSelection.cropToSelection()
            }
            UiButton {
                objectName: "clearGaussianCropButton"
                text: "取消裁剪"
                Layout.fillWidth: true
                enabled: panel.editReady && (editor.gaussianSelection?.cropped ?? false)
                onClicked: editor.gaussianSelection.clearCrop()
            }
        }
        UiButton {
            objectName: "saveGaussianEditsButton"
            Layout.fillWidth: true
            primary: (appModel.canSaveGaussianEdits ?? false) && (appModel.gaussianEditsDirty ?? false)
            outlined: !primary
            text: (appModel.gaussianEditsDirty ?? false) ? "保存编辑 *" : "保存编辑"
            enabled: (appModel.canSaveGaussianEdits ?? false) && (appModel.gaussianEditsDirty ?? false)
                     && !(editor.gaussianSelection?.dragging ?? false)
            onClicked: appModel.saveGaussianEditDocument()
        }
        Rectangle { Layout.fillWidth: true; height: 1; color: editor.rule }
    }
    Repeater {
        model: [["名称", panel.info.name], ["格式", panel.info.format], ["表示", panel.localizedRepresentation(panel.info.representation)],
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
