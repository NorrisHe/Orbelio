import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

Popup {
    id: dialog
    required property var editor
    objectName: "shortcutHelpDialog"
    width: Math.min(600, editor.width - 48)
    height: Math.min(content.implicitHeight + 48, editor.height - 48)
    anchors.centerIn: parent
    modal: true
    focus: true
    padding: 24
    closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside
    onOpened: editor.clearMovement()

    background: Rectangle {
        color: "#f5111820"
        border.color: "#38a1b4c6"
        radius: 6
    }
    Overlay.modal: Rectangle { color: "#7a000000" }

    readonly property var sections: [
        {
            title: "相机导航",
            items: [
                ["左键拖拽", "环绕 / 视角转向"],
                ["中键 / 右键 / Shift+左键", "平移视口"],
                ["滚轮", "缩放（自由模式调飞行速度）"],
                ["双击 / Alt+点击", "适配场景 / 聚焦点击处"],
                ["W A S D Q E", "自由飞行移动（Shift 加速）"],
                ["V / P", "切换环绕/自由 · 透视/正交"],
                ["F / R", "适配场景 / 重置相机"],
                ["1 – 9 / Alt+1–6", "恢复书签 / 标准六视图"]
            ]
        },
        {
            title: "高斯选区与编辑",
            items: [
                ["B / L", "切换选择模式 / 切换框选与套索"],
                ["左键框选或套索", "替换选区（Shift 加选 · Alt 减选）"],
                ["Ctrl+A / 右键拖拽", "全选可见高斯 / 选区模式下环绕视口"],
                ["X / Y / Z", "拖拽手柄时锁定世界轴"],
                ["Shift（拖拽中）", "步进吸附（15° / 0.1×）"],
                ["Shift+F / Esc", "聚焦选区 / 取消拖拽或清空选区"],
                ["H / Shift+H / Del", "隐藏 / 恢复可见性 / 删除选区"],
                ["Ctrl+Z / Ctrl+Y / Ctrl+S", "撤销 / 重做 / 保存编辑"]
            ]
        },
        {
            title: "序列时间轴",
            items: [
                ["Space", "播放 / 暂停"],
                ["← / → (Shift)", "逐帧 / 步进 10 帧"],
                ["Home / End", "跳至循环起点 / 终点"],
                ["[ / ] / \\", "设 A-B 循环起点 / 终点 / 清除"],
                ["- / = / 0", "降速 / 增速 / 恢复 1×"]
            ]
        },
        {
            title: "文件与界面",
            items: [
                ["Ctrl+O / 拖放文件", "打开高斯模型"],
                ["? / F1", "打开或关闭本快捷键说明"]
            ]
        }
    ]

    ScrollView {
        anchors.fill: parent
        contentWidth: availableWidth
        clip: true
        ColumnLayout {
            id: content
            Accessible.name: "快捷键与操作说明"
            width: dialog.availableWidth
            spacing: 16

            RowLayout {
                Layout.fillWidth: true
                Text {
                    text: "快捷键与操作说明"
                    color: editor.ink
                    font.pixelSize: 16
                    font.weight: Font.Medium
                    Layout.fillWidth: true
                }
                UiButton {
                    objectName: "closeShortcutHelpButton"
                    glyph: "X"; width: 24; height: 24; glyphSize: 16
                    Accessible.name: "关闭快捷键说明"
                    onClicked: dialog.close()
                }
            }

            GridLayout {
                Layout.fillWidth: true
                columns: dialog.width >= 520 ? 2 : 1
                columnSpacing: 24
                rowSpacing: 16

                Repeater {
                    model: dialog.sections
                    ColumnLayout {
                        required property var modelData
                        Layout.fillWidth: true
                        Layout.alignment: Qt.AlignTop
                        spacing: 6

                        Text {
                            text: modelData.title
                            color: "#ddb263"
                            font.pixelSize: 12
                            font.weight: Font.DemiBold
                        }
                        Rectangle { Layout.fillWidth: true; height: 1; color: editor.rule }
                        Repeater {
                            model: modelData.items
                            RowLayout {
                                required property var modelData
                                Layout.fillWidth: true
                                spacing: 8
                                Text {
                                    text: modelData[0]
                                    color: editor.ink
                                    font.pixelSize: 11
                                    font.family: "Consolas"
                                }
                                Item { Layout.fillWidth: true }
                                Text {
                                    text: modelData[1]
                                    color: editor.muted
                                    font.pixelSize: 11
                                    horizontalAlignment: Text.AlignRight
                                }
                            }
                        }
                    }
                }
            }
        }
    }
}
