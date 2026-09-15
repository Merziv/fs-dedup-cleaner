import QtQuick

Rectangle {
    id: root

    property bool interactive: false
    property bool selected: false

    radius: FluentTheme.surfaceRadius
    color: selected ? FluentTheme.withAlpha(FluentTheme.accent, 0.12)
                    : interactive && hoverHandler.hovered ? FluentTheme.surfaceHover
                                                        : FluentTheme.surface
    border.width: selected ? 2 : 1
    border.color: selected ? FluentTheme.accent : FluentTheme.stroke

    Behavior on color {
        ColorAnimation { duration: 90 }
    }

    HoverHandler {
        id: hoverHandler
        enabled: root.interactive
    }
}
