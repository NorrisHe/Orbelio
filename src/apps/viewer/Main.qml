import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import QtQuick.Dialogs
import Orbelio.Native 1.0

Rectangle {
    id: root
    width: 1200; height: 760
    color: "#0b1118"
    property bool playing: true
    property real sceneTime: 0
    property bool autoOrbit: false
    property real orbitTime: 0
    property real previousOrbitTime: 0
    readonly property real orbitDegreesPerSecond: 20
    readonly property real orbitDegreesPerPixel: 0.3
    readonly property real wheelUnitsPerStep: 120
    property double lastTick: Date.now()
    property var heldKeys: ({})
    readonly property color ink: "#e2e8ee"
    readonly property color muted: "#a7b2bf"
    readonly property color rule: "#33b2c4d5"
    property bool perfOpen: false
    property bool inspectorOpen: false
    property int drawerTab: 2
    readonly property bool bookmarksOpen: perfOpen && drawerTab === 1
    property bool selectionMode: false
    property bool lassoTool: false
    readonly property var gaussianSelection: appModel.gaussianEditor ?? null
    property bool subDialogOpen: false
    property string toastText: ""
    property string toastSeverity: "info"
    property bool outputPending: false
    property string flySpeedHudText: ""
    property string pendingGuardKind: ""
    property var pendingGuardPayload: null
    readonly property int timelineHeight: appModel.timeline.active ? sequenceTimeline.height : 0
    readonly property real canvasWidth: root.width - (root.perfOpen ? 320 : 0)
    readonly property bool moving: !!(heldKeys[Qt.Key_W] || heldKeys[Qt.Key_A] || heldKeys[Qt.Key_S] || heldKeys[Qt.Key_D] || heldKeys[Qt.Key_Q] || heldKeys[Qt.Key_E])
    readonly property bool popupOpen: exportDialog.visible || sceneMenu.visible
                                      || cameraModeSelector.popup.visible
                                      || shortcutHelpDialog.visible || unsavedEditsDialog.visible
    readonly property bool dialogOpen: popupOpen || subDialogOpen
                                       || cameraExportDialog.visible || screenshotDialog.visible
                                       || gaussianPlyDialog.visible || modelFileDialog.visible
    readonly property bool textInputFocused: root.Window.activeFocusItem instanceof TextInput
                                             || root.Window.activeFocusItem instanceof TextEdit
    readonly property bool controlConsumesArrows: root.Window.activeFocusItem instanceof Slider
                                                  || root.Window.activeFocusItem instanceof SpinBox
                                                  || root.Window.activeFocusItem instanceof ComboBox
    readonly property bool controlConsumesSpace: root.Window.activeFocusItem instanceof AbstractButton
                                                 || root.Window.activeFocusItem instanceof ComboBox
    readonly property bool globalShortcutsEnabled: !root.dialogOpen && !root.textInputFocused
                                                   && !(root.gaussianSelection?.dragging ?? false)
    readonly property bool sceneInteractive: appModel.hasScene && !appModel.loading

    onMovingChanged: lastTick = Date.now()
    onInspectorOpenChanged: {
        if (inspectorOpen && drawerTab !== 0)
            drawerTab = 0
        else if (!inspectorOpen && drawerTab === 0)
            drawerTab = 2
    }
    onDrawerTabChanged: inspectorOpen = (drawerTab === 0)

    function openDrawerTab(tab) {
        clearMovement()
        if (perfOpen && drawerTab === tab) {
            perfOpen = false
        } else {
            drawerTab = tab
            perfOpen = true
        }
    }

    function formatStatus(raw) {
        if (!raw)
            return ""
        if (raw === "Saved") return "已保存"
        if (raw === "Saving...") return "正在保存…"
        if (raw === "Bookmark saved for this scene (session only)") return "已保存视角书签（当前会话有效）"
        if (raw === "Bookmark renamed") return "书签已重命名"
        if (raw === "Bookmark updated to current view") return "书签已更新为当前视角"
        if (raw === "Up to 16 bookmarks per scene") return "每个场景最多保存 16 个视角书签"
        if (raw === "Model load cancelled") return "已取消模型加载"
        if (raw === "No model loaded") return "未加载模型"
        if (raw.startsWith("Save failed: ")) return "保存失败：" + raw.slice(13)
        if (raw.startsWith("Model error: ")) return "模型加载失败：" + raw.slice(13)
        if (raw.startsWith("Render error: ")) return "渲染错误：" + raw.slice(14)
        if (raw.startsWith("Vulkan device lost: ")) return "Vulkan 设备丢失：" + raw.slice(20)
        if (raw.startsWith("Loading ")) return "正在加载 " + raw.slice(8)
        if (raw.startsWith("Waiting to load ")) return "等待加载 " + raw.slice(16)
        if (raw.startsWith("Preparing ")) return "正在准备显示 " + raw.slice(10)
        return raw
    }

    function showToast(message, severity, durationMs) {
        toastText = formatStatus(message)
        toastSeverity = severity ?? "info"
        if (toastSeverity === "error" || durationMs === 0) {
            toastTimer.stop()
        } else {
            toastTimer.interval = durationMs ?? (toastSeverity === "warning" ? 5000 : 3500)
            toastTimer.restart()
        }
    }

    function showOutputStatus(message) {
        showToast(message, "info")
    }

    function guardActionLabel(kind) {
        if (kind === "unload") return "卸载模型"
        if (kind === "close") return "关闭窗口"
        return "打开新模型"
    }

    function executePendingGuardAction() {
        const kind = pendingGuardKind
        const payload = pendingGuardPayload
        pendingGuardKind = ""
        pendingGuardPayload = null
        if (kind === "openDialog") {
            modelFileDialog.open()
        } else if (kind === "openUrls") {
            appModel.openFiles(payload)
        } else if (kind === "openRecent") {
            appModel.openRecentFile(payload)
        } else if (kind === "unload") {
            appModel.unloadModel()
        } else if (kind === "close") {
            if (typeof windowCloseGuard !== "undefined")
                windowCloseGuard.confirmClose()
        }
    }

    function guardUnsavedEdits(kind, payload) {
        clearMovement()
        if (appModel.hasScene && appModel.gaussianEditsDirty) {
            pendingGuardKind = kind
            pendingGuardPayload = payload
            unsavedEditsDialog.actionLabel = guardActionLabel(kind)
            unsavedEditsDialog.open()
            return
        }
        pendingGuardKind = kind
        pendingGuardPayload = payload
        executePendingGuardAction()
    }

    function clearMovement() { heldKeys = ({}) }

    function movementKey(event, pressed) {
        const movement = [Qt.Key_W, Qt.Key_A, Qt.Key_S, Qt.Key_D, Qt.Key_Q, Qt.Key_E, Qt.Key_Shift]
        if (!viewportBridge.freeCamera || movement.indexOf(event.key) < 0)
            return false
        if (pressed && (event.modifiers & (Qt.ControlModifier | Qt.AltModifier | Qt.MetaModifier)))
            return false
        if (!event.isAutoRepeat) {
            const next = Object.assign({}, heldKeys)
            next[event.key] = pressed
            heldKeys = next
        }
        event.accepted = true
        root.autoOrbit = false
        return true
    }

    function switchCameraMode(free) {
        clearMovement()
        autoOrbit = false
        viewportBridge.freeCamera = free
        viewport.forceActiveFocus()
    }

    function moveCamera(seconds) {
        if (!moving || !viewport.activeFocus || !viewportBridge.freeCamera)
            return
        viewportBridge.moveCamera(Number(!!heldKeys[Qt.Key_D]) - Number(!!heldKeys[Qt.Key_A]),
                                  Number(!!heldKeys[Qt.Key_E]) - Number(!!heldKeys[Qt.Key_Q]),
                                  Number(!!heldKeys[Qt.Key_W]) - Number(!!heldKeys[Qt.Key_S]),
                                  seconds, !!heldKeys[Qt.Key_Shift])
    }

    Connections {
        target: root.Window.window
        function onActiveChanged() {
            if (!root.Window.window.active) {
                root.clearMovement()
                root.gaussianSelection?.cancelDrag()
            }
        }
    }
    Connections {
        target: typeof windowCloseGuard !== "undefined" ? windowCloseGuard : null
        function onCloseRequested() { root.guardUnsavedEdits("close", null) }
    }
    Connections {
        target: viewportBridge
        function onCameraModeChanged() { root.clearMovement() }
    }

    onPlayingChanged: lastTick = Date.now()
    onAutoOrbitChanged: lastTick = Date.now()
    onOrbitTimeChanged: {
        viewportBridge.orbitCamera((orbitTime - previousOrbitTime) * orbitDegreesPerSecond, 0)
        previousOrbitTime = orbitTime
    }

    function fitCamera() {
        clearMovement()
        autoOrbit = false
        viewportBridge.fitCamera()
    }

    function resetCamera() {
        clearMovement()
        autoOrbit = false
        viewportBridge.resetCamera()
    }

    function focusSelection() {
        const bounds = root.gaussianSelection?.selectionBounds
        if (!bounds || !bounds.minimum || !bounds.maximum) return false
        clearMovement()
        autoOrbit = false
        return viewportBridge.focusBounds(bounds.minimum[0], bounds.minimum[1], bounds.minimum[2],
                                          bounds.maximum[0], bounds.maximum[1], bounds.maximum[2])
    }

    FrameAnimation {
        running: (root.playing && appModel.hasScene && !appModel.timeline.active) || root.autoOrbit || root.moving
        onRunningChanged: if (running) root.lastTick = Date.now()
        onTriggered: {
            const now = Date.now()
            const seconds = (now - root.lastTick) / 1000
            if (root.playing && !appModel.timeline.active)
                root.sceneTime += seconds
            if (root.autoOrbit)
                root.orbitTime += seconds
            root.moveCamera(seconds)
            root.lastTick = now
        }
    }

    FileDialog {
        id: modelFileDialog
        objectName: "modelFileDialog"
        title: "打开高斯模型"
        nameFilters: ["高斯模型 (*.ply *.sog *.spz *.splat *.ksplat *.json *.gsseq *.fdu4d *.npz)", "FDU 4DGS (*.fdu4d)", "Dynamic 3D Gaussians (*.npz)", "PLY 序列 (*.gsseq *.json)", "PLY (*.ply)", "SOG (*.sog *.json)", "SPZ (*.spz)", "SPLAT / KSPLAT (*.splat *.ksplat)", "所有文件 (*)"]
        onVisibleChanged: if (visible) root.clearMovement()
        onAccepted: root.guardUnsavedEdits("openUrls", [selectedFile])
    }

    FileDialog {
        id: cameraExportDialog
        objectName: "cameraExportDialog"
        title: "导出相机参数"
        fileMode: FileDialog.SaveFile
        defaultSuffix: "json"
        nameFilters: ["相机参数 (*.json)"]
        onVisibleChanged: if (visible) root.clearMovement()
        onAccepted: { toastTimer.stop(); root.outputPending = true; cameraTools.exportCamera(selectedFile) }
    }
    FileDialog {
        id: screenshotDialog
        objectName: "screenshotDialog"
        title: "保存视口 PNG"
        fileMode: FileDialog.SaveFile
        defaultSuffix: "png"
        nameFilters: ["PNG 图像 (*.png)"]
        onVisibleChanged: if (visible) root.clearMovement()
        onAccepted: { toastTimer.stop(); root.outputPending = true; cameraTools.saveScreenshot(selectedFile) }
    }
    FileDialog {
        id: gaussianPlyDialog
        objectName: "gaussianPlyDialog"
        title: "导出高斯模型 PLY"
        fileMode: FileDialog.SaveFile
        defaultSuffix: "ply"
        nameFilters: ["高斯模型 PLY (*.ply)"]
        onVisibleChanged: if (visible) root.clearMovement()
        onAccepted: {
            if (!appModel.exportGaussianPly(selectedFile))
                root.showToast("视口未就绪，无法导出模型", "warning")
        }
    }

    // Tier-3 Window-Global Shortcuts
    Shortcut {
        sequences: [StandardKey.Open]
        enabled: !root.dialogOpen
        onActivated: root.guardUnsavedEdits("openDialog", null)
    }
    Shortcut {
        sequences: [StandardKey.Undo]
        enabled: root.globalShortcutsEnabled && root.sceneInteractive
                 && (root.gaussianSelection?.canUndo ?? false)
        onActivated: root.gaussianSelection.undo()
    }
    Shortcut {
        sequences: [StandardKey.Redo]
        enabled: root.globalShortcutsEnabled && root.sceneInteractive
                 && (root.gaussianSelection?.canRedo ?? false)
        onActivated: root.gaussianSelection.redo()
    }
    Shortcut {
        sequences: [StandardKey.Save]
        enabled: root.globalShortcutsEnabled && appModel.canSaveGaussianEdits
                 && appModel.gaussianEditsDirty
        onActivated: appModel.saveGaussianEditDocument()
    }
    Shortcut {
        sequence: "Delete"
        enabled: root.globalShortcutsEnabled && root.selectionMode && root.sceneInteractive
                 && (root.gaussianSelection?.count ?? 0) > 0 && !(root.gaussianSelection?.busy ?? false)
        onActivated: root.gaussianSelection.deleteSelection()
    }
    Shortcut {
        sequence: "H"
        enabled: root.globalShortcutsEnabled && root.selectionMode && root.sceneInteractive
                 && (root.gaussianSelection?.count ?? 0) > 0 && !(root.gaussianSelection?.busy ?? false)
        onActivated: root.gaussianSelection.hideSelection()
    }
    Shortcut {
        sequence: "Shift+H"
        enabled: root.globalShortcutsEnabled && root.selectionMode && root.sceneInteractive
                 && (root.gaussianSelection?.canRestoreVisibility ?? false)
        onActivated: root.gaussianSelection.restoreVisibility()
    }
    Shortcut {
        sequence: "B"
        enabled: root.globalShortcutsEnabled && root.gaussianSelection !== null && root.sceneInteractive
        onActivated: {
            root.selectionMode = !root.selectionMode
            root.clearMovement()
            if (root.selectionMode) {
                root.drawerTab = 0
                root.perfOpen = true
            }
        }
    }
    Shortcut {
        sequence: "Shift+F"
        enabled: root.globalShortcutsEnabled && root.selectionMode && root.sceneInteractive
                 && (root.gaussianSelection?.count ?? 0) > 0
        onActivated: root.focusSelection()
    }
    Shortcut {
        sequence: "L"
        enabled: root.globalShortcutsEnabled && root.selectionMode && root.sceneInteractive
        onActivated: {
            root.lassoTool = !root.lassoTool
            root.showToast(root.lassoTool ? "已切换为套索选区" : "已切换为矩形框选", "info", 1800)
        }
    }
    Shortcut {
        sequences: [StandardKey.SelectAll]
        enabled: root.globalShortcutsEnabled && root.selectionMode && root.sceneInteractive
                 && !(root.gaussianSelection?.busy ?? false)
        onActivated: root.gaussianSelection.selectAll()
    }
    Shortcut {
        sequence: "F"
        enabled: root.globalShortcutsEnabled && appModel.hasScene
        onActivated: root.fitCamera()
    }
    Shortcut {
        sequence: "R"
        enabled: root.globalShortcutsEnabled && appModel.hasScene
        onActivated: root.resetCamera()
    }
    Shortcut {
        sequence: "V"
        enabled: root.globalShortcutsEnabled
        onActivated: root.switchCameraMode(!viewportBridge.freeCamera)
    }
    Shortcut {
        sequence: "P"
        enabled: root.globalShortcutsEnabled && appModel.hasScene
        onActivated: {
            root.clearMovement()
            viewportBridge.orthographic = !viewportBridge.orthographic
            root.showToast(viewportBridge.orthographic ? "已切换为正交投影" : "已切换为透视投影", "info", 2000)
        }
    }
    Shortcut {
        sequence: "F1"
        enabled: !root.dialogOpen || shortcutHelpDialog.visible
        onActivated: shortcutHelpDialog.visible ? shortcutHelpDialog.close() : shortcutHelpDialog.open()
    }
    Shortcut {
        sequence: "?"
        enabled: (root.globalShortcutsEnabled && !root.dialogOpen) || shortcutHelpDialog.visible
        onActivated: shortcutHelpDialog.visible ? shortcutHelpDialog.close() : shortcutHelpDialog.open()
    }
    // Timeline global shortcuts
    Shortcut {
        sequence: "Space"
        enabled: root.globalShortcutsEnabled && !root.controlConsumesSpace && appModel.timeline.active
        onActivated: appModel.timeline.playing = !appModel.timeline.playing
    }
    Shortcut {
        sequence: "Left"
        autoRepeat: true
        enabled: root.globalShortcutsEnabled && !root.controlConsumesArrows && appModel.timeline.active
        onActivated: appModel.timeline.step(-1)
    }
    Shortcut {
        sequence: "Right"
        autoRepeat: true
        enabled: root.globalShortcutsEnabled && !root.controlConsumesArrows && appModel.timeline.active
        onActivated: appModel.timeline.step(1)
    }
    Shortcut {
        sequence: "Shift+Left"
        autoRepeat: true
        enabled: root.globalShortcutsEnabled && !root.controlConsumesArrows && appModel.timeline.active
        onActivated: appModel.timeline.step(-10)
    }
    Shortcut {
        sequence: "Shift+Right"
        autoRepeat: true
        enabled: root.globalShortcutsEnabled && !root.controlConsumesArrows && appModel.timeline.active
        onActivated: appModel.timeline.step(10)
    }
    Shortcut {
        sequence: "Home"
        enabled: root.globalShortcutsEnabled && appModel.timeline.active
        onActivated: appModel.timeline.seek(appModel.timeline.loopStartTime)
    }
    Shortcut {
        sequence: "End"
        enabled: root.globalShortcutsEnabled && appModel.timeline.active
        onActivated: appModel.timeline.seek(appModel.timeline.loopEndTime)
    }
    Shortcut {
        sequence: "["
        enabled: root.globalShortcutsEnabled && appModel.timeline.active
        onActivated: {
            if (appModel.timeline.setLoopStart(appModel.timeline.requestedTime))
                root.showToast("已设置循环起点：" + appModel.timeline.loopStartTime.toFixed(3) + " s", "info", 2200)
        }
    }
    Shortcut {
        sequence: "]"
        enabled: root.globalShortcutsEnabled && appModel.timeline.active
        onActivated: {
            if (appModel.timeline.setLoopEnd(appModel.timeline.requestedTime))
                root.showToast("已设置循环终点：" + appModel.timeline.loopEndTime.toFixed(3) + " s", "info", 2200)
        }
    }
    Shortcut {
        sequence: "\\"
        enabled: root.globalShortcutsEnabled && appModel.timeline.active
        onActivated: {
            appModel.timeline.clearLoopRange()
            root.showToast("已清除 A-B 循环范围", "info", 2200)
        }
    }
    Shortcut {
        sequence: "-"
        enabled: root.globalShortcutsEnabled && appModel.timeline.active
        onActivated: {
            appModel.timeline.playbackRate = appModel.timeline.playbackRate * 0.5
            root.showToast("播放倍速：" + appModel.timeline.playbackRate + "×", "info", 2000)
        }
    }
    Shortcut {
        sequence: "="
        enabled: root.globalShortcutsEnabled && appModel.timeline.active
        onActivated: {
            appModel.timeline.playbackRate = appModel.timeline.playbackRate * 2.0
            root.showToast("播放倍速：" + appModel.timeline.playbackRate + "×", "info", 2000)
        }
    }
    Shortcut {
        sequence: "0"
        enabled: root.globalShortcutsEnabled && appModel.timeline.active
        onActivated: {
            appModel.timeline.playbackRate = 1.0
            root.showToast("播放倍速：1×", "info", 2000)
        }
    }
    // Bookmarks 1-9 and Standard views Alt+1..6
    Instantiator {
        model: 9
        Shortcut {
            required property int index
            sequence: String(index + 1)
            enabled: root.globalShortcutsEnabled && index < cameraTools.bookmarks.length
            onActivated: {
                root.clearMovement()
                root.autoOrbit = false
                cameraTools.restoreBookmark(index)
            }
        }
    }
    Instantiator {
        model: 6
        Shortcut {
            required property int index
            sequence: "Alt+" + String(index + 1)
            enabled: root.globalShortcutsEnabled && appModel.hasScene
            onActivated: {
                root.clearMovement()
                root.autoOrbit = false
                viewportBridge.setStandardView(index, true)
            }
        }
    }

    Connections {
        target: cameraTools
        property string lastStatus: ""
        function onChanged() {
            const nextStatus = cameraTools.status
            if (root.outputPending) {
                const failed = nextStatus.startsWith("Save failed:") || nextStatus.indexOf("timed out") >= 0
                               || nextStatus.indexOf("failed") >= 0 || nextStatus.indexOf("Choose") >= 0
                               || nextStatus.indexOf("requires") >= 0 || nextStatus.indexOf("already") >= 0
                               || nextStatus.indexOf("beyond") >= 0 || nextStatus.indexOf("changed") >= 0
                root.showToast(nextStatus,
                               cameraTools.busy ? "info" : failed ? "error" : "success",
                               cameraTools.busy ? 0 : 3500)
                if (!cameraTools.busy)
                    root.outputPending = false
            } else if (nextStatus !== "" && nextStatus !== lastStatus && !cameraTools.busy) {
                const warn = nextStatus.startsWith("Up to ")
                root.showToast(nextStatus, warn ? "warning" : "success", 2800)
            }
            lastStatus = nextStatus
        }
    }
    Connections {
        target: root.gaussianSelection
        function onExportChanged() {
            const msg = root.gaussianSelection.exportStatus
            const failed = msg.indexOf("失败") >= 0 || msg.indexOf("繁忙") >= 0
            root.showToast(msg,
                           root.gaussianSelection.exporting ? "info" : failed ? "error" : "success",
                           root.gaussianSelection.exporting ? 0 : 4000)
        }
    }
    Connections {
        target: appModel
        property string lastEditStatus: ""
        function onChanged() {
            if (!appModel.hasScene)
                root.selectionMode = false
            const editMsg = appModel.gaussianEditStatus ?? ""
            if (editMsg !== "" && editMsg !== lastEditStatus) {
                const failed = editMsg.indexOf("失败") >= 0
                root.showToast(editMsg, failed ? "error" : "success", failed ? 0 : 3000)
            }
            lastEditStatus = editMsg
        }
    }
    Timer { id: toastTimer; interval: 3500; onTriggered: root.toastText = "" }
    Timer { id: flySpeedTimer; interval: 1500; onTriggered: root.flySpeedHudText = "" }

    Viewport {
        id: viewport
        objectName: "viewport"
        anchors.fill: parent
        anchors.bottomMargin: root.timelineHeight
        sceneTime: root.sceneTime
        bridge: viewportBridge
        onActiveFocusChanged: if (!activeFocus) root.clearMovement()
        Keys.onReleased: event => {
            if (root.gaussianSelection?.dragging) {
                if (event.key === Qt.Key_Shift)
                    root.gaussianSelection.setDragSnap(false)
                event.accepted = true
                return
            }
            root.movementKey(event, false)
        }
        Keys.onPressed: event => {
            // Tier-1: Drag-modal keys
            if (root.gaussianSelection?.dragging) {
                if (event.key === Qt.Key_Escape) {
                    root.gaussianSelection.cancelDrag()
                } else if (event.key === Qt.Key_Shift) {
                    root.gaussianSelection.setDragSnap(true)
                } else if (!event.isAutoRepeat && !(event.modifiers & (Qt.ControlModifier | Qt.AltModifier | Qt.MetaModifier))) {
                    if (event.key === Qt.Key_X) root.gaussianSelection.toggleDragAxis(0)
                    else if (event.key === Qt.Key_Y) root.gaussianSelection.toggleDragAxis(1)
                    else if (event.key === Qt.Key_Z) root.gaussianSelection.toggleDragAxis(2)
                }
                event.accepted = true
                return
            }
            // Tier-2: Viewport-focused continuous WASDQE movement (preserves focusStopsMovement contract)
            if (root.movementKey(event, true))
                return
            if (event.key === Qt.Key_Escape && !event.isAutoRepeat) {
                root.clearMovement()
                if (root.selectionMode && root.gaussianSelection && root.gaussianSelection.count > 0)
                    root.gaussianSelection.clear()
                else
                    focus = false
                event.accepted = true
            }
        }
        MouseArea {
            anchors.fill: parent
            acceptedButtons: Qt.LeftButton | Qt.RightButton | Qt.MiddleButton
            property point pressPosition
            property point lastPosition
            property bool panning: false
            property bool altFocusCandidate: false
            property bool dragged: false
            onPressed: mouse => {
                viewport.forceActiveFocus()
                if (root.gaussianSelection?.dragging) return
                root.autoOrbit = false
                pressPosition = Qt.point(mouse.x, mouse.y)
                lastPosition = pressPosition
                dragged = false
                altFocusCandidate = mouse.button === Qt.LeftButton && (mouse.modifiers & Qt.AltModifier) !== 0
                                    && !root.selectionMode && appModel.hasScene
                panning = mouse.button === Qt.MiddleButton
                    || (mouse.button === Qt.RightButton && !viewportBridge.freeCamera && !root.selectionMode)
                    || (mouse.button === Qt.LeftButton && (mouse.modifiers & Qt.ShiftModifier) !== 0)
            }
            onPositionChanged: mouse => {
                if (!pressed || root.gaussianSelection?.dragging) return
                if (!dragged && Math.hypot(mouse.x - pressPosition.x, mouse.y - pressPosition.y) >= 4)
                    dragged = true
                if (altFocusCandidate && !dragged)
                    return
                const dx = mouse.x - lastPosition.x
                const dy = mouse.y - lastPosition.y
                lastPosition = Qt.point(mouse.x, mouse.y)
                if (panning) {
                    const extent = Math.max(1, Math.min(width, height))
                    viewportBridge.panCamera(dx / extent, dy / extent)
                } else {
                    viewportBridge.orbitCamera(-dx * root.orbitDegreesPerPixel, dy * root.orbitDegreesPerPixel)
                }
            }
            onReleased: mouse => {
                if (altFocusCandidate && !dragged && appModel.hasScene) {
                    root.clearMovement()
                    root.autoOrbit = false
                    cameraTools.focusPointAt(mouse.x / Math.max(1, width), mouse.y / Math.max(1, height))
                }
                altFocusCandidate = false
            }
            onDoubleClicked: mouse => {
                if (mouse.modifiers & Qt.AltModifier) {
                    if (appModel.hasScene)
                        cameraTools.focusPointAt(mouse.x / Math.max(1, width), mouse.y / Math.max(1, height))
                } else {
                    root.fitCamera()
                }
            }
            onWheel: wheel => {
                if (root.gaussianSelection?.dragging) {
                    wheel.accepted = true
                    return
                }
                viewport.forceActiveFocus()
                root.autoOrbit = false
                const delta = wheel.pixelDelta.y !== 0 ? wheel.pixelDelta.y : wheel.angleDelta.y
                if (viewportBridge.freeCamera) {
                    viewportBridge.adjustFlySpeed(delta / root.wheelUnitsPerStep)
                    root.flySpeedHudText = "飞行速度 " + viewportBridge.flySpeedMultiplier.toFixed(2) + "×"
                    flySpeedTimer.restart()
                } else {
                    viewportBridge.zoomCamera(delta / root.wheelUnitsPerStep)
                }
                wheel.accepted = true
            }
        }
        Canvas {
            id: selectionBoxCanvas
            objectName: "gaussianSelectionBoxCanvas"
            anchors.fill: parent
            readonly property var edges: root.selectionMode && root.gaussianSelection
                                         ? root.gaussianSelection.selectionBoxEdges : []
            visible: edges.length > 0 && !(root.gaussianSelection?.dragging ?? false)
            onEdgesChanged: requestPaint()
            onVisibleChanged: if (visible) requestPaint()
            onWidthChanged: if (visible) requestPaint()
            onHeightChanged: if (visible) requestPaint()
            onPaint: {
                const ctx = getContext("2d")
                ctx.clearRect(0, 0, width, height)
                if (!visible || !edges.length)
                    return
                ctx.strokeStyle = "#99eabf69"
                ctx.lineWidth = 1.25
                ctx.beginPath()
                for (let i = 0; i < edges.length; ++i) {
                    const e = edges[i]
                    ctx.moveTo(e.x1 * width, e.y1 * height)
                    ctx.lineTo(e.x2 * width, e.y2 * height)
                }
                ctx.stroke()
            }
        }
        Repeater {
            model: root.selectionMode && root.gaussianSelection ? root.gaussianSelection.markers : []
            Rectangle {
                required property var modelData
                x: modelData.x * viewport.width - width / 2
                y: modelData.y * viewport.height - height / 2
                width: 6; height: 6; radius: 3
                color: "#eabf69"; border.color: "#131c25"
            }
        }
        Canvas {
            id: axisGuideCanvas
            anchors.fill: parent
            visible: (root.gaussianSelection?.dragging ?? false) && (root.gaussianSelection?.dragAxis ?? -1) >= 0
            readonly property int lockedAxis: root.gaussianSelection?.dragAxis ?? -1
            onVisibleChanged: if (visible) requestPaint()
            onLockedAxisChanged: if (visible) requestPaint()
            onPaint: {
                const ctx = getContext("2d")
                ctx.clearRect(0, 0, width, height)
                const axis = lockedAxis
                if (axis < 0 || !root.gaussianSelection)
                    return
                const pivot = root.gaussianSelection.pivot
                if (pivot.x < 0 || pivot.y < 0)
                    return
                const r = viewportBridge.cameraRight
                const d = viewportBridge.cameraDown
                const dx = axis === 0 ? r.x : axis === 1 ? r.y : r.z
                const dy = axis === 0 ? d.x : axis === 1 ? d.y : d.z
                const len = Math.hypot(dx, dy)
                if (len < 1e-3)
                    return
                const ux = dx / len
                const uy = dy / len
                const px = pivot.x * width
                const py = pivot.y * height
                const span = Math.hypot(width, height)
                ctx.strokeStyle = axis === 0 ? "#b8e06c75" : axis === 1 ? "#b898c379" : "#b861afef"
                ctx.lineWidth = 1.5
                ctx.beginPath()
                ctx.moveTo(px - ux * span, py - uy * span)
                ctx.lineTo(px + ux * span, py + uy * span)
                ctx.stroke()
            }
        }
        MouseArea {
            id: selectionInput
            objectName: "gaussianSelectionInput"
            anchors.fill: parent
            enabled: root.selectionMode && root.gaussianSelection !== null && root.sceneInteractive
            acceptedButtons: Qt.LeftButton
            cursorShape: enabled ? Qt.CrossCursor : Qt.ArrowCursor
            property point start
            property point end
            property var lassoPoints: []
            onPressed: mouse => {
                viewport.forceActiveFocus()
                root.clearMovement()
                root.autoOrbit = false
                appModel.timeline.playing = false
                start = Qt.point(mouse.x, mouse.y)
                end = start
                lassoPoints = root.lassoTool ? [start] : []
                lassoCanvas.requestPaint()
            }
            onPositionChanged: mouse => {
                if (!pressed) return
                end = Qt.point(mouse.x, mouse.y)
                if (root.lassoTool && lassoPoints.length > 0) {
                    const prev = lassoPoints[lassoPoints.length - 1]
                    if (Math.hypot(end.x - prev.x, end.y - prev.y) >= 4) {
                        lassoPoints = lassoPoints.concat([end])
                        lassoCanvas.requestPaint()
                    }
                }
            }
            onReleased: mouse => {
                end = Qt.point(mouse.x, mouse.y)
                const change = mouse.modifiers & Qt.AltModifier ? 2 : mouse.modifiers & Qt.ShiftModifier ? 1 : 0
                if (root.lassoTool && lassoPoints.length >= 3) {
                    const normalized = []
                    for (let i = 0; i < lassoPoints.length; ++i) {
                        normalized.push(Qt.point(lassoPoints[i].x / Math.max(1, width),
                                                 lassoPoints[i].y / Math.max(1, height)))
                    }
                    lassoPoints = []
                    lassoCanvas.requestPaint()
                    root.gaussianSelection.selectLasso(normalized, change)
                    return
                }
                lassoPoints = []
                lassoCanvas.requestPaint()
                const first = Qt.point(start.x / width, start.y / height)
                const last = Qt.point(end.x / width, end.y / height)
                const click = Math.hypot(end.x - start.x, end.y - start.y) < 4
                root.gaussianSelection.select(first, last, change, click ? 8 / Math.min(width, height) : 0)
            }
            Rectangle {
                visible: !root.lassoTool && selectionInput.pressed && width > 2 && height > 2
                x: Math.min(selectionInput.start.x, selectionInput.end.x)
                y: Math.min(selectionInput.start.y, selectionInput.end.y)
                width: Math.abs(selectionInput.end.x - selectionInput.start.x)
                height: Math.abs(selectionInput.end.y - selectionInput.start.y)
                color: "#28eabf69"; border.color: "#eabf69"
            }
            Canvas {
                id: lassoCanvas
                anchors.fill: parent
                visible: root.lassoTool && selectionInput.pressed && selectionInput.lassoPoints.length >= 2
                onPaint: {
                    const ctx = getContext("2d")
                    ctx.clearRect(0, 0, width, height)
                    const pts = selectionInput.lassoPoints
                    if (!visible || pts.length < 2)
                        return
                    ctx.beginPath()
                    ctx.moveTo(pts[0].x, pts[0].y)
                    for (let i = 1; i < pts.length; ++i)
                        ctx.lineTo(pts[i].x, pts[i].y)
                    ctx.closePath()
                    ctx.fillStyle = "#28eabf69"
                    ctx.fill()
                    ctx.strokeStyle = "#eabf69"
                    ctx.lineWidth = 1.5
                    ctx.stroke()
                }
            }
        }
        Item {
            id: editHandles
            readonly property var editor: root.gaussianSelection
            readonly property point pivot: editor?.pivot ?? Qt.point(-1, -1)
            visible: root.selectionMode && root.sceneInteractive && !(editor?.busy ?? false)
                     && !appModel.timeline.playing && !appModel.timeline.busy
                     && ((editor?.dragging ?? false) || (pivot.x >= 0 && pivot.y >= 0))
            x: pivot.x * viewport.width
            y: pivot.y * viewport.height
            onVisibleChanged: if (!visible) editor?.cancelDrag()
            Rectangle {
                x: -28; y: -28; width: 56; height: 56; radius: 28
                color: "transparent"; border.color: "#9deabf69"
            }
            Repeater {
                model: [
                    { name: "moveGaussianHandle", label: "平移选区", glyph: "✥", x: 0, y: 0 },
                    { name: "rotateGaussianHandle", label: "旋转选区", glyph: "↻", x: 0, y: -28 },
                    { name: "scaleGaussianHandle", label: "缩放选区", glyph: "↗", x: 20, y: 20 }
                ]
                MouseArea {
                    id: handle
                    required property int index
                    required property var modelData
                    objectName: modelData.name
                    width: 23; height: 23
                    x: modelData.x - width / 2
                    y: modelData.y - height / 2
                    hoverEnabled: true
                    acceptedButtons: Qt.LeftButton
                    preventStealing: true
                    cursorShape: pressed ? Qt.ClosedHandCursor : Qt.OpenHandCursor
                    Accessible.name: modelData.label
                    Accessible.role: Accessible.Button
                    property point nextPosition
                    property bool pendingMove: false
                    function position(mouse) {
                        const point = mapToItem(viewport, mouse.x, mouse.y)
                        return Qt.point(point.x / viewport.width, point.y / viewport.height)
                    }
                    onPressed: mouse => {
                        viewport.forceActiveFocus()
                        root.clearMovement()
                        root.autoOrbit = false
                        mouse.accepted = editHandles.editor.beginDrag(index, position(mouse))
                        if (mouse.accepted)
                            editHandles.editor.setDragSnap((mouse.modifiers & Qt.ShiftModifier) !== 0)
                    }
                    onPositionChanged: mouse => {
                        if (!pressed || !editHandles.editor.dragging) return
                        editHandles.editor.setDragSnap((mouse.modifiers & Qt.ShiftModifier) !== 0)
                        nextPosition = position(mouse)
                        pendingMove = true
                    }
                    onReleased: mouse => {
                        pendingMove = false
                        editHandles.editor.finishDrag(position(mouse))
                    }
                    onCanceled: {
                        pendingMove = false
                        editHandles.editor.cancelDrag()
                    }
                    Timer {
                        interval: 16
                        running: handle.pendingMove
                        onTriggered: {
                            handle.pendingMove = false
                            editHandles.editor.updateDrag(handle.nextPosition)
                        }
                    }
                    Rectangle {
                        anchors.fill: parent
                        radius: width / 2
                        color: handle.pressed || handle.containsMouse ? "#eabf69" : "#172430"
                        border.color: "#eabf69"
                        Text {
                            anchors.centerIn: parent
                            text: handle.modelData.glyph
                            color: handle.pressed || handle.containsMouse ? "#172430" : "#f3ce86"
                            font.pixelSize: 16
                        }
                    }
                }
            }
        }
    }

    // Empty state & Recent Files
    ColumnLayout {
        visible: !appModel.hasScene
        anchors.centerIn: parent
        width: Math.min(380, root.width - 80)
        spacing: 14
        BusyIndicator {
            Layout.alignment: Qt.AlignHCenter
            running: appModel.loading
            visible: running
        }
        Text {
            visible: appModel.loading
            Layout.alignment: Qt.AlignHCenter
            text: root.formatStatus(appModel.ioStatus)
            color: root.muted
            font.pixelSize: 12
        }
        UiButton {
            objectName: "cancelEmptyLoadButton"
            visible: appModel.loading
            Layout.alignment: Qt.AlignHCenter
            glyph: "X"; text: "取消加载"; outlined: true
            onClicked: appModel.cancelCurrentLoad()
        }
        UiButton {
            visible: !appModel.loading
            Layout.alignment: Qt.AlignHCenter
            text: "打开模型…"; glyph: "Cube"; primary: true; height: 42
            onClicked: root.guardUnsavedEdits("openDialog", null)
        }
        Text {
            visible: !appModel.loading
            Layout.alignment: Qt.AlignHCenter
            text: "支持 PLY · SOG · SPZ · SPLAT · FDU 4DGS · 动态 NPZ（也可直接拖入窗口）"
            color: root.muted
            font.pixelSize: 11
            horizontalAlignment: Text.AlignHCenter
            wrapMode: Text.WordWrap
            Layout.fillWidth: true
        }
        ColumnLayout {
            objectName: "recentFilesEmptyList"
            visible: !appModel.loading && appModel.recentFiles.length > 0
            Layout.fillWidth: true
            Layout.topMargin: 12
            spacing: 6
            RowLayout {
                Layout.fillWidth: true
                Text { text: "最近打开"; color: root.muted; font.pixelSize: 11; Layout.fillWidth: true }
                UiButton {
                    objectName: "clearRecentFilesButton"
                    text: "清除记录"; textSize: 11; height: 24
                    onClicked: appModel.clearRecentFiles()
                }
            }
            Rectangle { Layout.fillWidth: true; height: 1; color: root.rule }
            Repeater {
                model: appModel.recentFiles.slice(0, 6)
                UiButton {
                    required property var modelData
                    Layout.fillWidth: true
                    Layout.preferredHeight: 34
                    alignLeft: true
                    glyph: "Cube"
                    glyphSize: 16
                    text: modelData.name
                    onClicked: root.guardUnsavedEdits("openRecent", modelData.path)
                    ToolTip.visible: hovered
                    ToolTip.delay: 400
                    ToolTip.text: modelData.path
                }
            }
        }
    }

    // Unified Top Bar
    Rectangle {
        width: parent.width; height: 48; color: "#cc080e14"
        Rectangle { anchors.bottom: parent.bottom; width: parent.width; height: 1; color: root.rule }
        RowLayout {
            anchors.fill: parent; anchors.leftMargin: 20; anchors.rightMargin: 20; spacing: 12
            Text { text: "ORBELIO"; color: root.ink; font.pixelSize: 19; font.letterSpacing: 1.3 }
            Rectangle { width: 1; height: 17; color: "#59cddbe8" }
            UiButton {
                objectName: "sceneMenuButton"
                Layout.maximumWidth: 210
                text: appModel.modelName; glyph: "Cube"; alignLeft: true
                Accessible.name: "当前模型 " + appModel.modelName
                onClicked: sceneMenu.open()
                Menu {
                    id: sceneMenu
                    y: parent.height + 2; width: 230
                    palette.window: "#19212b"; palette.base: "#19212b"
                    palette.text: "#e2e8ee"; palette.windowText: "#e2e8ee"
                    palette.buttonText: "#e2e8ee"; palette.highlight: "#394132"
                    palette.highlightedText: "#ddb263"
                    background: Rectangle { color: "#19212b"; border.color: "#41505d"; radius: 3 }
                    MenuItem { text: "打开模型…"; onTriggered: root.guardUnsavedEdits("openDialog", null) }
                    Menu {
                        id: recentFilesMenu
                        objectName: "recentFilesMenu"
                        title: "最近打开"
                        enabled: appModel.recentFiles.length > 0
                        palette.window: "#19212b"; palette.base: "#19212b"
                        palette.text: "#e2e8ee"; palette.windowText: "#e2e8ee"
                        palette.highlight: "#394132"; palette.highlightedText: "#ddb263"
                        background: Rectangle { color: "#19212b"; border.color: "#41505d"; radius: 3 }
                        Instantiator {
                            model: appModel.recentFiles
                            delegate: MenuItem {
                                required property var modelData
                                text: modelData.name
                                onTriggered: root.guardUnsavedEdits("openRecent", modelData.path)
                            }
                            onObjectAdded: (index, object) => recentFilesMenu.insertItem(index, object)
                            onObjectRemoved: (index, object) => recentFilesMenu.removeItem(object)
                        }
                        MenuSeparator {}
                        MenuItem { text: "清除最近记录"; onTriggered: appModel.clearRecentFiles() }
                    }
                    MenuSeparator {}
                    MenuItem {
                        objectName: "inspectModelButton"
                        text: "模型属性"; enabled: appModel.hasScene
                        onTriggered: {
                            root.clearMovement()
                            root.drawerTab = 0
                            root.perfOpen = true
                        }
                    }
                    MenuItem {
                        objectName: "unloadModelButton"
                        text: "卸载模型"; enabled: appModel.hasScene || appModel.loading
                        onTriggered: root.guardUnsavedEdits("unload", null)
                    }
                }
            }
            UiButton {
                objectName: "openModelButton"
                text: "打开…"; glyph: "Cube"
                onClicked: root.guardUnsavedEdits("openDialog", null)
            }
            RowLayout {
                visible: appModel.loading && appModel.hasScene
                spacing: 6
                BusyIndicator { running: appModel.loading; Layout.preferredWidth: 18; Layout.preferredHeight: 18 }
                Text {
                    text: {
                        const name = appModel.loadingFileName || "模型"
                        const pct = appModel.uploadProgress >= 0 ? " " + Math.round(appModel.uploadProgress * 100) + "%" : ""
                        return "加载 " + name + pct
                    }
                    color: root.muted; font.pixelSize: 11; elide: Text.ElideMiddle
                    Layout.maximumWidth: 150
                }
                UiButton {
                    objectName: "cancelLoadButton"
                    glyph: "X"; glyphSize: 12; width: 22; height: 22
                    Accessible.name: "取消加载"
                    onClicked: appModel.cancelCurrentLoad()
                }
            }
            Rectangle { width: 1; height: 17; color: "#33cddbe8" }
            UiButton {
                objectName: "gaussianSelectionModeButton"
                text: root.selectionMode ? "选择" : "浏览"
                selected: root.selectionMode
                Layout.preferredWidth: 56
                enabled: root.gaussianSelection !== null && root.sceneInteractive
                onClicked: {
                    root.selectionMode = !root.selectionMode
                    root.clearMovement()
                    if (root.selectionMode) {
                        root.drawerTab = 0
                        root.perfOpen = true
                    }
                }
            }
            UiButton {
                objectName: "undoGaussianEditButton"
                text: "撤销"
                visible: root.selectionMode
                enabled: root.sceneInteractive && (root.gaussianSelection?.canUndo ?? false)
                onClicked: root.gaussianSelection.undo()
            }
            UiButton {
                objectName: "redoGaussianEditButton"
                text: "重做"
                visible: root.selectionMode
                enabled: root.sceneInteractive && (root.gaussianSelection?.canRedo ?? false)
                onClicked: root.gaussianSelection.redo()
            }
            Item { Layout.fillWidth: true }
            UiButton {
                objectName: "exportButton"
                glyph: "ArrowSquareOut"; text: "导出"
                enabled: appModel.hasScene && !cameraTools.busy
                onClicked: { root.clearMovement(); appModel.timeline.playing = false; exportDialog.open() }
            }
            UiButton {
                objectName: "bookmarksButton"
                glyph: "Camera"; width: 34; height: 34; circle: true
                selected: root.perfOpen && root.drawerTab === 1
                Accessible.name: "场景相机"
                onClicked: root.openDrawerTab(1)
            }
            UiButton {
                objectName: "performanceButton"
                glyph: "Pulse"; width: 34; height: 34; circle: true
                selected: root.perfOpen && root.drawerTab === 2
                Accessible.name: "性能检查"
                onClicked: root.openDrawerTab(2)
            }
            UiButton {
                objectName: "helpButton"
                text: "?"; textSize: 15; width: 34; height: 34; circle: true
                selected: shortcutHelpDialog.visible
                Accessible.name: "快捷键帮助"
                onClicked: {
                    root.clearMovement()
                    shortcutHelpDialog.visible ? shortcutHelpDialog.close() : shortcutHelpDialog.open()
                }
            }
        }
    }

    // 3D Orientation Axis Gizmo
    OrientationGizmo { editor: root }

    // Unified 3-Tab Right Drawer (模型 | 相机 | 性能)
    PerformancePanel { editor: root }

    // Real-time Drag HUD
    Rectangle {
        objectName: "gaussianDragHud"
        readonly property var hud: root.gaussianSelection?.dragHud ?? ({})
        visible: hud.active ?? false
        x: Math.max(26, (root.canvasWidth - width) / 2)
        y: 62
        z: 18
        width: Math.min(dragHudRow.implicitWidth + 24, Math.max(200, root.canvasWidth - 52))
        height: dragHudRow.implicitHeight + 14
        radius: 4
        color: "#ee161f29"
        border.color: (hud.axis ?? -1) === 0 ? "#e06c75"
                      : (hud.axis ?? -1) === 1 ? "#98c379"
                      : (hud.axis ?? -1) === 2 ? "#61afef"
                      : "#ddb263"
        RowLayout {
            id: dragHudRow
            anchors.centerIn: parent
            spacing: 12
            Text {
                text: (root.gaussianSelection?.dragReadout ?? "")
                color: root.ink
                font.pixelSize: 12
                font.family: "Consolas"
            }
            Text {
                text: (root.gaussianSelection?.dragHud?.hint ?? "")
                color: root.muted
                font.pixelSize: 11
            }
        }
    }

    // Fly speed HUD pill
    Rectangle {
        objectName: "flySpeedHud"
        visible: root.flySpeedHudText !== "" && !(root.gaussianSelection?.dragging ?? false)
        x: Math.max(26, (root.canvasWidth - width) / 2)
        anchors.bottom: parent.bottom
        anchors.bottomMargin: 66 + root.timelineHeight
        z: 15
        width: flySpeedLabel.implicitWidth + 20
        height: flySpeedLabel.implicitHeight + 12
        radius: 4
        color: "#e6161f29"
        border.color: "#55ddb263"
        Text {
            id: flySpeedLabel
            anchors.centerIn: parent
            text: root.flySpeedHudText
            color: "#ddb263"
            font.pixelSize: 12
            font.family: "Consolas"
        }
    }

    // Selection-mode bottom hint bar
    Rectangle {
        objectName: "selectionHintBar"
        visible: root.selectionMode && root.sceneInteractive
        x: Math.max(26, (root.canvasWidth - width) / 2)
        anchors.bottom: parent.bottom
        anchors.bottomMargin: (root.canvasWidth < 760 ? 68 : 24) + root.timelineHeight
        z: 10
        width: Math.min(selectionHintText.implicitWidth + 20, Math.max(220, root.canvasWidth - 52))
        height: 30
        radius: 4
        color: "#cc111820"
        border.color: "#33b2c4d5"
        Text {
            id: selectionHintText
            anchors.centerIn: parent
            width: parent.width - 16
            horizontalAlignment: Text.AlignHCenter
            elide: Text.ElideRight
            color: root.muted
            font.pixelSize: 11
            text: selectionInput.pressed
                  ? (root.lassoTool ? "拖动套索圈选高斯 · 松开闭合（Shift 加选 · Alt 减选）"
                                    : "拖动框选高斯 · 松开确认（Shift 加选 · Alt 减选）")
                  : (root.gaussianSelection?.dragging ?? false)
                    ? "拖动变换选区 · X/Y/Z 锁轴 · Shift 吸附 · Esc 取消"
                    : (root.gaussianSelection?.count ?? 0) > 0 && root.canvasWidth >= 900
                      ? (root.lassoTool ? "套索" : "框选") + " (L) · Shift 加选 · Alt 减选 · 右键环绕 · Ctrl+A 全选 · Shift+F 聚焦 · H 隐藏 · Del 删除"
                      : (root.lassoTool ? "左键套索" : "左键框选") + " (L 切换) · Shift 加选 · Alt 减选 · 右键环绕 · Esc 清空"
        }
    }

    // Bottom-right Camera Controls
    Row {
        anchors.right: parent.right
        anchors.rightMargin: root.perfOpen ? 345 : 26
        anchors.bottom: parent.bottom; anchors.bottomMargin: 24 + root.timelineHeight
        spacing: 12
        UiButton {
            objectName: "fitCameraButton"
            glyph: "FrameCorners"; Accessible.name: "适配场景 (F)"
            enabled: appModel.hasScene; onClicked: root.fitCamera()
        }
        UiButton {
            objectName: "resetCameraButton"
            glyph: "ArrowCounterClockwise"; Accessible.name: "重置相机 (R)"
            enabled: appModel.hasScene; onClicked: root.resetCamera()
        }
        ComboBox {
            id: cameraModeSelector
            objectName: "cameraModeSelector"
            width: 100; height: 32
            Accessible.name: "相机模式"
            model: ["环绕", "自由"]
            currentIndex: viewportBridge.freeCamera ? 1 : 0
            onActivated: root.switchCameraMode(currentIndex === 1)
            contentItem: Text {
                text: cameraModeSelector.displayText; color: "#ddb263"; font.pixelSize: 13
                leftPadding: 10; verticalAlignment: Text.AlignVCenter
            }
            indicator: Image {
                source: "assets/icons/CaretDown.png"; width: 16; height: 16
                x: parent.width - width - 8; y: (parent.height - height) / 2
            }
            background: Rectangle { color: "#b0111820"; radius: 3; border.color: cameraModeSelector.visualFocus ? "#ddb263" : "#41505d" }
            delegate: ItemDelegate {
                required property string modelData
                required property int index
                width: cameraModeSelector.width
                contentItem: Text { text: modelData; color: "#e2e8ee"; font.pixelSize: 13 }
                background: Rectangle { color: parent.highlighted ? "#394132" : "#19212b" }
                highlighted: cameraModeSelector.highlightedIndex === index
            }
            popup: Popup {
                y: -implicitHeight - 4; width: cameraModeSelector.width; padding: 1
                implicitHeight: contentItem.implicitHeight + 2
                contentItem: ListView {
                    clip: true; implicitHeight: contentHeight
                    model: cameraModeSelector.popup.visible ? cameraModeSelector.delegateModel : null
                    currentIndex: cameraModeSelector.highlightedIndex
                }
                background: Rectangle { color: "#19212b"; border.color: "#41505d"; radius: 3 }
            }
        }
        UiButton {
            objectName: "autoOrbitToggle"
            glyph: "ArrowClockwise"; Accessible.name: "自动环绕"
            selected: root.autoOrbit; checkable: true; checked: root.autoOrbit
            enabled: appModel.hasScene && !viewportBridge.freeCamera
            onToggled: root.autoOrbit = checked
        }
    }

    // Unified Top-Center Severity-Coded Toast Banner
    ToastBanner {
        id: toastBanner
        editor: root
        readonly property bool loadError: appModel.loadState === "Error"
        readonly property bool timelineError: appModel.timeline.error !== ""
        text: loadError ? root.formatStatus(appModel.ioStatus)
              : timelineError ? root.formatStatus(appModel.timeline.error)
              : root.toastText
        severity: (loadError || timelineError) ? "error" : root.toastSeverity
        showOpenAction: loadError
        dismissible: (loadError && appModel.hasScene) || (!loadError && !timelineError && root.toastText !== "")
        onOpenRequested: root.guardUnsavedEdits("openDialog", null)
        onDismissed: {
            if (loadError)
                appModel.dismissError()
            else
                root.toastText = ""
        }
    }

    ExportDialog {
        id: exportDialog
        editor: root
        onCameraRequested: cameraExportDialog.open()
        onScreenshotRequested: screenshotDialog.open()
        onGaussianPlyRequested: gaussianPlyDialog.open()
    }
    ShortcutHelpOverlay {
        id: shortcutHelpDialog
        editor: root
    }
    UnsavedEditsDialog {
        id: unsavedEditsDialog
        editor: root
        onSaveAndContinueRequested: {
            if (appModel.saveGaussianEditDocument()) {
                unsavedEditsDialog.close()
                root.executePendingGuardAction()
            }
        }
        onExportPlyRequested: {
            root.pendingGuardKind = ""
            root.pendingGuardPayload = null
            gaussianPlyDialog.open()
        }
        onDiscardRequested: root.executePendingGuardAction()
        onCancelled: {
            root.pendingGuardKind = ""
            root.pendingGuardPayload = null
        }
    }
    SequenceTimeline { id: sequenceTimeline; editor: root }
    DropArea {
        id: modelDrop
        objectName: "modelDropArea"
        anchors.fill: parent
        onEntered: drag => { drag.accepted = drag.hasUrls }
        onDropped: drop => {
            if (drop.hasUrls) {
                const urls = drop.urls.slice()
                drop.acceptProposedAction()
                root.guardUnsavedEdits("openUrls", urls)
            }
        }
    }
    Rectangle {
        anchors.fill: parent; visible: modelDrop.containsDrag
        color: "#b00c1119"; border.color: "#ddb263"; border.width: 2
        Text { anchors.centerIn: parent; text: "松开以打开模型"; color: root.ink; font.pixelSize: 22 }
    }
}
