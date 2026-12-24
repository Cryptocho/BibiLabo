import QtQuick
import QtQuick.Controls.Basic

Window {
    id: shell
    title: "BibiLabo"
    width: Math.min(352, Screen.width - 12)
    height: 64 + controls.implicitHeight
    flags: Qt.FramelessWindowHint | Qt.WindowDoesNotAcceptFocus
           | (Qt.platform.os === "windows" ? Qt.WindowStaysOnTopHint : 0)
    color: "transparent"

    readonly property color mint: "#84efcb"
    readonly property color iris: "#b2bdff"
    readonly property color amber: "#ffbf86"
    readonly property bool hasError: session.error.length !== 0
    property bool expanded: false
    property real progress: expanded ? 1 : 0
    Behavior on progress { NumberAnimation { duration: 190; easing.type: Easing.OutCubic } }

    Diagnostics { id: diagnostics }

    Viewer {
        id: viewer
        onSwitchMode: {
            hide()
            pip.show()
        }
    }
    Viewer {
        id: pip
        objectName: "pip"
        floating: true
        onSwitchMode: shell.watch(false)
        onEnlarge: shell.watch(true)
    }

    function watch(full: bool) {
        pip.hide()
        if (full)
            viewer.openFull()
        else
            viewer.openWindow()
        viewer.requestActivate()
    }

    readonly property bool viewing: session.viewing
    onViewingChanged: {
        if (!viewing) {
            viewer.hide()
            pip.hide()
        }
    }

    Rectangle {
        id: panel
        objectName: "panel"
        x: Math.round((shell.width - width) / 2)
        readonly property int foldedWidth: status.implicitWidth + 28
        width: Math.round(foldedWidth + (shell.width - foldedWidth) * shell.progress)
        height: Math.round(34 + (shell.height - 34) * shell.progress)
        radius: 17
        color: "#191e27"
        border.color: "#485261"
        clip: true

        HoverHandler {
            id: hover
            onHoveredChanged: if (hovered) shell.expanded = true
        }
        Timer {
            interval: 300
            running: shell.expanded && !hover.hovered && !voice.pressed && !system.pressed
            onTriggered: shell.expanded = false
        }

        Row {
            id: status
            x: 14 + Math.round(5 * shell.progress)
            y: Math.round(7 * shell.progress)
            height: 34
            spacing: shell.width < 330 ? 6 : 9

            Rectangle {
                anchors.verticalCenter: parent.verticalCenter
                width: 8
                height: 8
                radius: 4
                color: session.online ? shell.mint : "#95a2b6"
            }
            Text {
                anchors.verticalCenter: parent.verticalCenter
                text: session.connectionSummary
                color: session.online ? "#f2f6fc" : "#bcc5d4"
                font.family: "Noto Sans CJK SC"
                font.pixelSize: 13
                font.weight: Font.Medium
            }
            Row {
                id: meter
                visible: session.mic
                anchors.verticalCenter: parent.verticalCenter
                spacing: 2
                height: 20
                property var samples: []
                Timer {
                    interval: 65
                    running: session.mic
                    repeat: true
                    onTriggered: meter.samples = meter.samples.slice(-10).concat(session.level)
                    onRunningChanged: if (!running) meter.samples = []
                }
                Repeater {
                    model: 11
                    Rectangle {
                        required property int index
                        anchors.verticalCenter: parent.verticalCenter
                        width: 3
                        height: 3 + 17 * Math.sqrt(meter.samples[index] || 0)
                        radius: 1.5
                        color: shell.mint
                    }
                }
            }
            Glyph {
                visible: session.sharing
                anchors.verticalCenter: parent.verticalCenter
                symbol: Glyph.Share
                ink: shell.amber
            }
            Glyph {
                visible: session.systemAudio
                anchors.verticalCenter: parent.verticalCenter
                symbol: Glyph.Sound
                ink: shell.iris
            }
            Glyph {
                visible: shell.viewing
                anchors.verticalCenter: parent.verticalCenter
                symbol: Glyph.Screen
                ink: shell.mint
            }
            Glyph {
                visible: shell.hasError
                anchors.verticalCenter: parent.verticalCenter
                symbol: Glyph.Alert
                ink: "#ff9c91"
            }
        }

        KeyButton {
            anchors.right: parent.right
            anchors.rightMargin: 10
            y: 7
            flat: true
            symbol: Glyph.Power
            text: shell.width < 330 ? "" : "退出"
            Accessible.name: "退出 BibiLabo"
            opacity: controls.opacity
            visible: controls.visible
            onClicked: Qt.quit()
        }

        Column {
            id: controls
            anchors.horizontalCenter: parent.horizontalCenter
            y: 48
            width: shell.width - 32
            spacing: 10
            opacity: Math.max(0, 3 * shell.progress - 2)
            visible: opacity > 0

            Row {
                spacing: 7
                enabled: session.online
                readonly property real keyWidth: (controls.width - 2 * spacing) / 3
                KeyButton {
                    symbol: Glyph.Mic
                    text: "麦克风"
                    checked: session.mic
                    width: parent.keyWidth
                    height: 40
                    onClicked: session.setMic(!session.mic)
                }
                KeyButton {
                    symbol: Glyph.Share
                    text: session.sharing ? "停止共享" : "共享屏幕"
                    checked: session.sharing
                    accent: shell.amber
                    width: parent.keyWidth
                    height: 40
                    onClicked: session.setSharing(!session.sharing)
                }
                KeyButton {
                    symbol: Glyph.Sound
                    text: "系统声"
                    checked: session.systemAudio
                    accent: shell.iris
                    width: parent.keyWidth
                    height: 40
                    onClicked: session.setSystemAudio(!session.systemAudio)
                }
            }
            Row {
                width: parent.width
                spacing: 8
                Column {
                    width: parent.width - inspect.width - parent.spacing
                    spacing: 4
                    Text {
                        width: parent.width
                        text: "中转：" + session.relayStatus
                        wrapMode: Text.Wrap
                        color: "#aeb9c9"
                        font.family: "Noto Sans CJK SC"
                        font.pixelSize: 12
                    }
                    Text {
                        width: parent.width
                        text: "对方：" + session.peerStatus
                        wrapMode: Text.Wrap
                        color: "#aeb9c9"
                        font.family: "Noto Sans CJK SC"
                        font.pixelSize: 12
                    }
                }
                KeyButton {
                    id: inspect
                    anchors.verticalCenter: parent.verticalCenter
                    symbol: Glyph.Pulse
                    text: "诊断"
                    onClicked: {
                        if (diagnostics.visibility === Window.Minimized)
                            diagnostics.showNormal()
                        else
                            diagnostics.show()
                        diagnostics.requestActivate()
                    }
                }
            }
            Rectangle {
                width: parent.width
                height: 1
                color: "#353d4b"
            }
            Column {
                width: parent.width
                Volume {
                    id: voice
                    width: parent.width
                    label: "对方语音"
                    accent: shell.mint
                    value: session.voiceVolume
                    onChanged: gain => session.setVoiceVolume(gain)
                }
                Volume {
                    id: system
                    width: parent.width
                    label: "对方系统声"
                    accent: shell.iris
                    value: session.systemVolume
                    onChanged: gain => session.setSystemVolume(gain)
                }
            }
            KeyButton {
                visible: shell.viewing
                width: parent.width
                symbol: Glyph.Screen
                text: "查看对方屏幕"
                onClicked: shell.watch(false)
            }
            Rectangle {
                visible: shell.hasError
                width: parent.width
                height: message.height + 18
                radius: 10
                color: "#40292d"
                ScrollView {
                    id: message
                    x: 12
                    y: 9
                    width: parent.width - 50
                    height: Math.min(90, description.implicitHeight)
                    contentWidth: availableWidth
                    Text {
                        id: description
                        width: message.availableWidth - 8
                        text: session.error
                        wrapMode: Text.Wrap
                        textFormat: Text.PlainText
                        color: "#ffb7ae"
                        font.family: "Noto Sans CJK SC"
                        font.pixelSize: 13
                    }
                }
                KeyButton {
                    anchors.right: parent.right
                    flat: true
                    symbol: Glyph.Close
                    Accessible.name: "关闭错误提示"
                    onClicked: session.dismissError()
                }
            }
        }
    }
}
