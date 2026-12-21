pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Effects
import QtQuick.Layouts

Item {
    id: root

    required property var controller
    property bool canEditTrashMarks: Boolean(controller.canEditTrashMarks)

    signal confirmTrashRequested()
    signal resolveTrashHistoryRequested()
    signal unmarkAllRequested()

    objectName: "stagingDock"
    visible: Boolean(root.controller.markedForTrashCount > 0
                     || root.controller.trashOperationInProgress
                     || root.controller.unresolvedTrashHistoryCount > 0)

    readonly property real maxDockWidth:
        parent ? Math.max(240, parent.width - FluentTheme.space24 * 2) : 680
    readonly property real desiredWidth:
        root.controller.trashOperationInProgress
        ? Math.max(Math.min(480, root.maxDockWidth),
                   dockContent.implicitWidth + FluentTheme.space16 * 2)
        : dockContent.implicitWidth + FluentTheme.space16 * 2

    width: Math.min(root.maxDockWidth, root.desiredWidth)
    implicitHeight: dockContent.implicitHeight + FluentTheme.space12 * 2
    height: implicitHeight

    Accessible.role: Accessible.ToolBar
    Accessible.name: qsTr("Cleanup staging dock")
    Accessible.description: root.controller.trashOperationInProgress
                            ? qsTr("Recycle Bin operation in progress")
                            : qsTr("%1 files marked for removal")
                              .arg(root.controller.formatCountForUi(
                                       root.controller.markedForTrashCount))

    // Same "1 min 12 s" style as Scan details' elapsed time.
    function elapsedText(totalSeconds) {
        const hours = Math.floor(totalSeconds / 3600)
        const minutes = Math.floor((totalSeconds % 3600) / 60)
        const seconds = totalSeconds % 60
        if (hours > 0)
            return qsTr("%1 h %2 min %3 s").arg(hours).arg(minutes).arg(seconds)
        if (minutes > 0)
            return qsTr("%1 min %2 s").arg(minutes).arg(seconds)
        return qsTr("%1 s").arg(seconds)
    }

    RectangularShadow {
        anchors.fill: dockSurface
        offset: Qt.vector2d(0, 4)
        radius: dockSurface.radius
        blur: 18
        spread: 0
        color: FluentTheme.withAlpha(FluentTheme.mediaBadgeBg,
                                     FluentTheme.darkMode ? 0.48 : 0.18)
    }

    Rectangle {
        id: dockSurface
        anchors.fill: parent
        radius: 12
        color: FluentTheme.floatingDockBg
        border.width: 1
        border.color: FluentTheme.strokeStrong
    }

    ColumnLayout {
        id: dockContent
        anchors.fill: parent
        anchors.leftMargin: FluentTheme.space16
        anchors.rightMargin: FluentTheme.space16
        anchors.topMargin: FluentTheme.space12
        anchors.bottomMargin: FluentTheme.space12
        spacing: FluentTheme.space8

        // Active Recycle Bin progress view (full-width wrapped stage + count).
        Text {
            id: trashProgressLabel
            property double startedAtMs: Date.now()
            property int elapsedSeconds: 0
            objectName: "trashProgressLabel"
            Layout.fillWidth: true
            Layout.minimumWidth: 0
            visible: root.controller.trashOperationInProgress
            text: root.controller.trashMoveStage
                  + (root.controller.trashMoveTotal > 0
                     ? qsTr(" · %1 of %2")
                       .arg(root.controller.formatCountForUi(
                                root.controller.trashMoveProcessed))
                       .arg(root.controller.formatCountForUi(
                                root.controller.trashMoveTotal))
                     : "")
                  + qsTr(" · %1").arg(root.elapsedText(trashProgressLabel.elapsedSeconds))
            color: FluentTheme.textSecondary
            font.family: FluentTheme.fontFamily
            font.pixelSize: FluentTheme.fontCaption
            font.features: FluentTheme.fontFeaturesTabular
            wrapMode: Text.Wrap

            Timer {
                interval: 1000
                repeat: true
                running: root.controller.trashOperationInProgress
                onRunningChanged: {
                    trashProgressLabel.startedAtMs = Date.now()
                    trashProgressLabel.elapsedSeconds = 0
                }
                // Wall clock, not tick count (ticks stall with the UI thread); max(0) survives a clock step back.
                onTriggered: trashProgressLabel.elapsedSeconds = Math.max(
                                 0, Math.round((Date.now() - trashProgressLabel.startedAtMs) / 1000))
            }
        }

        RowLayout {
            Layout.fillWidth: true
            visible: root.controller.trashOperationInProgress
            spacing: FluentTheme.space12

            ProgressBar {
                objectName: "trashProgressBar"
                Layout.fillWidth: true
                Layout.minimumWidth: 80
                from: 0
                to: 1
                value: root.controller.trashMoveProgress
                // An empty determinate bar looks stalled until the first file is done.
                indeterminate: root.controller.trashMoveTotal <= 0
                               || root.controller.trashMoveProcessed <= 0
                Accessible.name: qsTr("Recycle operation progress")
                Accessible.description: root.controller.trashMoveStage
            }

            FluentButton {
                objectName: "cancelTrashOperationButton"
                text: root.controller.trashMoveCancellationRequested
                      ? qsTr("Cancelling…") : qsTr("Cancel")
                enabled: root.controller.trashOperationInProgress
                         && !root.controller.trashMoveCancellationRequested
                accessibleDescription: qsTr("Cancel the current Recycle Bin operation")
                onClicked: root.controller.cancelMoveMarkedToTrash()
            }
        }

        // Normal staging actions view.
        RowLayout {
            Layout.fillWidth: true
            visible: !root.controller.trashOperationInProgress
            spacing: FluentTheme.space12

            Text {
                objectName: "markedForTrashSummary"
                Layout.minimumWidth: 0
                Accessible.name: qsTr("Files marked for removal")
                Accessible.description: qsTr("%1 files marked for removal, %2 in total")
                                       .arg(root.controller.formatCountForUi(
                                                root.controller.markedForTrashCount))
                                       .arg(root.controller.formatBytesForUi(
                                                root.controller.markedForTrashBytes))
                text: qsTr("%1 marked").arg(
                          root.controller.formatCountForUi(
                              root.controller.markedForTrashCount))
                      + qsTr(" · %1").arg(
                          root.controller.formatBytesForUi(
                              root.controller.markedForTrashBytes))
                color: root.controller.markedForTrashCount > 0
                       ? FluentTheme.textPrimary : FluentTheme.textSecondary
                font.family: FluentTheme.fontFamily
                font.pixelSize: FluentTheme.fontBody
                font.weight: root.controller.markedForTrashCount > 0 ? Font.DemiBold : Font.Normal
                font.features: FluentTheme.fontFeaturesTabular
                elide: Text.ElideRight
            }

            FluentButton {
                id: unmarkAllButton
                objectName: "unmarkAllButton"
                iconGlyph: FluentTheme.glyphClearSelection
                text: qsTr("Unmark all")
                kind: "subtle"
                enabled: root.canEditTrashMarks
                         && (root.controller.markedForTrashCount > 0
                             || root.controller.bulkMarkInProgress
                             || root.controller.groupVerificationInProgress)
                accessibleDescription: qsTr("Unmark all files in every group")
                onClicked: root.unmarkAllRequested()
            }

            FluentButton {
                id: resolveTrashHistoryButton
                objectName: "resolveTrashHistoryButton"
                visible: root.controller.unresolvedTrashHistoryCount > 0
                text: root.controller.trashHistoryAcknowledgementInProgress
                      ? qsTr("Checking…")
                      : qsTr("Fix cleanup problem…")
                enabled: root.controller.canAcknowledgeUnresolvedTrashHistory
                accessibleDescription: qsTr("A previous cleanup didn't finish. Review it before removing more files.")
                onClicked: root.resolveTrashHistoryRequested()
            }

            FluentButton {
                id: trashButton
                objectName: "trashButton"
                iconGlyph: FluentTheme.glyphDeleteItem
                text: root.controller.trashOperationInProgress
                      ? qsTr("Recycling…")
                      : qsTr("Move to Recycle Bin")
                kind: enabled ? "danger" : "standard"
                enabled: root.controller.canMoveMarkedToTrash
                         && !root.controller.scanning
                         && !root.controller.trashOperationInProgress
                accessibleDescription: enabled
                                       ? qsTr("Review and move marked files to the Recycle Bin")
                                       : qsTr("Mark confirmed duplicates first")
                ToolTip.visible: hovered
                ToolTip.delay: 600
                ToolTip.text: qsTr("Only confirmed duplicates can be removed. Files go to the Recycle Bin.")
                onClicked: root.confirmTrashRequested()
            }
        }
    }
}
