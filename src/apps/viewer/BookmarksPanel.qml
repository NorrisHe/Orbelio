import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

ColumnLayout {
    id: panel
    required property var editor
    readonly property var bridge: typeof viewportBridge !== "undefined" ? viewportBridge : null
    readonly property var tools: typeof cameraTools !== "undefined" ? cameraTools : null
    readonly property bool sceneReady: appModel.hasScene ?? false
    readonly property bool modelLoading: appModel.loading ?? false
    readonly property bool hasOpeningCamera: appModel.hasSavedOpeningCamera ?? false
    readonly property var bookmarkList: tools ? tools.bookmarks : []
    property int editingIndex: -1

    objectName: "bookmarksPanel"
    Accessible.name: "场景相机"
    spacing: 12

    onVisibleChanged: if (!visible) editingIndex = -1
    onBookmarkListChanged: if (editingIndex >= bookmarkList.length) editingIndex = -1

    function commitRename(index, text) {
        if (!tools)
            return
        if (tools.renameBookmark(index, text))
            editingIndex = -1
    }

    Text {
        text: "投影与视野"
        color: editor.muted
        font.pixelSize: 11
    }
    RowLayout {
        Layout.fillWidth: true
        spacing: 8
        UiButton {
            objectName: "perspectiveProjectionButton"
            text: "透视"
            outlined: true
            selected: !(panel.bridge?.orthographic ?? false)
            enabled: panel.sceneReady && panel.bridge !== null
            Layout.fillWidth: true
            Layout.preferredHeight: 32
            onClicked: {
                editor.clearMovement()
                panel.bridge.orthographic = false
            }
        }
        UiButton {
            objectName: "orthographicProjectionButton"
            text: "正交"
            outlined: true
            selected: panel.bridge?.orthographic ?? false
            enabled: panel.sceneReady && panel.bridge !== null
            Layout.fillWidth: true
            Layout.preferredHeight: 32
            onClicked: {
                editor.clearMovement()
                panel.bridge.orthographic = true
            }
        }
    }
    RowLayout {
        Layout.fillWidth: true
        spacing: 8
        opacity: fovSlider.enabled ? 1 : 0.4
        Text {
            text: "视野 FOV"
            color: editor.muted
            font.pixelSize: 11
        }
        Slider {
            id: fovSlider
            objectName: "cameraFovSlider"
            Accessible.name: "垂直视野角度"
            Layout.fillWidth: true
            from: 15
            to: 120
            stepSize: 1
            enabled: panel.sceneReady && panel.bridge !== null && !(panel.bridge?.orthographic ?? false)
            value: panel.bridge ? panel.bridge.fovDegrees : 50
            onMoved: if (panel.bridge) panel.bridge.fovDegrees = value
            background: Rectangle {
                x: fovSlider.leftPadding
                y: fovSlider.topPadding + fovSlider.availableHeight / 2 - 1
                width: fovSlider.availableWidth
                height: 2
                color: "#41505d"
                Rectangle {
                    width: fovSlider.visualPosition * parent.width
                    height: parent.height
                    color: "#ddb263"
                }
            }
            handle: Rectangle {
                x: fovSlider.leftPadding + fovSlider.visualPosition * (fovSlider.availableWidth - width)
                y: fovSlider.topPadding + (fovSlider.availableHeight - height) / 2
                width: 10; height: 14; radius: 2
                color: "#ddb263"
            }
        }
        Text {
            objectName: "cameraFovValue"
            text: Math.round(fovSlider.value) + "°"
            color: editor.ink
            font.pixelSize: 11
            font.family: "Consolas"
            Layout.preferredWidth: 34
            horizontalAlignment: Text.AlignRight
        }
    }

    Text {
        text: "标准视图"
        color: editor.muted
        font.pixelSize: 11
    }
    GridLayout {
        Layout.fillWidth: true
        columns: 3
        columnSpacing: 6
        rowSpacing: 6
        Repeater {
            model: [
                { id: 0, label: "正视" },
                { id: 1, label: "背视" },
                { id: 2, label: "左视" },
                { id: 3, label: "右视" },
                { id: 4, label: "俯视" },
                { id: 5, label: "仰视" }
            ]
            UiButton {
                required property var modelData
                objectName: "standardView" + modelData.id
                text: modelData.label
                outlined: true
                enabled: panel.sceneReady && panel.bridge !== null
                Layout.fillWidth: true
                Layout.preferredHeight: 30
                textSize: 12
                onClicked: {
                    editor.clearMovement()
                    editor.autoOrbit = false
                    panel.bridge.setStandardView(modelData.id, true)
                }
            }
        }
    }

    Rectangle { Layout.fillWidth: true; height: 1; color: editor.rule }

    Text {
        text: "初始视角"
        color: editor.muted
        font.pixelSize: 11
    }
    RowLayout {
        Layout.fillWidth: true
        spacing: 6
        UiButton {
            objectName: "saveOpeningCameraButton"
            text: "设为初始视角"
            outlined: true
            Layout.fillWidth: true
            Layout.preferredHeight: 32
            enabled: panel.sceneReady && !panel.modelLoading
            onClicked: {
                editor.clearMovement()
                if (appModel.saveOpeningCamera()) {
                    editor.showToast("已保存当前模型初始视角", "success")
                } else {
                    editor.showToast("无法保存初始视角", "warning")
                }
            }
        }
        UiButton {
            objectName: "clearOpeningCameraButton"
            glyph: "Trash"
            width: 30; height: 32
            outlined: true
            Accessible.name: "清除模型初始视角"
            enabled: panel.sceneReady && !panel.modelLoading && panel.hasOpeningCamera
            onClicked: {
                if (appModel.clearOpeningCamera()) {
                    editor.showToast("已清除模型初始视角", "info")
                } else {
                    editor.showToast("无法清除初始视角", "warning")
                }
            }
        }
    }

    Rectangle { Layout.fillWidth: true; height: 1; color: editor.rule }

    RowLayout {
        Layout.fillWidth: true
        Text {
            text: "视角书签"
            color: editor.muted
            font.pixelSize: 11
            Layout.fillWidth: true
        }
        Text {
            text: panel.bookmarkList.length + " / 16"
            color: editor.muted
            font.pixelSize: 11
            font.family: "Consolas"
        }
    }
    UiButton {
        glyph: "BookmarkSimple"
        text: "保存当前视角"
        primary: true
        objectName: "saveBookmarkButton"
        Layout.fillWidth: true
        Layout.preferredHeight: 34
        enabled: panel.sceneReady && panel.tools !== null && panel.bookmarkList.length < 16
        onClicked: {
            editor.clearMovement()
            panel.tools.saveBookmark()
        }
    }
    ColumnLayout {
        visible: !panel.bookmarkList.length
        Layout.fillWidth: true
        Layout.topMargin: 10
        Layout.bottomMargin: 6
        spacing: 8
        Image {
            source: "assets/icons/Camera.png"
            Layout.preferredWidth: 22; Layout.preferredHeight: 22
            Layout.alignment: Qt.AlignHCenter
            opacity: 0.7
        }
        Text {
            text: "保存后可按数字键 1–9 快速切换"
            color: editor.muted
            font.pixelSize: 11
            horizontalAlignment: Text.AlignHCenter
            Layout.fillWidth: true
        }
    }
    Repeater {
        model: panel.bookmarkList
        RowLayout {
            id: bookmarkRow
            required property string modelData
            required property int index
            readonly property bool editing: panel.editingIndex === index
            Layout.fillWidth: true
            spacing: 4

            Rectangle {
                visible: bookmarkRow.index < 9
                Layout.preferredWidth: 18
                Layout.preferredHeight: 18
                radius: 3
                color: "#22ddb263"
                border.color: "#55ddb263"
                Text {
                    anchors.centerIn: parent
                    text: String(bookmarkRow.index + 1)
                    color: "#ddb263"
                    font.pixelSize: 10
                    font.family: "Consolas"
                }
            }
            UiButton {
                visible: !bookmarkRow.editing
                objectName: bookmarkRow.index === 0 ? "restoreBookmarkButton" : "restoreBookmark-" + bookmarkRow.index
                glyph: "Camera"
                text: bookmarkRow.modelData
                alignLeft: true
                Layout.fillWidth: true
                Layout.preferredHeight: 36
                onClicked: {
                    editor.clearMovement()
                    editor.autoOrbit = false
                    panel.tools.restoreBookmark(bookmarkRow.index)
                }
            }
            TextField {
                id: renameField
                visible: bookmarkRow.editing
                objectName: "bookmarkRenameField"
                Accessible.name: "重命名书签"
                Layout.fillWidth: true
                Layout.preferredHeight: 32
                maximumLength: 64
                selectByMouse: true
                color: editor.ink
                font.pixelSize: 12
                background: Rectangle {
                    color: "#111820"
                    border.color: "#ddb263"
                    radius: 3
                }
                onVisibleChanged: {
                    if (visible) {
                        text = bookmarkRow.modelData
                        forceActiveFocus()
                        selectAll()
                    }
                }
                onAccepted: panel.commitRename(bookmarkRow.index, text)
                Keys.onEscapePressed: panel.editingIndex = -1
            }
            UiButton {
                visible: !bookmarkRow.editing
                objectName: bookmarkRow.index === 0 ? "renameBookmarkButton" : "renameBookmark-" + bookmarkRow.index
                text: "✎"
                textSize: 13
                Accessible.name: "重命名 " + bookmarkRow.modelData
                width: 26; height: 32
                onClicked: panel.editingIndex = bookmarkRow.index
            }
            UiButton {
                visible: bookmarkRow.editing
                objectName: "confirmBookmarkRenameButton"
                glyph: "Check"
                glyphSize: 16
                Accessible.name: "确认重命名"
                width: 26; height: 32
                onClicked: panel.commitRename(bookmarkRow.index, renameField.text)
            }
            UiButton {
                visible: bookmarkRow.editing
                objectName: "cancelBookmarkRenameButton"
                glyph: "X"
                glyphSize: 14
                Accessible.name: "取消重命名"
                width: 26; height: 32
                onClicked: panel.editingIndex = -1
            }
            UiButton {
                visible: !bookmarkRow.editing
                objectName: bookmarkRow.index === 0 ? "updateBookmarkButton" : "updateBookmark-" + bookmarkRow.index
                glyph: "Check"
                glyphSize: 16
                Accessible.name: "更新 " + bookmarkRow.modelData
                width: 26; height: 32
                enabled: panel.sceneReady
                onClicked: panel.tools.updateBookmark(bookmarkRow.index)
            }
            UiButton {
                visible: !bookmarkRow.editing
                objectName: bookmarkRow.index === 0 ? "removeBookmarkButton" : "removeBookmark-" + bookmarkRow.index
                glyph: "Trash"
                glyphSize: 16
                Accessible.name: "删除 " + bookmarkRow.modelData
                width: 26; height: 32
                onClicked: {
                    if (panel.editingIndex === bookmarkRow.index)
                        panel.editingIndex = -1
                    panel.tools.removeBookmark(bookmarkRow.index)
                }
            }
        }
    }
}
