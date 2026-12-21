import QtQuick
import QtQuick.Controls.Basic as Basic

Basic.ScrollBar {
    id: control

    policy: Basic.ScrollBar.AsNeeded
    visible: control.policy === Basic.ScrollBar.AlwaysOn
             || (control.policy !== Basic.ScrollBar.AlwaysOff && control.size < 1.0)
    hoverEnabled: true
    padding: 2
    implicitWidth: 12
    implicitHeight: 12
    minimumSize: Math.min(1, 24 / Math.max(1, vertical ? availableHeight : availableWidth))

    contentItem: Rectangle {
        implicitWidth: 8
        implicitHeight: 8
        radius: 4
        color: control.pressed ? FluentTheme.scrollbarThumbPressed
                               : control.hovered ? FluentTheme.scrollbarThumbHover
                                                 : FluentTheme.scrollbarThumb
    }

    background: Rectangle {
        radius: 6
        color: FluentTheme.scrollbarTrack
    }
}
