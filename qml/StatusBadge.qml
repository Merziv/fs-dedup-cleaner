import QtQuick

Rectangle {
    id: root

    property string text: ""
    property string tone: "neutral"

    readonly property color toneColor: tone === "neutral"
                                               ? FluentTheme.textSecondary
                                               : FluentTheme.toneColor(tone)

    implicitWidth: label.implicitWidth + FluentTheme.space12 * 2
    implicitHeight: 24
    radius: 12
    color: FluentTheme.withAlpha(toneColor, FluentTheme.darkMode ? 0.17 : 0.10)
    border.width: 1
    border.color: FluentTheme.withAlpha(toneColor, 0.42)

    Accessible.name: text

    Text {
        id: label
        anchors.centerIn: parent
        text: root.text
        color: root.toneColor
        font.family: FluentTheme.strongFontFamily
        font.pixelSize: 11
        elide: Text.ElideRight
    }
}
