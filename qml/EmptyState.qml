import QtQuick
import QtQuick.Layouts

Item {
    id: root

    property string title: "Nothing here yet"
    property string description: ""
    property string actionText: ""
    property string glyph: ""
    property bool compact: false
    signal actionTriggered

    implicitWidth: compact ? 240 : 360
    implicitHeight: content.implicitHeight

    Accessible.name: title
    Accessible.description: description

    ColumnLayout {
        id: content
        anchors.centerIn: parent
        width: Math.min(parent.width, 420)
        spacing: root.compact ? FluentTheme.space4 : FluentTheme.space8

        FluentIcon {
            Layout.alignment: Qt.AlignHCenter
            Layout.bottomMargin: FluentTheme.space4
            visible: root.glyph.length > 0
            glyph: root.glyph
            size: root.compact ? 20 : 32
            color: FluentTheme.textTertiary
        }

        Text {
            Layout.fillWidth: true
            text: root.title
            color: FluentTheme.textPrimary
            font.family: FluentTheme.fontFamily
            font.pixelSize: FluentTheme.fontBody
            font.weight: Font.DemiBold
            horizontalAlignment: Text.AlignHCenter
            wrapMode: Text.Wrap
        }

        Text {
            Layout.fillWidth: true
            visible: text.length > 0
            text: root.description
            color: FluentTheme.textSecondary
            font.family: FluentTheme.fontFamily
            font.pixelSize: FluentTheme.fontCaption
            horizontalAlignment: Text.AlignHCenter
            wrapMode: Text.Wrap
        }

        FluentButton {
            Layout.alignment: Qt.AlignHCenter
            Layout.topMargin: FluentTheme.space4
            visible: root.actionText.length > 0
            text: root.actionText
            kind: "primary"
            onClicked: root.actionTriggered()
        }
    }
}
