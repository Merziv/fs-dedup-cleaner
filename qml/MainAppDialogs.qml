pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

Item {
    id: root

    required property var controller

    signal trashHistoryRecoveryAcknowledged()

    readonly property alias applicationExitGuardDialog: applicationExitGuardDialogItem
    readonly property alias controlledShutdownDialog: controlledShutdownDialogItem
    readonly property alias forceApplicationExitDialog: forceApplicationExitDialogItem
    readonly property alias restartScanConfirmDialog: restartScanConfirmDialogItem
    readonly property alias scanIndexResetDialog: scanIndexResetDialogItem
    readonly property alias resetScanCacheDialog: resetScanCacheDialogItem
    readonly property alias resetSavedSettingsDialog: resetSavedSettingsDialogItem
    readonly property alias trashConfirmDialog: trashConfirmDialogItem
    readonly property alias unresolvedTrashHistoryDialog: unresolvedTrashHistoryDialogItem

    readonly property bool anyModalDialogOpen:
        applicationExitGuardDialogItem.visible
        || controlledShutdownDialogItem.visible
        || forceApplicationExitDialogItem.visible
        || restartScanConfirmDialogItem.visible
        || scanIndexResetDialogItem.visible
        || resetScanCacheDialogItem.visible
        || resetSavedSettingsDialogItem.visible
        || trashConfirmDialogItem.visible
        || unresolvedTrashHistoryDialogItem.visible

    function openScanIndexResetPrompt() {
        scanIndexResetDialogItem.automaticPromptSuppressed = false
        scanIndexResetDialogItem.open()
    }

    Dialog {
        id: applicationExitGuardDialogItem
        objectName: "applicationExitGuardDialog"
        parent: Overlay.overlay
        modal: true
        closePolicy: Popup.CloseOnEscape
        standardButtons: Dialog.NoButton
        width: Math.min(580, parent ? parent.width - 32 : 580)
        x: parent ? Math.round((parent.width - width) / 2) : 0
        y: parent ? Math.round((parent.height - height) / 2) : 0
        title: qsTr("Quit while saving?")

        footer: RowLayout {
            spacing: FluentTheme.space8
            Item { Layout.fillWidth: true }
            FluentButton {
                id: keepApplicationRunningButton
                objectName: "keepApplicationRunningButton"
                text: qsTr("Keep running")
                kind: "primary"
                focus: applicationExitGuardDialogItem.visible
                accessibleDescription: qsTr("Keep the app running")
                onClicked: applicationExitGuardDialogItem.close()
            }
            FluentButton {
                objectName: "quitApplicationSafelyButton"
                text: qsTr("Quit safely")
                kind: "danger"
                accessibleDescription: qsTr("Save progress, then quit")
                onClicked: {
                    applicationExitGuardDialogItem.close()
                    root.controller.beginControlledShutdown()
                }
            }
        }

        contentItem: ColumnLayout {
            width: applicationExitGuardDialogItem.width - FluentTheme.space16 * 2
            spacing: FluentTheme.space12

            Text {
                Layout.fillWidth: true
                text: qsTr("The app is still saving your progress.")
                color: FluentTheme.textPrimary
                font.family: FluentTheme.strongFontFamily
                font.pixelSize: 14
                wrapMode: Text.Wrap
                Accessible.name: text
            }

            Repeater {
                model: root.controller.closeGuardReasons
                delegate: Text {
                    required property string modelData
                    Layout.fillWidth: true
                    text: qsTr("• %1").arg(modelData)
                    color: FluentTheme.textSecondary
                    font.family: FluentTheme.fontFamily
                    wrapMode: Text.Wrap
                    Accessible.name: modelData
                }
            }

            Text {
                Layout.fillWidth: true
                text: qsTr("Quit safely saves your progress first. Your files are not affected.")
                color: FluentTheme.warning
                font.family: FluentTheme.fontFamily
                wrapMode: Text.Wrap
                Accessible.name: text
            }
        }
    }

    Dialog {
        id: controlledShutdownDialogItem
        objectName: "controlledShutdownDialog"
        parent: Overlay.overlay
        modal: true
        closePolicy: Popup.NoAutoClose
        standardButtons: Dialog.NoButton
        visible: root.controller.shutdownPhase === 1
                 || root.controller.shutdownPhase === 2
                 || root.controller.shutdownPhase === 4
        width: Math.min(520, parent ? parent.width - 32 : 520)
        x: parent ? Math.round((parent.width - width) / 2) : 0
        y: parent ? Math.round((parent.height - height) / 2) : 0
        title: qsTr("Stopping safely")

        contentItem: ColumnLayout {
            width: controlledShutdownDialogItem.width - FluentTheme.space16 * 2
            spacing: FluentTheme.space12
            BusyIndicator {
                Layout.alignment: Qt.AlignHCenter
                running: controlledShutdownDialogItem.visible
                Accessible.name: qsTr("Stopping safely")
            }
            Text {
                objectName: "controlledShutdownStatusText"
                Layout.fillWidth: true
                text: root.controller.shutdownStatus
                color: FluentTheme.textPrimary
                font.family: FluentTheme.fontFamily
                horizontalAlignment: Text.AlignHCenter
                wrapMode: Text.Wrap
                Accessible.name: text
            }

            Text {
                objectName: "controlledShutdownWaitOwnerText"
                Layout.fillWidth: true
                visible: root.controller.shutdownWaitOwnerLabel !== undefined
                         && String(root.controller.shutdownWaitOwnerLabel).length > 0
                text: root.controller.shutdownWaitOwnerLabel === undefined
                      ? "" : qsTr("Waiting for: %1").arg(root.controller.shutdownWaitOwnerLabel)
                color: FluentTheme.textSecondary
                font.family: FluentTheme.strongFontFamily
                horizontalAlignment: Text.AlignHCenter
                wrapMode: Text.Wrap
                Accessible.name: text
            }

            Text {
                objectName: "controlledShutdownElapsedText"
                Layout.fillWidth: true
                text: root.controller.shutdownElapsedMs === undefined
                      ? "" : qsTr("Elapsed: %1 s").arg(
                                Math.floor(Number(root.controller.shutdownElapsedMs) / 1000))
                color: FluentTheme.textSecondary
                font.family: FluentTheme.fontFamily
                horizontalAlignment: Text.AlignHCenter
                wrapMode: Text.Wrap
                Accessible.name: text
            }

            ColumnLayout {
                objectName: "controlledShutdownBlockerDetails"
                Layout.fillWidth: true
                spacing: FluentTheme.space4
                visible: root.controller.shutdownBlockerDetails !== undefined
                         && root.controller.shutdownBlockerDetails.length > 0

                Repeater {
                    model: root.controller.shutdownBlockerDetails === undefined
                           ? [] : root.controller.shutdownBlockerDetails
                    delegate: Text {
                        required property string modelData
                        Layout.fillWidth: true
                        text: qsTr("• %1").arg(modelData)
                        color: FluentTheme.textSecondary
                        font.family: FluentTheme.fontFamily
                        wrapMode: Text.Wrap
                        Accessible.name: modelData
                    }
                }
            }

            Text {
                objectName: "controlledShutdownForceHintText"
                Layout.fillWidth: true
                visible: root.controller.shutdownForceExitAvailable === true
                text: qsTr("This is taking longer than usual. You can quit now; unfinished work is restored next time.")
                color: FluentTheme.warning
                font.family: FluentTheme.fontFamily
                wrapMode: Text.Wrap
                Accessible.name: text
            }
        }

        footer: ColumnLayout {
            width: controlledShutdownDialogItem.width - FluentTheme.space16 * 2
            spacing: FluentTheme.space8

            FluentButton {
                id: keepAppOpenDuringShutdownButton
                objectName: "keepAppOpenDuringShutdownButton"
                Layout.fillWidth: true
                text: qsTr("Keep app open")
                kind: "primary"
                enabled: root.controller.shutdownCancelAvailable === undefined
                         ? false : root.controller.shutdownCancelAvailable
                focus: controlledShutdownDialogItem.visible
                       && root.controller.shutdownCancelAvailable === true
                accessibleDescription: qsTr("Cancel quitting and keep the app open")
                onClicked: root.controller.cancelControlledShutdown()
            }

            FluentButton {
                id: forceApplicationExitButton
                objectName: "forceApplicationExitButton"
                Layout.fillWidth: true
                visible: root.controller.shutdownForceExitAvailable === true
                text: qsTr("Quit now")
                kind: "danger"
                accessibleDescription: qsTr("Quit without waiting")
                onClicked: forceApplicationExitDialogItem.open()
            }
        }
    }

    Dialog {
        id: forceApplicationExitDialogItem
        objectName: "forceApplicationExitDialog"
        parent: Overlay.overlay
        modal: true
        closePolicy: Popup.CloseOnEscape
        standardButtons: Dialog.NoButton
        width: Math.min(520, parent ? parent.width - 32 : 520)
        x: parent ? Math.round((parent.width - width) / 2) : 0
        y: parent ? Math.round((parent.height - height) / 2) : 0
        title: qsTr("Quit without waiting?")

        contentItem: ColumnLayout {
            width: forceApplicationExitDialogItem.width - FluentTheme.space16 * 2
            spacing: FluentTheme.space12
            Text {
                Layout.fillWidth: true
                text: qsTr("Still waiting for %1. If you quit now, unfinished work is restored next time you open the app.")
                      .arg(root.controller.shutdownWaitOwnerLabel === undefined
                           ? qsTr("current work") : root.controller.shutdownWaitOwnerLabel)
                color: FluentTheme.textPrimary
                font.family: FluentTheme.fontFamily
                wrapMode: Text.Wrap
                Accessible.name: text
            }
            Text {
                Layout.fillWidth: true
                text: qsTr("Your files are not affected.")
                color: FluentTheme.warning
                font.family: FluentTheme.fontFamily
                wrapMode: Text.Wrap
                Accessible.name: text
            }
        }

        footer: ColumnLayout {
            width: forceApplicationExitDialogItem.width - FluentTheme.space16 * 2
            spacing: FluentTheme.space8
            FluentButton {
                id: keepWaitingForSafeExitButton
                objectName: "keepWaitingForSafeExitButton"
                Layout.fillWidth: true
                text: qsTr("Keep waiting")
                kind: "primary"
                focus: forceApplicationExitDialogItem.visible
                accessibleDescription: qsTr("Keep waiting for the app to finish saving")
                onClicked: forceApplicationExitDialogItem.close()
            }
            FluentButton {
                id: confirmForceApplicationExitButton
                objectName: "confirmForceApplicationExitButton"
                Layout.fillWidth: true
                text: qsTr("Quit now")
                kind: "danger"
                enabled: root.controller.shutdownForceExitAvailable === true
                accessibleDescription: qsTr("Quit now. Unfinished work is restored next time.")
                onClicked: {
                    forceApplicationExitDialogItem.close()
                    root.controller.forceControlledShutdown()
                }
            }
        }
    }

    Dialog {
        id: restartScanConfirmDialogItem
        objectName: "restartScanConfirmDialog"
        parent: Overlay.overlay
        modal: true
        closePolicy: Popup.CloseOnEscape
        standardButtons: Dialog.NoButton
        width: Math.min(520, parent ? parent.width - 32 : 520)
        x: parent ? Math.round((parent.width - width) / 2) : 0
        y: parent ? Math.round((parent.height - height) / 2) : 0
        title: qsTr("Start the scan over?")

        footer: RowLayout {
            spacing: FluentTheme.space8
            Item { Layout.fillWidth: true }
            FluentButton {
                id: keepScanProgressButton
                objectName: "keepScanProgressButton"
                text: qsTr("Keep progress")
                kind: "primary"
                focus: restartScanConfirmDialogItem.visible
                accessibleDescription: qsTr("Keep the saved scan progress")
                onClicked: restartScanConfirmDialogItem.close()
            }
            FluentButton {
                objectName: "confirmRestartScanButton"
                text: qsTr("Start over")
                kind: "danger"
                accessibleDescription: qsTr("Discard saved scan progress and scan every folder again")
                onClicked: {
                    restartScanConfirmDialogItem.close()
                    root.controller.restartScan()
                }
            }
        }

        contentItem: ColumnLayout {
            width: restartScanConfirmDialogItem.width - FluentTheme.space16 * 2
            spacing: FluentTheme.space12

            Text {
                Layout.fillWidth: true
                text: qsTr("Saved scan progress is discarded and every folder is scanned again from the start.")
                color: FluentTheme.textPrimary
                font.family: FluentTheme.fontFamily
                wrapMode: Text.Wrap
                Accessible.name: text
            }
            Text {
                Layout.fillWidth: true
                text: qsTr("Unchanged files are not read again. Your files are not affected.")
                color: FluentTheme.warning
                font.family: FluentTheme.fontFamily
                wrapMode: Text.Wrap
                Accessible.name: text
            }
        }
    }

    Dialog {
        id: scanIndexResetDialogItem
        objectName: "scanIndexResetDialog"
        property bool automaticPromptSuppressed: false
        parent: Overlay.overlay
        implicitWidth: 540
        x: parent ? Math.round((parent.width - width) / 2) : 0
        y: parent ? Math.round((parent.height - height) / 2) : 0
        title: qsTr("Clear saved scan data?")
        modal: true
        standardButtons: Dialog.Yes | Dialog.No
        closePolicy: Popup.CloseOnEscape
        onAccepted: {
            automaticPromptSuppressed = true
            root.controller.confirmScanIndexReset()
        }
        onRejected: {
            automaticPromptSuppressed = true
            root.controller.declineScanIndexReset()
        }

        contentItem: ColumnLayout {
            width: 492
            spacing: FluentTheme.space12

            Text {
                Layout.fillWidth: true
                text: qsTr("To keep scanning, %1 of saved scan data needs to be cleared once.")
                      .arg(root.controller.formatBytesForUi(root.controller.scanIndexCacheBytes))
                color: FluentTheme.textPrimary
                font.family: FluentTheme.strongFontFamily
                font.pixelSize: 14
                wrapMode: Text.Wrap
            }

            Text {
                Layout.fillWidth: true
                text: qsTr("Your files and settings are not affected. If you choose No, scanning and cleanup stay off until you clear it.")
                color: FluentTheme.textSecondary
                font.family: FluentTheme.fontFamily
                font.pixelSize: 12
                wrapMode: Text.Wrap
            }
        }
    }

    Dialog {
        id: resetScanCacheDialogItem
        objectName: "resetScanCacheDialog"
        parent: Overlay.overlay
        implicitWidth: 560
        x: parent ? Math.round((parent.width - width) / 2) : 0
        y: parent ? Math.round((parent.height - height) / 2) : 0
        title: qsTr("Clear saved scan data?")
        modal: true
        standardButtons: Dialog.Yes | Dialog.No
        closePolicy: Popup.CloseOnEscape
        onAccepted: root.controller.resetScanCache()

        contentItem: ColumnLayout {
            width: 512
            spacing: FluentTheme.space12

            Text {
                Layout.fillWidth: true
                text: qsTr("This clears saved scan results. Your files are not affected.")
                color: FluentTheme.textPrimary
                font.family: FluentTheme.strongFontFamily
                font.pixelSize: 14
                wrapMode: Text.Wrap
            }

            Text {
                Layout.fillWidth: true
                text: qsTr("Your folders and settings are kept. Run a new scan to find duplicates again.")
                color: FluentTheme.textSecondary
                font.family: FluentTheme.fontFamily
                font.pixelSize: 12
                wrapMode: Text.Wrap
            }
        }
    }

    Dialog {
        id: resetSavedSettingsDialogItem
        objectName: "resetSavedSettingsDialog"
        parent: Overlay.overlay
        implicitWidth: 560
        x: parent ? Math.round((parent.width - width) / 2) : 0
        y: parent ? Math.round((parent.height - height) / 2) : 0
        title: qsTr("Start with empty settings?")
        modal: true
        standardButtons: Dialog.Yes | Dialog.No
        closePolicy: Popup.CloseOnEscape
        onAccepted: root.controller.resetSavedSettings()

        contentItem: ColumnLayout {
            width: 512
            spacing: FluentTheme.space12

            Text {
                Layout.fillWidth: true
                text: qsTr("You will have to add your scan folders and exclusions again.")
                color: FluentTheme.textPrimary
                font.family: FluentTheme.strongFontFamily
                font.pixelSize: 14
                wrapMode: Text.Wrap
            }

            Text {
                Layout.fillWidth: true
                text: qsTr("The damaged file stays in the same folder under another name. Your files and saved scan results are not affected.")
                color: FluentTheme.textSecondary
                font.family: FluentTheme.fontFamily
                font.pixelSize: 12
                wrapMode: Text.Wrap
            }
        }
    }

    Dialog {
        id: trashConfirmDialogItem
        objectName: "trashConfirmDialog"
        parent: Overlay.overlay
        implicitWidth: 480
        x: parent ? Math.round((parent.width - width) / 2) : 0
        y: parent ? Math.round((parent.height - height) / 2) : 0
        title: qsTr("Move marked files to Recycle Bin?")
        modal: true
        standardButtons: Dialog.Ok | Dialog.Cancel
        closePolicy: Popup.CloseOnEscape
        onAccepted: root.controller.moveMarkedToTrash()

        contentItem: ColumnLayout {
            width: 432
            spacing: FluentTheme.space12

            Text {
                Layout.fillWidth: true
                text: qsTr("Move %1 file(s) to the Recycle Bin?")
                      .arg(root.controller.formatCountForUi(
                               root.controller.markedForTrashCount))
                color: FluentTheme.textPrimary
                font.family: FluentTheme.strongFontFamily
                font.pixelSize: 14
                wrapMode: Text.Wrap
            }

            Text {
                Layout.fillWidth: true
                text: qsTr("Files go to the Recycle Bin. Each one is checked again first, and one copy is always kept.")
                color: FluentTheme.textSecondary
                font.family: FluentTheme.fontFamily
                font.pixelSize: 12
                wrapMode: Text.Wrap
            }
        }
    }

    Dialog {
        id: unresolvedTrashHistoryDialogItem
        objectName: "unresolvedTrashHistoryDialog"
        parent: Overlay.overlay
        implicitWidth: 560
        x: parent ? Math.round((parent.width - width) / 2) : 0
        y: parent ? Math.round((parent.height - height) / 2) : 0
        modal: true
        padding: FluentTheme.space16
        standardButtons: Dialog.NoButton
        closePolicy: Popup.CloseOnEscape

        background: Rectangle {
            color: FluentTheme.surface
            radius: FluentTheme.surfaceRadius
            border.color: FluentTheme.stroke
            border.width: 1
        }

        header: Rectangle {
            implicitHeight: 64
            color: FluentTheme.surfaceSecondary
            radius: FluentTheme.surfaceRadius

            Text {
                anchors.fill: parent
                anchors.margins: FluentTheme.space16
                text: qsTr("Review Recycle Bin history?")
                color: FluentTheme.textPrimary
                font.family: FluentTheme.strongFontFamily
                font.pixelSize: 18
                wrapMode: Text.Wrap
                verticalAlignment: Text.AlignVCenter
            }
        }

        footer: Rectangle {
            implicitHeight: 68
            color: FluentTheme.surfaceSecondary
            radius: FluentTheme.surfaceRadius

            RowLayout {
                anchors.right: parent.right
                anchors.verticalCenter: parent.verticalCenter
                anchors.rightMargin: FluentTheme.space16
                spacing: FluentTheme.space8

                FluentButton {
                    objectName: "cancelTrashHistoryButton"
                    text: qsTr("Cancel")
                    accessibleDescription: qsTr("Close without changes")
                    onClicked: unresolvedTrashHistoryDialogItem.reject()
                }

                FluentButton {
                    objectName: "confirmTrashHistoryButton"
                    text: qsTr("Check and continue")
                    kind: "danger"
                    enabled: root.controller.canAcknowledgeUnresolvedTrashHistory
                    accessibleDescription: qsTr("Check the history and continue")
                    onClicked: {
                        root.trashHistoryRecoveryAcknowledged()
                        unresolvedTrashHistoryDialogItem.accept()
                        root.controller.acknowledgeUnresolvedTrashHistory()
                    }
                }
            }
        }

        contentItem: ColumnLayout {
            width: 512
            spacing: FluentTheme.space12

            Text {
                Layout.fillWidth: true
                text: qsTr("The app isn't sure what happened to %1 file(s) sent to the Recycle Bin earlier. Continuing checks them again.")
                      .arg(root.controller.formatCountForUi(
                               root.controller.unresolvedTrashHistoryCount))
                color: FluentTheme.textPrimary
                font.family: FluentTheme.strongFontFamily
                font.pixelSize: 14
                wrapMode: Text.Wrap
            }

            Text {
                Layout.fillWidth: true
                text: qsTr("No files are deleted. A file may be put back if it's still waiting to be moved.")
                color: FluentTheme.textSecondary
                font.family: FluentTheme.fontFamily
                font.pixelSize: 12
                wrapMode: Text.Wrap
            }

            Text {
                Layout.fillWidth: true
                text: qsTr("If something can't be checked, cleanup stays paused until it's resolved.")
                color: FluentTheme.warning
                font.family: FluentTheme.fontFamily
                font.pixelSize: 12
                wrapMode: Text.Wrap
            }
        }
    }

    Connections {
        target: root.controller
        function onScanIndexResetStateChanged() {
            if (root.controller.scanIndexResetRequired
                    && !root.controller.scanIndexResetInProgress
                    && !scanIndexResetDialogItem.automaticPromptSuppressed)
                scanIndexResetDialogItem.open()
            else
                scanIndexResetDialogItem.close()
        }
    }

    Component.onCompleted: {
        if (root.controller.scanIndexResetRequired
                && !root.controller.scanIndexResetInProgress
                && !scanIndexResetDialogItem.automaticPromptSuppressed)
            scanIndexResetDialogItem.open()
    }
}
