import QtQuick
import QtQuick.Controls.Basic

Button {
    id: key
    required property int symbol
    property color accent: "#85efd0"
    readonly property color ink: checked ? "#122029" : flat && !hovered ? "#b3bcc9" : "#f2f5fa"

    implicitWidth: contentItem.implicitWidth + 16
    implicitHeight: 34
    padding: 0
    hoverEnabled: true
    focusPolicy: Qt.TabFocus
    opacity: enabled ? 1 : 0.42
    font.family: "Noto Sans CJK SC"
    font.pixelSize: 13
    font.weight: Font.Medium

    background: Rectangle {
        radius: 10
        color: key.checked ? key.accent : key.hovered ? "#3c4554" : key.flat ? "transparent" : "#2b323e"
        opacity: key.down ? 0.7 : 1
        border.width: key.visualFocus ? 2 : 0
        border.color: "white"
        Behavior on color { ColorAnimation { duration: 100 } }
    }

    contentItem: Item {
        implicitWidth: label.width
        Row {
            id: label
            anchors.centerIn: parent
            spacing: 5
            Glyph {
                symbol: key.symbol
                ink: key.ink
                anchors.verticalCenter: parent.verticalCenter
            }
            Text {
                visible: text.length > 0
                text: key.text
                font: key.font
                color: key.ink
                anchors.verticalCenter: parent.verticalCenter
            }
        }
    }

    HoverHandler { cursorShape: Qt.PointingHandCursor }
}
