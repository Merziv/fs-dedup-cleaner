pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

Dialog {
    id: root

    required property var controller
    property bool actionStarted: false
    readonly property bool currentDataMissing: root.controller.candidateDatabaseValid
                                               && !root.controller.candidateDatabaseExists
                                               && root.controller.candidateDatabaseMigrationRequiredBytes === 0

    objectName: "databaseDecisionDialog"
    parent: Overlay.overlay
    modal: true
    padding: FluentTheme.space16
    standardButtons: Dialog.NoButton
    closePolicy: root.controller.databaseStorageOperationInProgress
                 ? Popup.NoAutoClose : Popup.CloseOnEscape
    implicitWidth: 620
    width: Math.min(implicitWidth,
                    parent ? Math.max(0, parent.width - 32) : implicitWidth)
    height: Math.min(implicitHeight,
                     parent ? Math.max(0, parent.height - 32) : implicitHeight)
    x: parent ? Math.max(0, Math.round((parent.width - width) / 2)) : 0
    y: parent ? Math.max(0, Math.round((parent.height - height) / 2)) : 0
    title: qsTr("Use this folder for saved scan data?")

    onOpened: actionStarted = false
    onRejected: {
        if (!actionStarted)
            root.controller.dismissDatabaseCandidate()
    }

    background: Rectangle {
        color: FluentTheme.surface
        radius: FluentTheme.surfaceRadius
        border.width: 1
        border.color: FluentTheme.stroke
    }

    footer: Rectangle {
        implicitHeight: decisionButtons.implicitHeight + FluentTheme.space16 * 2
        color: FluentTheme.surfaceSecondary
        radius: FluentTheme.surfaceRadius

        RowLayout {
            id: decisionButtons
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.verticalCenter: parent.verticalCenter
            anchors.leftMargin: FluentTheme.space16
            anchors.rightMargin: FluentTheme.space16
            spacing: FluentTheme.space8

            FluentButton {
                id: useExistingDatabaseButton
                objectName: "useExistingDatabaseButton"
                visible: root.controller.candidateDatabaseExists
                text: qsTr("Use saved data here")
                enabled: root.controller.candidateDatabaseExists
                         && root.controller.candidateDatabaseValid
                         && root.controller.canChangeDatabaseLocation
                         && !root.controller.databaseStorageOperationInProgress
                accessibleDescription: enabled
                                       ? qsTr("Check and use the saved scan data already in this folder")
                                       : qsTr("The saved scan data in this folder can't be used right now")
                onClicked: {
                    root.actionStarted = true
                    root.controller.activateExistingDatabaseCandidate()
                    root.close()
                }
            }

            Item { Layout.fillWidth: true }

            FluentButton {
                objectName: "cancelDatabaseDecisionButton"
                text: qsTr("Cancel")
                enabled: !root.controller.databaseStorageOperationInProgress
                accessibleDescription: qsTr("Keep using the current folder")
                onClicked: root.reject()
            }

            FluentButton {
                objectName: "createFreshDatabaseButton"
                text: qsTr("Start fresh")
                kind: "danger"
                enabled: root.controller.candidateDatabasePath.length > 0
                         && !root.controller.candidateDatabaseExists
                         && root.controller.candidateDatabaseValid
                         && root.controller.candidateDatabaseFreshAllowed
                         && root.controller.canChangeDatabaseLocation
                         && !root.controller.databaseStorageOperationInProgress
                accessibleDescription: enabled
                                       ? qsTr("Start with empty saved scan data here. Your folders, settings and files are kept.")
                                       : qsTr("Starting fresh isn't available right now")
                onClicked: {
                    root.actionStarted = true
                    root.controller.createFreshDatabaseAtCandidate()
                    root.close()
                }
            }

            FluentButton {
                objectName: "migrateDatabaseButton"
                visible: !root.currentDataMissing
                text: qsTr("Move data here")
                kind: "primary"
                enabled: root.controller.candidateDatabasePath.length > 0
                         && !root.controller.candidateDatabaseExists
                         && root.controller.candidateDatabaseValid
                         && root.controller.candidateDatabaseMigrationAllowed
                         && root.controller.canChangeDatabaseLocation
                         && !root.controller.databaseStorageOperationInProgress
                accessibleDescription: enabled
                                       ? qsTr("Move your saved scan data to this folder")
                                       : qsTr("Moving isn't available right now")
                onClicked: {
                    root.actionStarted = true
                    root.controller.migrateDatabaseToCandidate()
                    root.close()
                }
            }
        }
    }

    contentItem: ColumnLayout {
        width: Math.max(0, root.availableWidth)
        spacing: FluentTheme.space12
        Accessible.role: Accessible.Dialog
        Accessible.name: root.title
        Accessible.description: root.currentDataMissing
                                ? qsTr("Choose whether to start fresh here")
                                : qsTr("Choose whether to move your saved scan data here or start fresh")

        Text {
            Layout.fillWidth: true
            text: qsTr("Current folder")
            color: FluentTheme.textSecondary
            font.family: FluentTheme.strongFontFamily
            font.pixelSize: 12
        }

        Text {
            objectName: "databaseDecisionCurrentPath"
            Layout.fillWidth: true
            text: root.controller.databasePath.length > 0
                  ? root.controller.databasePath : qsTr("Current folder can't be reached")
            color: FluentTheme.textPrimary
            wrapMode: Text.WrapAnywhere
            Accessible.name: qsTr("Current folder")
            Accessible.description: text
        }

        Text {
            Layout.fillWidth: true
            text: qsTr("New folder")
            color: FluentTheme.textSecondary
            font.family: FluentTheme.strongFontFamily
            font.pixelSize: 12
        }

        Text {
            objectName: "databaseDecisionCandidatePath"
            Layout.fillWidth: true
            text: root.controller.candidateDatabasePath.length > 0
                  ? root.controller.candidateDatabasePath
                  : qsTr("Checking the folder…")
            color: FluentTheme.textPrimary
            wrapMode: Text.WrapAnywhere
            Accessible.name: qsTr("New folder")
            Accessible.description: text
        }

        Text {
            objectName: "databaseCandidateSpaceText"
            Layout.fillWidth: true
            visible: root.controller.candidateDatabaseRequiredBytes > 0
            text: root.controller.candidateDatabaseExists
                  ? ""
                  : root.currentDataMissing
                  ? qsTr("Start fresh needs %1 free.")
                      .arg(root.controller.formatBytesForUi(
                               root.controller.candidateDatabaseFreshRequiredBytes))
                  : qsTr("Start fresh needs %1 free. Moving your data needs %2 free.")
                      .arg(root.controller.formatBytesForUi(
                               root.controller.candidateDatabaseFreshRequiredBytes))
                      .arg(root.controller.formatBytesForUi(
                               root.controller.candidateDatabaseMigrationRequiredBytes))
            color: FluentTheme.textSecondary
            wrapMode: Text.Wrap
        }

        Rectangle {
            Layout.fillWidth: true
            implicitHeight: candidateMessage.implicitHeight + FluentTheme.space16
            visible: root.controller.candidateDatabaseWarning.length > 0
                     || root.controller.candidateDatabaseExists
            color: FluentTheme.withAlpha(
                       root.controller.candidateDatabaseValid
                       ? FluentTheme.info : FluentTheme.warning, 0.12)
            radius: FluentTheme.controlRadius
            border.width: 1
            border.color: FluentTheme.withAlpha(
                              root.controller.candidateDatabaseValid
                              ? FluentTheme.info : FluentTheme.warning, 0.55)

            Text {
                id: candidateMessage
                anchors.fill: parent
                anchors.margins: FluentTheme.space8
                text: root.controller.candidateDatabaseWarning.length > 0
                      ? root.controller.candidateDatabaseWarning
                      : qsTr("This folder already has saved scan data. It will be checked before use.")
                color: FluentTheme.textPrimary
                wrapMode: Text.Wrap
            }
        }

        Text {
            objectName: "freshDatabaseExplanation"
            Layout.fillWidth: true
            text: root.currentDataMissing
                  ? qsTr("The current file is missing, so there is nothing to move. Start fresh keeps your folders and settings. The saved results and Recycle Bin history from the missing file are not carried over.")
                  : qsTr("Start fresh clears saved scan results. Your folders, settings and Recycle Bin history are kept, and your files are not affected.")
            color: FluentTheme.textSecondary
            font.pixelSize: 12
            wrapMode: Text.Wrap
        }
    }
}
