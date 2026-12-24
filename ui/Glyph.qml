import QtQuick
import QtQuick.Shapes

Shape {
    id: glyph
    enum Symbol { Mic, Share, Sound, Power, Screen, Pip, Expand, Restore, Close, Alert, Pulse, Copy }

    required property int symbol
    property color ink: "white"
    implicitWidth: 20
    implicitHeight: 20

    ShapePath {
        fillColor: "transparent"
        strokeColor: glyph.ink
        strokeWidth: 1.6
        capStyle: ShapePath.RoundCap
        joinStyle: ShapePath.RoundJoin
        PathSvg {
            path: {
                switch (glyph.symbol) {
                case Glyph.Mic: return "M7 5a3 3 0 0 1 6 0v5a3 3 0 0 1-6 0z M4 9v1a6 6 0 0 0 12 0V9 M10 16v2.5"
                case Glyph.Share: return "M6 14H2V3h16v11h-4 M10 18V8 M6.5 11.5 10 8l3.5 3.5"
                case Glyph.Sound: return "M2 8h3l5-4v12l-5-4H2z M13 7q3 3 0 6 M15.5 4.5q5.5 5.5 0 11"
                case Glyph.Power: return "M10 2v7 M5.5 4.8a7 7 0 1 0 9 0"
                case Glyph.Screen: return "M2 3h16v11H2z M10 14v3 M6 17h8"
                case Glyph.Pip: return "M8 15H2V4h16v4 M11 10.5h7V16h-7z"
                case Glyph.Expand: return "M3 8V3h5 M12 3h5v5 M17 12v5h-5 M8 17H3v-5"
                case Glyph.Restore: return "M3 8h5V3 M12 3v5h5 M17 12h-5v5 M8 17v-5H3"
                case Glyph.Close: return "M5 5l10 10 M5 15 15 5"
                case Glyph.Alert: return "M10 2a8 8 0 1 0 .01 0z M10 6v5 M10 14v.1"
                case Glyph.Pulse: return "M1.5 10H6L9 3l3 14 2.5-7h4"
                case Glyph.Copy: return "M7 7h10v11H7z M3 13V2h10"
                }
                return ""
            }
        }
    }
}
