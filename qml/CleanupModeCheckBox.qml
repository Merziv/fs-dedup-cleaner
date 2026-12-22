pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls

CheckBox {
    id: control

    required property var controller
    property string enabledDescription: qsTr("Show the biggest duplicates first. Results stay the same.")
    property string disabledDescription: qsTr("Can't be changed during a scan.")
    property bool showDisabledTooltip: false
    property string disabledTooltipText: qsTr("Can't be changed during a scan.")

    readonly property bool controllerCleanupMode:
        Boolean(control.controller && control.controller.cleanupModeEnabled)

    function requestCleanupMode(requested) {
        if (!control.enabled || !control.controller)
            return
        control.controller.cleanupModeEnabled = requested
        Qt.callLater(function() {
            if (!control || !control.controller)
                return
            control.checked = Qt.binding(function() {
                return control.controllerCleanupMode
            })
        })
    }

    Accessible.role: Accessible.CheckBox
    Accessible.checkable: true
    Accessible.checked: control.checked
    Accessible.description: control.enabled
                            ? control.enabledDescription
                            : control.disabledDescription

    ToolTip.visible: control.showDisabledTooltip && control.hovered && !control.enabled
    ToolTip.delay: 400
    ToolTip.text: control.disabledTooltipText

    onToggled: control.requestCleanupMode(control.checked)
    Keys.onReturnPressed: function(event) {
        control.requestCleanupMode(!control.checked)
        event.accepted = true
    }
    Keys.onEnterPressed: function(event) {
        control.requestCleanupMode(!control.checked)
        event.accepted = true
    }

    Binding {
        target: control
        property: "checked"
        value: control.controllerCleanupMode
    }
}
