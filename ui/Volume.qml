import QtQuick
import QtQuick.Controls.Basic

Row {
    id: volume
    required property string label
    required property color accent
    property alias value: slider.value
    property alias pressed: slider.pressed
    signal changed(real gain)
    height: 34

    Text {
        width: 80
        text: volume.label
        color: "#dbe1ed"
        font.family: "Noto Sans CJK SC"
        font.pixelSize: 13
        anchors.verticalCenter: parent.verticalCenter
    }

    Slider {
        id: slider
        width: parent.width - 124
        height: parent.height
        padding: 7
        hoverEnabled: true
        Accessible.name: volume.label
        onMoved: volume.changed(value)
        background: Rectangle {
            x: slider.leftPadding
            y: (slider.height - height) / 2
            width: slider.availableWidth
            height: 5
            radius: 3
            color: "#3b4350"
            Rectangle {
                width: parent.width * slider.visualPosition
                height: parent.height
                color: volume.accent
                radius: 3
            }
        }
        handle: Rectangle {
            width: 14
            height: 14
            radius: 7
            color: volume.accent
            x: slider.leftPadding + slider.visualPosition * (slider.availableWidth - width)
            y: (slider.height - height) / 2
            scale: slider.hovered || slider.pressed ? 1.22 : 1
            Behavior on scale { NumberAnimation { duration: 80 } }
        }
        HoverHandler { cursorShape: Qt.PointingHandCursor }
    }

    Text {
        width: 44
        text: Math.round(slider.value * 100) + "%"
        horizontalAlignment: Text.AlignRight
        color: volume.accent
        font.pixelSize: 13
        font.weight: Font.Medium
        anchors.verticalCenter: parent.verticalCenter
    }
}
