import QtQuick
import QtQuick.Controls

Rectangle {
    id: bar
    required property var editor
    property var timeline: appModel.timeline
    objectName: "sequenceTimeline"
    visible: timeline.active
    height: 100
    anchors.left: parent.left
    anchors.right: parent.right
    anchors.bottom: parent.bottom
    color: "#f5111820"
    function displayTime(seconds) {
        return Math.abs(seconds) < 10000000 ? seconds.toFixed(6) : seconds.toExponential(6)
    }
    function formatRate(rate) {
        const value = rate ?? 1
        return (Math.abs(value - Math.round(value)) < 0.001 ? Math.round(value) : Number(value.toFixed(2))) + "×"
    }
    Rectangle { width: parent.width; height: 1; color: editor.rule }
    Item {
        objectName: "sequenceControlRow"
        anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
        anchors.leftMargin: 26; anchors.rightMargin: 26; anchors.topMargin: 12
        height: 32
        Row {
            objectName: "sequenceTransport"
            anchors.left: parent.left
            width: 269; height: 32; spacing: 0
            Row {
                height: 32; spacing: 6
                UiButton {
                    objectName: "sequencePreviousButton"
                    width: 28; height: 32
                    glyph: "SkipBack"; Accessible.name: "上一帧"
                    enabled: timeline.frameCount > 0; onClicked: timeline.step(-1)
                }
                UiButton {
                    objectName: "sequencePlayButton"
                    width: 28; height: 32
                    glyph: timeline.playing ? "Pause" : "Play"
                    Accessible.name: timeline.playing ? "暂停" : "播放"
                    selected: timeline.playing
                    onClicked: timeline.playing = !timeline.playing
                }
                UiButton {
                    objectName: "sequenceNextButton"
                    width: 28; height: 32
                    glyph: "SkipForward"; Accessible.name: "下一帧"
                    enabled: timeline.frameCount > 0; onClicked: timeline.step(1)
                }
                UiButton {
                    objectName: "sequenceLoopButton"
                    width: 28; height: 32
                    glyph: "ArrowClockwise"; Accessible.name: "循环播放"
                    checkable: true; checked: timeline.looping; selected: checked
                    onToggled: timeline.looping = checked
                }
            }
            Item {
                width: 13; height: 32
                Rectangle {
                    anchors.centerIn: parent
                    width: 1; height: 16
                    color: editor.rule
                }
            }
            Row {
                height: 32; spacing: 4
                UiButton {
                    objectName: "sequenceRateButton"
                    width: 42; height: 32
                    text: bar.formatRate(timeline.playbackRate)
                    textSize: 11
                    selected: Math.abs((timeline.playbackRate ?? 1) - 1) > 0.001
                    Accessible.name: "播放倍速"
                    onClicked: timeline.cyclePlaybackRate()
                }
                UiButton {
                    objectName: "sequenceLoopStartButton"
                    width: 24; height: 32
                    text: "["
                    textSize: 12
                    selected: timeline.hasLoopRange ?? false
                    Accessible.name: "设置循环起点"
                    onClicked: timeline.setLoopStart(timeline.requestedTime)
                }
                UiButton {
                    objectName: "sequenceLoopEndButton"
                    width: 24; height: 32
                    text: "]"
                    textSize: 12
                    selected: timeline.hasLoopRange ?? false
                    Accessible.name: "设置循环终点"
                    onClicked: timeline.setLoopEnd(timeline.requestedTime)
                }
                UiButton {
                    objectName: "sequenceLoopClearButton"
                    width: 24; height: 32
                    glyph: "X"; glyphSize: 12
                    Accessible.name: "清除 A-B 循环"
                    enabled: timeline.hasLoopRange ?? false
                    onClicked: timeline.clearLoopRange()
                }
            }
        }
        Row {
            objectName: "sequenceReadout"
            anchors.right: parent.right
            width: 440; height: 32; spacing: 6
            TextField {
                id: requestedField
                objectName: "sequenceTimeField"
                Accessible.name: "请求时间（秒）"
                width: 132; height: 30; anchors.verticalCenter: parent.verticalCenter
                property bool userEdited: false
                color: editor.ink; font.pixelSize: 12; font.family: "Consolas"
                horizontalAlignment: TextInput.AlignRight
                selectByMouse: true
                validator: DoubleValidator { bottom: bar.timeline.startTime; top: bar.timeline.endTime; notation: DoubleValidator.StandardNotation; locale: "C" }
                background: Rectangle { color: "#111820"; border.color: requestedField.activeFocus ? "#ddb263" : "#41505d"; radius: 3 }
                Binding {
                    target: requestedField; property: "text"
                    value: requestedField.activeFocus ? String(bar.timeline.requestedTime) : bar.displayTime(bar.timeline.requestedTime)
                    when: !requestedField.userEdited
                    restoreMode: Binding.RestoreNone
                }
                onTextEdited: userEdited = true
                onActiveFocusChanged: if (!activeFocus) userEdited = false
                Keys.onEscapePressed: {
                    userEdited = false
                    focus = false
                }
                onEditingFinished: {
                    const value = Number(text)
                    const commit = userEdited && text.trim() && Number.isFinite(value)
                    userEdited = false
                    if (commit) bar.timeline.seek(value)
                    focus = false
                }
            }
            Text { width: 8; anchors.verticalCenter: parent.verticalCenter; text: "s"; color: editor.muted; font.pixelSize: 12 }
            Item {
                objectName: "sequenceBusySlot"
                width: 22; height: 22; anchors.verticalCenter: parent.verticalCenter
                BusyIndicator { objectName: "sequenceBusyIndicator"; anchors.fill: parent; running: timeline.busy; visible: running }
            }
            Row {
                objectName: "sequenceDisplayedFrame"
                width: 260; height: 32; spacing: 5
                property string text: "→ " + String(timeline.frameTime) + " s · " + (timeline.frameIndex + 1) + " / " + timeline.frameCount
                Accessible.name: "实际帧 " + (timeline.frameIndex + 1) + "，时间 " + timeline.frameTime + " 秒"
                Text { width: 10; anchors.verticalCenter: parent.verticalCenter; text: "→"; color: editor.muted; font.pixelSize: 12 }
                Text {
                    objectName: "sequenceActualTime"
                    width: 100; anchors.verticalCenter: parent.verticalCenter
                    text: bar.displayTime(timeline.frameTime)
                    horizontalAlignment: Text.AlignRight
                    color: editor.muted; font.pixelSize: 12; font.family: "Consolas"
                }
                Text { width: 8; anchors.verticalCenter: parent.verticalCenter; text: "s"; color: editor.muted; font.pixelSize: 12 }
                Text { width: 8; anchors.verticalCenter: parent.verticalCenter; text: "·"; color: editor.muted; font.pixelSize: 12 }
                Text {
                    objectName: "sequenceActualIndex"
                    width: 46; anchors.verticalCenter: parent.verticalCenter
                    text: timeline.frameIndex + 1; horizontalAlignment: Text.AlignRight
                    color: editor.muted; font.pixelSize: 12; font.family: "Consolas"
                }
                Text { width: 8; anchors.verticalCenter: parent.verticalCenter; text: "/"; color: editor.muted; font.pixelSize: 12 }
                Text {
                    objectName: "sequenceFrameCount"
                    width: 46; anchors.verticalCenter: parent.verticalCenter
                    text: timeline.frameCount; horizontalAlignment: Text.AlignRight
                    color: editor.muted; font.pixelSize: 12; font.family: "Consolas"
                }
            }
        }
    }
    Slider {
        id: seekSlider
        objectName: "sequenceSeekSlider"
        anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
        anchors.leftMargin: 26; anchors.rightMargin: 26; anchors.bottomMargin: 12
        height: 26
        Accessible.name: "序列时间"
        from: timeline.startTime; to: timeline.endTime
        value: timeline.requestedTime
        onMoved: timeline.seek(value)

        HoverHandler { id: sliderHover }

        readonly property real hoverFraction: Math.max(0, Math.min(1,
            (sliderHover.point.position.x - leftPadding) / Math.max(1, availableWidth)))
        readonly property real hoverTime: from + hoverFraction * (to - from)
        readonly property int hoverFrameIndex: {
            if (!sliderHover.hovered || bar.timeline.frameCount <= 0)
                return -1
            if (typeof bar.timeline.frameIndexAt === "function")
                return bar.timeline.frameIndexAt(hoverTime)
            return Math.min(bar.timeline.frameCount - 1, Math.max(0, Math.round(hoverFraction * (bar.timeline.frameCount - 1))))
        }

        background: Rectangle {
            x: seekSlider.leftPadding; y: seekSlider.topPadding + seekSlider.availableHeight / 2 - 1
            width: seekSlider.availableWidth; height: 2; color: "#41505d"
            Repeater {
                model: bar.timeline.cachedRanges ?? []
                Rectangle {
                    required property var modelData
                    x: modelData.start * parent.width
                    width: Math.max(2, (modelData.end - modelData.start) * parent.width)
                    y: 0; height: 2
                    color: "#777aa6c2"
                }
            }
            Rectangle {
                visible: bar.timeline.hasLoopRange ?? false
                readonly property real span: Math.max(0.000001, seekSlider.to - seekSlider.from)
                x: ((bar.timeline.loopStartTime ?? seekSlider.from) - seekSlider.from) / span * parent.width
                width: Math.max(2, ((bar.timeline.loopEndTime ?? seekSlider.to) - (bar.timeline.loopStartTime ?? seekSlider.from)) / span * parent.width)
                y: -1; height: 4; color: "#88ddb263"
            }
            Rectangle {
                x: (bar.timeline.frameTime - seekSlider.from) / Math.max(0.000001, seekSlider.to - seekSlider.from) * parent.width - 1
                y: -5; width: 2; height: 12; color: "#e2e8ee"
            }
        }
        handle: Rectangle {
            x: seekSlider.leftPadding + seekSlider.visualPosition * (seekSlider.availableWidth - width)
            y: seekSlider.topPadding + (seekSlider.availableHeight - height) / 2
            width: 9; height: 18; radius: 2; color: "#ddb263"
        }

        Rectangle {
            objectName: "sequenceHoverTooltip"
            visible: sliderHover.hovered && bar.timeline.frameCount > 0 && seekSlider.hoverFrameIndex >= 0
            readonly property real targetX: sliderHover.point.position.x - width / 2
            x: Math.max(0, Math.min(seekSlider.width - width, targetX))
            y: -height - 6
            z: 5
            width: hoverLabel.implicitWidth + 14
            height: hoverLabel.implicitHeight + 8
            radius: 3
            color: "#f219212b"
            border.color: "#55ddb263"
            Text {
                id: hoverLabel
                anchors.centerIn: parent
                text: seekSlider.hoverTime.toFixed(3) + " s · 第 " + (seekSlider.hoverFrameIndex + 1) + " 帧"
                color: editor.ink
                font.pixelSize: 11
                font.family: "Consolas"
            }
        }
    }
}
