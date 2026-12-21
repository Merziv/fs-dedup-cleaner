import QtQuick
import QtQuick.Controls

// A Quick Controls Button that keeps the active style's (FluentWinUI3)
// background and focus frame and adds an optional Segoe Fluent Icons glyph.
Button {
    id: control

    // standard, primary, danger, or subtle
    property string kind: "standard"
    property string accessibleDescription: ""
    // Optional glyph shown before the text.
    property string iconGlyph: ""
    // Show only the glyph.  The text stays the accessible name and tooltip.
    property bool iconOnly: false

    readonly property bool accented: kind === "primary" || kind === "danger"

    highlighted: accented && enabled
    flat: kind === "subtle"

    // Danger reuses the style's accent rendering in red.  Other kinds keep the
    // style's own palette, including its muted disabled accent.
    Binding {
        target: control
        property: "palette.accent"
        when: control.kind === "danger" && control.enabled
        value: FluentTheme.dangerFill
    }

    implicitWidth: iconOnly
                   ? Math.max(implicitHeight, implicitContentWidth + FluentTheme.space8 * 2)
                   : Math.max(implicitBackgroundWidth + leftInset + rightInset,
                              implicitContentWidth + leftPadding + rightPadding)
    font.family: FluentTheme.fontFamily
    font.pixelSize: FluentTheme.fontBody

    Accessible.name: text
    Accessible.description: accessibleDescription

    ToolTip.visible: iconOnly && (hovered || visualFocus) && text.length > 0
    ToolTip.delay: 600
    ToolTip.text: text

    // Glyph and label centred together; the label elides when the button is
    // narrower than its content.  Positioned by hand (no layout) because every
    // button in the window carries one.
    contentItem: Item {
        // Exposed so layout contracts can check the label without knowing the
        // composition of this content item.
        readonly property bool truncated: label.truncated
        readonly property real glyphSpace: glyphIcon.visible
                                           ? glyphIcon.implicitWidth + (label.visible ? FluentTheme.space8 : 0)
                                           : 0

        implicitWidth: glyphSpace + (label.visible ? label.implicitWidth : 0)
        implicitHeight: Math.max(glyphIcon.implicitHeight, label.implicitHeight)

        FluentIcon {
            id: glyphIcon
            x: Math.max(0, (parent.width - parent.implicitWidth) / 2)
            anchors.verticalCenter: parent.verticalCenter
            visible: control.iconGlyph.length > 0
            glyph: control.iconGlyph
            color: label.color
        }

        Text {
            id: label
            x: glyphIcon.visible ? glyphIcon.x + parent.glyphSpace : Math.max(0, (parent.width - implicitWidth) / 2)
            width: Math.min(implicitWidth, parent.width - x)
            anchors.verticalCenter: parent.verticalCenter
            visible: !control.iconOnly
            text: control.text
            font: control.font
            color: {
                if (!control.enabled)
                    return control.accented ? FluentTheme.accentTextDisabled
                                            : FluentTheme.textDisabled
                if (control.kind === "danger")
                    return FluentTheme.dangerText
                if (control.kind === "primary")
                    return FluentTheme.accentText
                return FluentTheme.textPrimary
            }
            verticalAlignment: Text.AlignVCenter
            elide: Text.ElideRight
        }
    }
}
