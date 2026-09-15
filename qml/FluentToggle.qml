import QtQuick
import QtQuick.Controls

// The style's (FluentWinUI3) switch with an explicit accessible name, a
// user-only toggle signal, and Return/Enter support.  The visible "On"/"Off"
// label is optional because rows and headers already name the setting.
Switch {
    id: control

    property string accessibleName: text
    property string accessibleDescription: ""
    property bool showStateText: false

    signal userToggled(bool checked)

    text: showStateText ? (checked ? qsTr("On") : qsTr("Off")) : ""
    focusPolicy: Qt.StrongFocus

    Accessible.name: accessibleName
    Accessible.description: accessibleDescription
    Accessible.role: Accessible.CheckBox
    Accessible.checkable: true
    Accessible.checked: checked

    onClicked: userToggled(checked)
    Keys.onReturnPressed: function(event) {
        control.toggle()
        control.userToggled(control.checked)
        event.accepted = true
    }
    Keys.onEnterPressed: function(event) {
        control.toggle()
        control.userToggled(control.checked)
        event.accepted = true
    }
}
