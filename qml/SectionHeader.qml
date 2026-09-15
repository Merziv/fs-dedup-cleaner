import QtQuick
import QtQuick.Layouts

Item {
    id: root

    property string title: ""
    property string subtitle: ""
    // Inline headers put a short status beside the title (pane headers).
    // Stacked headers keep a descriptive subtitle under it (dialog sections).
    property bool inline: false

    implicitWidth: inline ? inlineLayout.implicitWidth : stackedLayout.implicitWidth
    implicitHeight: inline ? inlineLayout.implicitHeight : stackedLayout.implicitHeight

    Accessible.name: title
    Accessible.description: subtitle

    RowLayout {
        id: inlineLayout

        anchors.fill: parent
        visible: root.inline
        spacing: FluentTheme.space8

        Text {
            text: root.title
            color: FluentTheme.textPrimary
            font.family: FluentTheme.fontFamily
            font.pixelSize: FluentTheme.fontBody
            font.weight: Font.DemiBold
            Layout.alignment: Qt.AlignBaseline
        }

        Text {
            Layout.fillWidth: true
            Layout.minimumWidth: 0
            Layout.alignment: Qt.AlignBaseline
            visible: text.length > 0
            text: root.subtitle
            color: FluentTheme.textSecondary
            font.family: FluentTheme.fontFamily
            font.pixelSize: FluentTheme.fontCaption
            elide: Text.ElideRight
        }
    }

    ColumnLayout {
        id: stackedLayout

        anchors.fill: parent
        visible: !root.inline
        spacing: FluentTheme.space4

        Text {
            Layout.fillWidth: true
            text: root.title
            color: FluentTheme.textPrimary
            font.family: FluentTheme.fontFamily
            font.pixelSize: 18
            font.weight: Font.DemiBold
            elide: Text.ElideRight
        }

        Text {
            Layout.fillWidth: true
            visible: text.length > 0
            text: root.subtitle
            color: FluentTheme.textSecondary
            font.family: FluentTheme.fontFamily
            font.pixelSize: FluentTheme.fontCaption
            wrapMode: Text.Wrap
        }
    }
}
