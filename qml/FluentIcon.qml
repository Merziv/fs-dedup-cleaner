import QtQuick

// A Segoe Fluent Icons glyph. Decorative by default. Give it an accessible name only when no nearby
// text says the same.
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
