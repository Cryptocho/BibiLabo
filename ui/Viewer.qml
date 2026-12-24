import QtQuick
import BibiLabo 1.0

Window {
    id: host
    property bool floating: false
    readonly property bool full: visibility === Window.FullScreen
    property size normalSize
    property bool fullFromPip: false
    signal switchMode()
    signal enlarge()

    title: "对方屏幕 · BibiLabo"
    transientParent: null
    color: "black"
    flags: floating
           ? Qt.FramelessWindowHint | Qt.WindowDoesNotAcceptFocus
             | (Qt.platform.os === "windows" ? Qt.WindowStaysOnTopHint : 0)
           : Qt.Window
    width: Math.min(floating ? 448 : 1280, Screen.width - 32, (Screen.height - 96) * 16 / 9)
    height: width * 9 / 16
    minimumWidth: 280
    minimumHeight: 158

    // Reopening directly in fullscreen from PiP creates a new xdg_toplevel.
    // The compositor may have no prior window size to restore on Escape.
    function openFull() {
        if (normalSize.width <= 0)
            normalSize = Qt.size(width, height)
        fullFromPip = !visible
        showFullScreen()
    }

    function openWindow() {
        if (fullFromPip)
            hide()
        if (!visible && normalSize.width > 0) {
            width = normalSize.width
            height = normalSize.height
        }
        fullFromPip = false
        normalSize = Qt.size(0, 0)
        showNormal()
    }

    function toggleFull() {
        if (floating)
            enlarge()
        else if (full)
            openWindow()
        else
            openFull()
    }

    Shortcut {
        sequence: "Escape"
        enabled: host.full
        onActivated: host.openWindow()
    }
    Loader {
        anchors.fill: parent
        active: host.visible
        sourceComponent: VideoSurface { frame: session.frame }
        TapHandler { onDoubleTapped: host.toggleFull() }
    }

    HoverHandler {
        id: pointer
        onPointChanged: hideBar.restart()
    }
    Timer {
        id: hideBar
        interval: 2000
        running: host.visible
    }
    Rectangle {
        id: bar
        anchors.horizontalCenter: parent.horizontalCenter
        anchors.bottom: parent.bottom
        anchors.bottomMargin: 12
        height: 42
        width: actions.width + 8
        radius: 14
        color: "#ec191e27"
        border.color: "#485261"
        opacity: hideBar.running || overBar.hovered || actions.activeFocus ? 1 : 0
        visible: opacity > 0
        Behavior on opacity { NumberAnimation { duration: 120 } }
        HoverHandler { id: overBar }

        Row {
            id: actions
            anchors.centerIn: parent
            KeyButton {
                symbol: host.floating ? Glyph.Screen : Glyph.Pip
                text: host.floating ? "窗口" : "画中画"
                flat: true
                onClicked: host.switchMode()
            }
            KeyButton {
                symbol: host.full ? Glyph.Restore : Glyph.Expand
                text: host.full ? "退出全屏" : "全屏"
                flat: true
                onClicked: host.toggleFull()
            }
            KeyButton {
                symbol: Glyph.Close
                flat: true
                Accessible.name: "关闭观看窗口"
                onClicked: host.hide()
            }
        }
    }
}
