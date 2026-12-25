import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

Popup {
    id: dialog
    required property var editor
    property int formatIndex: 0
    signal cameraRequested()
    signal screenshotRequested()
    signal gaussianPlyRequested()
    objectName: "exportDialog"
    width: Math.min(420, editor.width - 48)
    height: content.implicitHeight + 48
    anchors.centerIn: parent
    modal: true
    focus: true
    padding: 24
    closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside
    onOpened: {
        editor.clearMovement()
        if (formatIndex === 2 && !(appModel.gaussianEditor != null && appModel.hasScene && !appModel.loading &&
                                   !appModel.gaussianEditor.exporting && !appModel.gaussianEditor.dragging)) {
            formatIndex = 0
        }
    }
    background: Rectangle { color: "#f5111820"; border.color: "#30a1b4c6"; radius: 5 }
    Overlay.modal: Rectangle { color: "#7a000000" }
    ColumnLayout {
        id: content
        Accessible.name: "导出"
        width: parent.width
        spacing: 0
        RowLayout {
            Layout.fillWidth: true; Layout.bottomMargin: 21
            Item { Layout.fillWidth: true }
            UiButton {
                glyph: "X"; Accessible.name: "关闭导出"; width: 23; height: 23; glyphSize: 18
                onClicked: dialog.close()
            }
        }
        Repeater {
            model: [
                { name: "selectCameraExportButton", type: "JSON", glyph: "FloppyDisk", label: "相机参数 JSON" },
                { name: "selectScreenshotButton", type: "PNG", glyph: "Camera", label: "视口 PNG" },
                { name: "selectGaussianPlyButton", type: "PLY", glyph: "Cube",
                  label: appModel.timeline.active ? "当前时间的高斯 PLY" : "高斯模型 PLY" }
            ]
            UiButton {
                required property var modelData
                required property int index
                objectName: modelData.name
                Layout.fillWidth: true; Layout.preferredHeight: 48
                Layout.bottomMargin: index === 2 ? 20 : 9
                text: modelData.type === "PLY" ? modelData.label : modelData.type
                glyph: modelData.glyph
                outlined: true; selected: dialog.formatIndex === index
                Accessible.name: modelData.label
                enabled: index !== 2 || (appModel.gaussianEditor != null && appModel.hasScene && !appModel.loading &&
                                          !appModel.gaussianEditor.exporting && !appModel.gaussianEditor.dragging)
                onClicked: dialog.formatIndex = index
            }
        }
        RowLayout {
            Layout.alignment: Qt.AlignRight
            UiButton { text: "取消"; outlined: true; onClicked: dialog.close() }
            UiButton {
                objectName: "saveExportButton"
                text: "保存…"; primary: true
                enabled: appModel.hasScene && !cameraTools.busy && !appModel.timeline.busy
                         && (dialog.formatIndex !== 2 || (!appModel.loading &&
                             !(appModel.gaussianEditor?.exporting ?? true) &&
                             !(appModel.gaussianEditor?.dragging ?? true)))
                onClicked: {
                    dialog.close()
                    if (dialog.formatIndex === 2) dialog.gaussianPlyRequested()
                    else if (dialog.formatIndex === 1) dialog.screenshotRequested()
                    else dialog.cameraRequested()
                }
            }
        }
    }
}
