import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

Rectangle {
    id: banner
    required property var editor
    property string text: ""
    property string severity: "info" // "info" | "success" | "warning" | "error"
    property bool showOpenAction: false
    property bool dismissible: false
    signal openRequested()
    signal dismissed()

    objectName: "toastBanner"
    readonly property real canvasWidth: editor.width - (editor.perfOpen ? 320 : 0)
    readonly property color accentColor: severity === "error" ? "#dc746a"
                                         : severity === "warning" ? "#ddb263"
                                         : severity === "success" ? "#52b788"
                                         : "#6897bb"
    visible: text !== ""
    x: Math.max(26, (canvasWidth - width) / 2)
    y: 58
    z: 20
    width: Math.min(Math.max(180, row.implicitWidth + 28), Math.max(220, canvasWidth - 52))
    height: row.implicitHeight + 18
    radius: 4
    color: "#f2161f29"
    border.color: severity === "error" ? "#77dc746a"
                  : severity === "warning" ? "#66ddb263"
                  : severity === "success" ? "#5552b788"
                  : "#41505d"

    Rectangle {
        width: 3
        anchors.left: parent.left
        anchors.top: parent.top
        anchors.bottom: parent.bottom
        anchors.topMargin: 1
        anchors.bottomMargin: 1
        radius: 2
        color: banner.accentColor
    }

    RowLayout {
        id: row
        anchors.fill: parent
        anchors.leftMargin: 14
        anchors.rightMargin: 10
        anchors.topMargin: 9
        anchors.bottomMargin: 9
        spacing: 10

        Text {
            id: statusText
            Layout.fillWidth: true
            wrapMode: Text.WrapAnywhere
            text: banner.text
            color: editor.ink
            font.pixelSize: 12
        }
        UiButton {
            objectName: "toastOpenButton"
            visible: banner.showOpenAction
            text: "打开…"
            height: 26
            onClicked: banner.openRequested()
        }
        UiButton {
            objectName: "toastDismissButton"
            visible: banner.dismissible
            glyph: "X"
            width: 24; height: 24; glyphSize: 14
            Accessible.name: "关闭提示"
            onClicked: banner.dismissed()
        }
    }
}
