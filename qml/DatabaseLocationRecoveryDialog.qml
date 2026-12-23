pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

Dialog {
    id: root

    required property var controller
    // True here only when the file is in place and can't be opened.
    readonly property bool canClearSavedData: root.controller.canResetScanCache
    readonly property bool settingsUnreadable: root.controller.profileStateError.length > 0

    signal requestDatabaseFolderPicker()
    signal requestReturnDatabaseToDefault()
    signal requestResetScanCache()
    signal requestResetSavedSettings()

    objectName: "databaseLocationRecoveryDialog"
    parent: Overlay.overlay
    visible: !root.controller.databaseLocationAvailable
             && !root.controller.databaseStorageOperationInProgress
             && root.controller.databaseStorageError.length > 0
    modal: true
    padding: FluentTheme.space16
    standardButtons: Dialog.NoButton
    closePolicy: Popup.NoAutoClose
    implicitWidth: 680
    width: Math.min(implicitWidth,
                    parent ? Math.max(0, parent.width - 32) : implicitWidth)
    height: Math.min(implicitHeight,
                     parent ? Math.max(0, parent.height - 32) : implicitHeight)
    x: parent ? Math.max(0, Math.round((parent.width - width) / 2)) : 0
    y: parent ? Math.max(0, Math.round((parent.height - height) / 2)) : 0
    title: root.settingsUnreadable ? qsTr("Can't open saved settings")
         : root.canClearSavedData ? qsTr("Can't open saved scan data")
                                  : qsTr("Can't find saved scan data")

    background: Rectangle {
        color: FluentTheme.surface
        radius: FluentTheme.surfaceRadius
        border.width: 1
        border.color: FluentTheme.withAlpha(FluentTheme.warning, 0.7)
    }

    contentItem: ColumnLayout {
        width: Math.max(0, root.availableWidth)
        spacing: FluentTheme.space12
        Accessible.role: Accessible.Dialog
        Accessible.name: root.title
        Accessible.description: recoveryExplanationText.text

        Text {
            id: recoveryExplanationText
            Layout.fillWidth: true
            objectName: "databaseRecoveryExplanationText"
            text: root.settingsUnreadable
                  ? qsTr("The file with your saved settings can't be read. Your files and saved scan results are not affected.")
                  : root.canClearSavedData
                  ? qsTr("The saved scan data can't be read. Your files are not affected.")
                  : qsTr("The folder for saved scan data can't be reached. Your files are not affected.")
            color: FluentTheme.textPrimary
            font.family: FluentTheme.strongFontFamily
            wrapMode: Text.Wrap
        }

        Text {
            objectName: "databaseRecoveryPathText"
            Layout.fillWidth: true
            text: root.settingsUnreadable
                  ? root.controller.profileStatePath
                  : root.controller.databasePath.length > 0
                  ? root.controller.databasePath
                  : qsTr("The folder path couldn't be found.")
            color: FluentTheme.textSecondary
            wrapMode: Text.WrapAnywhere
            Accessible.name: root.settingsUnreadable ? qsTr("Settings file") : qsTr("Saved scan data file")
            Accessible.description: text
        }

        Rectangle {
            Layout.fillWidth: true
            implicitHeight: recoveryErrorText.implicitHeight + FluentTheme.space16
            color: FluentTheme.withAlpha(FluentTheme.warning, 0.12)
            radius: FluentTheme.controlRadius
            border.width: 1
            border.color: FluentTheme.withAlpha(FluentTheme.warning, 0.55)

            Text {
                id: recoveryErrorText
                objectName: "databaseRecoveryErrorText"
                anchors.fill: parent
                anchors.margins: FluentTheme.space8
                text: root.controller.databaseStorageError
                color: FluentTheme.textPrimary
                wrapMode: Text.Wrap
            }
        }
    }

    footer: Rectangle {
        implicitHeight: recoveryButtons.implicitHeight + FluentTheme.space16 * 2
        color: FluentTheme.surfaceSecondary
        radius: FluentTheme.surfaceRadius

        RowLayout {
            id: recoveryButtons
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.verticalCenter: parent.verticalCenter
            anchors.leftMargin: FluentTheme.space16
            anchors.rightMargin: FluentTheme.space16
            spacing: FluentTheme.space8

            FluentButton {
                objectName: "exitDatabaseRecoveryButton"
                text: qsTr("Exit")
                accessibleDescription: qsTr("Close the app without changing anything")
                onClicked: root.controller.requestApplicationExit()
            }

            Item { Layout.fillWidth: true }

            FluentButton {
                objectName: "clearSavedDataRecoveryButton"
                visible: root.canClearSavedData
                text: qsTr("Clear saved data…")
                accessibleDescription: qsTr("Clear saved scan results. Your settings and files are not affected.")
                onClicked: root.requestResetScanCache()
            }

            FluentButton {
                objectName: "resetSavedSettingsRecoveryButton"
                visible: root.settingsUnreadable
                text: qsTr("Start with empty settings…")
                enabled: root.controller.canChangeDatabaseLocation
                accessibleDescription: qsTr("Keep the damaged file under another name and add your scan folders again")
                onClicked: root.requestResetSavedSettings()
            }

            FluentButton {
                objectName: "chooseAnotherDatabaseRecoveryButton"
                visible: !root.settingsUnreadable
                text: qsTr("Choose another folder")
                enabled: root.controller.canChangeDatabaseLocation
                accessibleDescription: qsTr("Pick another folder for saved scan data")
                onClicked: root.requestDatabaseFolderPicker()
            }

            FluentButton {
                objectName: "returnDatabaseRecoveryToDefaultButton"
                visible: !root.settingsUnreadable && !root.controller.databaseLocationIsDefault
                text: qsTr("Return to default")
                enabled: root.controller.canChangeDatabaseLocation
                accessibleDescription: qsTr("Use the standard folder for saved scan data")
                onClicked: root.requestReturnDatabaseToDefault()
            }

            FluentButton {
                objectName: "retryDatabaseRecoveryButton"
                text: qsTr("Retry")
                kind: "primary"
                accessibleDescription: qsTr("Try to open the same file again")
                onClicked: root.controller.retryDatabaseLocation()
            }
        }
    }
}
