import QtQuick
import QtQuick.Controls

Item {
    id: gizmo
    required property var editor
    objectName: "orientationGizmo"
    Accessible.name: "三维方向指示器"
    visible: appModel.hasScene && typeof viewportBridge !== "undefined"
    onVisibleChanged: if (visible) stems.requestPaint()
    width: 88
    height: 88
    anchors.right: parent.right
    anchors.rightMargin: editor.perfOpen ? 340 : 20
    y: 62

    readonly property real centerX: width / 2
    readonly property real centerY: height / 2
    readonly property real radius: 28

    readonly property var axes: [
        { name: "viewPresetLeft", label: "+X", color: "#e06c75", positive: true, axis: 0, sign: 1, preset: 2, tip: "左视图 (+X)" },
        { name: "viewPresetRight", label: "-X", color: "#e06c75", positive: false, axis: 0, sign: -1, preset: 3, tip: "右视图 (-X)" },
        { name: "viewPresetTop", label: "顶", color: "#98c379", positive: true, axis: 1, sign: -1, preset: 4, tip: "俯视图 (-Y 向上)" },
        { name: "viewPresetBottom", label: "+Y", color: "#98c379", positive: false, axis: 1, sign: 1, preset: 5, tip: "仰视图 (+Y)" },
        { name: "viewPresetFront", label: "前", color: "#61afef", positive: true, axis: 2, sign: 1, preset: 0, tip: "正视图 (+Z)" },
        { name: "viewPresetBack", label: "-Z", color: "#61afef", positive: false, axis: 2, sign: -1, preset: 1, tip: "背视图 (-Z)" }
    ]

    function projectAxis(axisIndex, sign) {
        if (typeof viewportBridge === "undefined")
            return { sx: 0, sy: 0, sz: 0 }
        const r = viewportBridge.cameraRight
        const d = viewportBridge.cameraDown
        const f = viewportBridge.cameraForward
        const rc = axisIndex === 0 ? r.x : axisIndex === 1 ? r.y : r.z
        const dc = axisIndex === 0 ? d.x : axisIndex === 1 ? d.y : d.z
        const fc = axisIndex === 0 ? f.x : axisIndex === 1 ? f.y : f.z
        return { sx: sign * rc, sy: sign * dc, sz: sign * fc }
    }

    Rectangle {
        anchors.fill: parent
        radius: width / 2
        color: orbitArea.containsMouse ? "#52111820" : "#30111820"
        border.color: orbitArea.containsMouse ? "#4da1b4c6" : "#22a1b4c6"
    }

    MouseArea {
        id: orbitArea
        anchors.fill: parent
        hoverEnabled: true
        acceptedButtons: Qt.LeftButton
        cursorShape: pressed ? Qt.ClosedHandCursor : Qt.OpenHandCursor
        property point lastPos
        onPressed: mouse => {
            lastPos = Qt.point(mouse.x, mouse.y)
            editor.clearMovement()
            editor.autoOrbit = false
        }
        onPositionChanged: mouse => {
            if (!pressed || typeof viewportBridge === "undefined")
                return
            const dx = mouse.x - lastPos.x
            const dy = mouse.y - lastPos.y
            lastPos = Qt.point(mouse.x, mouse.y)
            viewportBridge.orbitCamera(-dx * editor.orbitDegreesPerPixel, dy * editor.orbitDegreesPerPixel)
        }
    }

    Canvas {
        id: stems
        anchors.fill: parent
        onPaint: {
            const ctx = getContext("2d")
            ctx.clearRect(0, 0, width, height)
            ctx.lineWidth = 2
            ctx.lineCap = "round"
            const positiveAxes = [
                { axis: 0, sign: 1, color: "#e06c75" },
                { axis: 1, sign: -1, color: "#98c379" },
                { axis: 2, sign: 1, color: "#61afef" }
            ]
            for (let i = 0; i < positiveAxes.length; ++i) {
                const entry = positiveAxes[i]
                const p = gizmo.projectAxis(entry.axis, entry.sign)
                ctx.strokeStyle = entry.color
                ctx.globalAlpha = p.sz > 0.25 ? 0.45 : 0.9
                ctx.beginPath()
                ctx.moveTo(gizmo.centerX, gizmo.centerY)
                ctx.lineTo(gizmo.centerX + p.sx * gizmo.radius, gizmo.centerY + p.sy * gizmo.radius)
                ctx.stroke()
            }
            ctx.globalAlpha = 1
        }
    }

    Connections {
        target: typeof viewportBridge !== "undefined" ? viewportBridge : null
        function onCameraBasisChanged() { stems.requestPaint() }
    }
    Component.onCompleted: stems.requestPaint()

    Repeater {
        model: gizmo.axes
        Item {
            id: node
            required property var modelData
            readonly property var proj: gizmo.projectAxis(modelData.axis, modelData.sign)
            readonly property bool frontFacing: proj.sz <= 0.15
            x: gizmo.centerX + proj.sx * gizmo.radius - width / 2
            y: gizmo.centerY + proj.sy * gizmo.radius - height / 2
            width: modelData.positive ? 20 : 15
            height: width
            z: Math.round((1 - proj.sz) * 100)
            opacity: frontFacing ? 1.0 : 0.42

            Rectangle {
                anchors.fill: parent
                radius: width / 2
                color: modelData.positive || handleArea.containsMouse ? modelData.color : "#172430"
                border.color: modelData.color
                border.width: modelData.positive ? 0 : 1.5
                Text {
                    anchors.centerIn: parent
                    text: modelData.label
                    visible: modelData.positive || handleArea.containsMouse
                    color: modelData.positive || handleArea.containsMouse ? "#0b1118" : modelData.color
                    font.pixelSize: modelData.positive ? 10 : 8
                    font.bold: true
                }
            }

            MouseArea {
                id: handleArea
                objectName: modelData.name
                anchors.fill: parent
                hoverEnabled: true
                cursorShape: Qt.PointingHandCursor
                Accessible.name: modelData.tip
                Accessible.role: Accessible.Button
                onClicked: {
                    if (typeof viewportBridge === "undefined")
                        return
                    editor.clearMovement()
                    editor.autoOrbit = false
                    viewportBridge.setStandardView(modelData.preset, true)
                }
                ToolTip {
                    visible: handleArea.containsMouse
                    delay: 350
                    text: modelData.tip
                    contentItem: Text { text: modelData.tip; color: "#e2e8ee"; font.pixelSize: 11 }
                    background: Rectangle { color: "#19212b"; border.color: "#41505d"; radius: 3 }
                }
            }
        }
    }
}
