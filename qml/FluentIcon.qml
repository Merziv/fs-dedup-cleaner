import QtQuick

// A single Segoe Fluent Icons glyph.  Decorative by default; give it an
// accessible name only when it carries meaning that no nearby text states.
Text {
    id: icon

    property string glyph: ""
    property int size: FluentTheme.iconSize

    text: glyph
    color: FluentTheme.textPrimary
    font.family: FluentTheme.iconFont
    font.pixelSize: size
    horizontalAlignment: Text.AlignHCenter
    verticalAlignment: Text.AlignVCenter
    renderType: Text.NativeRendering
    Accessible.ignored: true
}
