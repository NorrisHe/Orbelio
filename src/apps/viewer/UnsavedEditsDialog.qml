import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

Popup {
    id: dialog
    required property var editor
    property string actionLabel: "继续"
    property bool resolved: false
    signal saveAndContinueRequested()
    signal exportPlyRequested()
    signal discardRequested()
    signal cancelled()

    objectName: "unsavedEditsDialog"
    width: Math.min(440, editor.width - 48)
    height: content.implicitHeight + 48
    anchors.centerIn: parent
    modal: true
    focus: true
    padding: 24
    closePolicy: Popup.CloseOnEscape
    onOpened: {
        resolved = false
        editor.clearMovement()
        editor.gaussianSelection?.cancelDrag()
        appModel.timeline.playing = false
    }
    onClosed: {
        if (!resolved)
            cancelled()
    }

    background: Rectangle {
        color: "#f5111820"
        border.color: "#4da1b4c6"
        radius: 6
    }
    Overlay.modal: Rectangle { color: "#80000000" }

    ColumnLayout {
        id: content
        Accessible.name: "未保存的高斯编辑"
        width: parent.width
        spacing: 14

        Text {
            text: "当前模型有未保存的编辑"
            color: editor.ink
            font.pixelSize: 16
            font.weight: Font.Medium
            Layout.fillWidth: true
        }
        Text {
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            color: editor.muted
            font.pixelSize: 12
            text: appModel.canSaveGaussianEdits
                  ? "在" + dialog.actionLabel + "前，是否将当前高斯编辑保存到编辑文档？"
                  : "内置示例模型不支持写入同目录编辑文档。在" + dialog.actionLabel + "前，您可以先导出 PLY 或直接放弃修改。"
        }
        Text {
            visible: (appModel.gaussianEditStatus ?? "").indexOf("失败") >= 0
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            color: "#dc746a"
            font.pixelSize: 12
            text: appModel.gaussianEditStatus ?? ""
        }
        RowLayout {
            Layout.fillWidth: true
            Layout.topMargin: 6
            spacing: 8
            Item { Layout.fillWidth: true }
            UiButton {
                objectName: "unsavedCancelButton"
                text: "取消"
                outlined: true
                onClicked: dialog.close()
            }
            UiButton {
                objectName: "unsavedDiscardButton"
                text: "放弃修改"
                outlined: true
                onClicked: {
                    dialog.resolved = true
                    dialog.close()
                    dialog.discardRequested()
                }
            }
            UiButton {
                objectName: "unsavedSaveButton"
                visible: appModel.canSaveGaussianEdits
                text: "保存并" + dialog.actionLabel
                primary: true
                onClicked: dialog.saveAndContinueRequested()
            }
            UiButton {
                objectName: "unsavedExportPlyButton"
                visible: !appModel.canSaveGaussianEdits
                text: "导出 PLY…"
                primary: true
                onClicked: {
                    dialog.resolved = true
                    dialog.close()
                    dialog.exportPlyRequested()
                }
            }
        }
    }
}
