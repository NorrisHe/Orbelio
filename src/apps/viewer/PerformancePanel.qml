import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

Rectangle {
    id: panel
    required property var editor
    property bool resources: false
    property var perf: appModel.performance
    readonly property var sequenceStats: appModel.timeline.statistics
    readonly property int currentTab: ("drawerTab" in editor) ? editor.drawerTab : (editor.inspectorOpen ? 0 : 2)
    function selectTab(tab) {
        if ("drawerTab" in editor)
            editor.drawerTab = tab
        editor.inspectorOpen = (tab === 0)
    }
    readonly property var timings: [
        ["CPU 完成帧", "completeFrameMs"], ["完成帧间隔", "completedIntervalMs"],
        ["Qt 送显间隔", "presentationIntervalMs"],
        ["CPU 引擎（含等待）", "engineBlockingMs"], ["CPU Qt 合成区间", "qtCompositionCpuSpanMs"],
        ["后端等待", "backendWaitMs"], ["Qt 完成等待", "qtCompletionWaitMs"],
        ["全部 GPU 等待", "allGpuWaitsMs"], ["查询读回", "queryReadbackCpuMs"],
        ["CPU 时间条件化", "temporalEvaluationCpuMs"],
        ["GPU 预处理", "gpuPreprocessMs"], ["GPU 深度排序", "gpuDepthSortMs"],
        ["GPU 光栅", "gpuRasterMs"], ["GPU 图像合成", "gpuImageComposeMs"],
        ["GPU GS 阶段合计", "gpuGsStagesMs"]
    ]
    readonly property var allocations: [
        ["CPU 可用上限", "CPU usable maximum"], ["CPU 可申请上限", "CPU application maximum"],
        ["CPU 当前需求", "CPU required"], ["CPU 已分配", "CPU allocated"],
        ["GPU 可用上限", "GPU usable maximum"], ["GPU 模型可申请上限", "GPU model application maximum"],
        ["GPU 模型与上传需求", "GPU model required"],
        ["GPU 预览常驻 / 上限", "GPU preview resident / limit"],
        ["GPU 预览页 / 驱逐", "GPU preview pages / evictions"],
        ["模型", "Model buffers"], ["预处理", "Preprocess buffers"],
        ["排序临时资源", "Sort scratch"], ["像素与视口目标", "Pixel buffers + target"],
        ["统计与截图", "Statistics / capture"], ["GS 预留 / 扩容", "GS reserved / growths"],
        ["VMA 使用 / 预留", "VMA used / reserved"], ["VMA 使用峰值", "VMA used peak"],
        ["输入使用 / 预留", "Input active / reserved"], ["输入峰值 / 分配", "Input peak / allocations"],
        ["CPU 场景与队列", "CPU scenes + queued"], ["GPU 预算", "GPU allocation limit"],
        ["GS 分配 / 复用", "GS allocations / reuse"], ["图像创建 / 扩容", "Image creates / growths"]
    ]
    objectName: "performancePanel"
    Accessible.name: "侧边工具面板"
    visible: editor.perfOpen
    width: 320
    anchors.right: parent.right
    y: 57
    height: editor.height - y - editor.timelineHeight
    color: "#f5111820"
    border.color: "#30a1b4c6"
    function metric(rows, key) {
        const value = (rows || {})[key]
        if (value == null || value === "Unavailable" || value === "unavailable")
            return "不可用"
        if (value === "Automatic")
            return "自动"
        return value
    }
    function sequenceTiming(key) {
        const value = sequenceStats[key]
        return value && value.samples > 0 ? Number(value.p50).toFixed(2) + " / " + Number(value.p95).toFixed(2) + " ms" : "不可用"
    }
    function cacheSize() {
        return sequenceStats.cacheBytes == null ? "不适用" : (sequenceStats.cacheBytes / 1048576).toFixed(1) + " / " + (sequenceStats.cacheCapacityBytes / 1048576).toFixed(1) + " MiB"
    }
    ScrollView {
        anchors.fill: parent; anchors.margins: 21
        contentWidth: availableWidth; clip: true
        ColumnLayout {
            width: panel.width - 42
            spacing: 16
            RowLayout {
                Layout.fillWidth: true
                Item { Layout.fillWidth: true }
                UiButton {
                    objectName: "closePerformanceButton"
                    glyph: "X"; Accessible.name: "关闭面板"; width: 23; height: 23; glyphSize: 18
                    onClicked: editor.perfOpen = false
                }
            }
            RowLayout {
                Layout.fillWidth: true; spacing: 0
                UiButton { objectName: "inspectorTab"; text: "模型"; selected: panel.currentTab === 0; underlined: true; Layout.fillWidth: true; onClicked: panel.selectTab(0) }
                UiButton { objectName: "cameraTab"; text: "相机"; selected: panel.currentTab === 1; underlined: true; Layout.fillWidth: true; onClicked: panel.selectTab(1) }
                UiButton { objectName: "performanceTab"; text: "性能"; selected: panel.currentTab === 2; underlined: true; Layout.fillWidth: true; onClicked: panel.selectTab(2) }
            }
            InspectorPanel { editor: panel.editor; Layout.fillWidth: true; visible: panel.currentTab === 0 }
            BookmarksPanel { editor: panel.editor; Layout.fillWidth: true; visible: panel.currentTab === 1 }
            ColumnLayout {
                Layout.fillWidth: true; spacing: 16; visible: panel.currentTab === 2
            Row {
                spacing: 10
                Text {
                    id: fpsValue
                    objectName: "fpsValue"
                    width: 150
                    text: panel.perf.fps == null ? "—" : Number(panel.perf.fps).toFixed(1)
                    Accessible.name: panel.perf.fps == null ? "FPS 不可用，尚无有效完成帧" : text + " FPS"
                    color: editor.ink; font.pixelSize: 40; font.weight: Font.Light
                }
                Text { objectName: "fpsUnit"; text: "FPS"; color: editor.muted; font.pixelSize: 12; anchors.baseline: fpsValue.baseline }
            }
            RowLayout {
                Layout.fillWidth: true; spacing: 0
                UiButton { text: "概览"; selected: !panel.resources; underlined: true; Layout.fillWidth: true; onClicked: panel.resources = false }
                UiButton { text: "资源"; selected: panel.resources; underlined: true; Layout.fillWidth: true; onClicked: panel.resources = true }
            }
            RowLayout {
                Layout.fillWidth: true
                Text { text: "每帧高斯上限"; color: editor.muted; font.pixelSize: 11; Layout.fillWidth: true }
                SpinBox {
                    objectName: "renderSplatBudget"
                    Accessible.name: "每帧高斯上限，零为不限"
                    implicitWidth: 140; implicitHeight: 32
                    font.pixelSize: 12; font.family: "Consolas"
                    Layout.preferredWidth: 140; Layout.minimumWidth: 140; Layout.maximumWidth: 140
                    from: 0; to: 8000000; stepSize: 50000; editable: true
                    palette.base: "#111820"; palette.text: editor.ink
                    palette.button: "#1a2430"; palette.buttonText: editor.ink
                    value: appModel.maxGaussians
                    textFromValue: function(value) { return value === 0 ? "不限" : String(value) }
                    valueFromText: function(text) {
                        const trimmed = text.trim()
                        if (trimmed === "不限") return 0
                        const parsed = Number(trimmed)
                        return Number.isFinite(parsed) && parsed >= 0 ? Math.round(parsed) : value
                    }
                    onValueModified: appModel.maxGaussians = value
                }
            }
            RowLayout {
                Layout.fillWidth: true
                Text { text: "每帧上传"; color: editor.muted; font.pixelSize: 11; Layout.fillWidth: true }
                SpinBox {
                    objectName: "renderUploadBatch"
                    Accessible.name: "每帧上传高斯数，零为不限"
                    implicitWidth: 140; implicitHeight: 32
                    font.pixelSize: 12; font.family: "Consolas"
                    Layout.preferredWidth: 140; Layout.minimumWidth: 140; Layout.maximumWidth: 140
                    from: 0; to: 8000000; stepSize: 32768; editable: true
                    palette.base: "#111820"; palette.text: editor.ink
                    palette.button: "#1a2430"; palette.buttonText: editor.ink
                    value: appModel.uploadGaussiansPerFrame
                    textFromValue: function(value) { return value === 0 ? "不限" : String(value) }
                    valueFromText: function(text) {
                        const trimmed = text.trim()
                        if (trimmed === "不限") return 0
                        const parsed = Number(trimmed)
                        return Number.isFinite(parsed) && parsed >= 0 ? Math.round(parsed) : value
                    }
                    onValueModified: appModel.uploadGaussiansPerFrame = value
                }
            }
            RowLayout {
                objectName: "renderBudgetProgress"
                Layout.fillWidth: true
                Text {
                    text: panel.perf.refining ? "上传中" : panel.perf.reducedPlyPreview ? "预算预览" : "已提交"
                    color: editor.muted; font.pixelSize: 11; Layout.fillWidth: true
                }
                Text {
                    Layout.preferredWidth: 150; horizontalAlignment: Text.AlignRight
                    text: (panel.perf.submittedGaussians ?? 0) + " / " + (panel.perf.budgetedGaussians ?? 0)
                    Accessible.name: "已提交和目标高斯数"
                    color: editor.muted; font.pixelSize: 11; font.family: "Consolas"
                }
            }
            RowLayout {
                visible: !panel.resources
                Layout.fillWidth: true; Layout.topMargin: 8
                Text { text: "p50 / p95 · ms"; color: editor.muted; font.pixelSize: 11; Layout.fillWidth: true }
                Text { text: (panel.perf.samples ?? 0) + " / 120 帧"; color: editor.muted; font.pixelSize: 11 }
            }
            Repeater {
                model: panel.resources ? panel.allocations : panel.timings
                RowLayout {
                    required property var modelData
                    Layout.fillWidth: true
                    Text { text: modelData[0]; color: editor.muted; font.pixelSize: 11; Layout.fillWidth: true }
                    Text {
                        text: panel.metric(panel.resources ? panel.perf.resourceRows : panel.perf.timingRows, modelData[1])
                        color: editor.ink; font.pixelSize: 11; font.family: "Consolas"
                    }
                }
            }
            Rectangle { height: 1; Layout.fillWidth: true; color: editor.rule }
            Repeater {
                model: [["Gaussian", "gaussians"], ["可见", "visible"]]
                RowLayout {
                    required property var modelData
                    Layout.fillWidth: true
                    Text { text: modelData[0]; color: editor.muted; font.pixelSize: 11; Layout.fillWidth: true }
                    Text { text: panel.metric(panel.perf, modelData[1]); color: editor.ink; font.pixelSize: 11; font.family: "Consolas" }
                }
            }
            Text {
                Layout.fillWidth: true; Layout.topMargin: 6
                text: appModel.gpuName; wrapMode: Text.WordWrap
                color: editor.muted; font.pixelSize: 11
            }
            ColumnLayout {
                visible: appModel.timeline.active; Layout.fillWidth: true; spacing: 16
                Rectangle { height: 1; Layout.fillWidth: true; color: editor.rule }
                Repeater {
                    model: [["缓存使用 / 容量", "cacheSize"],
                            ["缓存命中 / 查询", "cacheHits"],
                            ["Seek 可见 p50/p95", "seekFirstVisibleMs"],
                            ["Seek 就绪 p50/p95", "seekTargetReadyMs"],
                            ["Seek 有效样本", "seekSamples"],
                            ["读取队列", "workerQueueMs"],
                            ["文件读取", "readMs"],
                            ["解码与关联资源", "decodeMs"],
                            ["完成回调队列", "completionQueueMs"],
                            ["加载总耗时", "loadTotalMs"]]
                    RowLayout {
                        required property var modelData
                        Layout.fillWidth: true
                        Text { text: modelData[0]; color: editor.muted; font.pixelSize: 11; Layout.fillWidth: true; elide: Text.ElideRight }
                        Text {
                            text: modelData[1] === "cacheSize" ? panel.cacheSize() :
                                  modelData[1] === "cacheHits" ? (panel.sequenceStats.cacheLookups == null ? "不适用" : panel.sequenceStats.cacheHits + " / " + panel.sequenceStats.cacheLookups) :
                                  modelData[1] === "seekSamples" ? ((panel.sequenceStats.seekTargetReadyMs?.samples ?? 0) + " / 120") :
                                  panel.sequenceTiming(modelData[1])
                            color: editor.ink; font.pixelSize: 11; font.family: "Consolas"
                            Layout.preferredWidth: 158; Layout.minimumWidth: 158; Layout.maximumWidth: 158
                            horizontalAlignment: Text.AlignRight
                        }
                    }
                }
            }
            }
        }
    }
}
