import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

pragma ComponentBehavior: Bound

Dialog {
    id: root
    objectName: "cacheHealthDialog"
    property var controller
    parent: Overlay.overlay
    modal: true
    // Verification is restartable background work. Closing the dialog never
    // cancels it; Escape/title-bar close remain available while it runs.
    closePolicy: Popup.CloseOnEscape
    standardButtons: Dialog.NoButton
    onOpened: if (root.controller) root.controller.refreshStorageSummary()
    onClosed: {
        restartVerificationConfirmation.close()
        cacheHealthResetScanCacheDialog.close()
    }
    implicitWidth: 820
    implicitHeight: 620
    width: Math.min(implicitWidth, parent ? Math.max(0, parent.width - 32) : implicitWidth)
    height: Math.min(implicitHeight, parent ? Math.max(0, parent.height - 32) : implicitHeight)
    x: parent ? Math.max(0, Math.round((parent.width - width) / 2)) : 0
    y: parent ? Math.max(0, Math.round((parent.height - height) / 2)) : 0
    title: qsTr("Check saved results")

    property bool showTechnicalDetails: false

    readonly property bool healthNeedsAttention: !!root.controller
        && (root.controller.cacheHealthUnavailableCount > 0
            || root.controller.cacheHealthUnresolvedCount > 0)

    function healthSummaryTitle() {
        if (!root.controller)
            return ""
        if (root.controller.cacheHealthUnavailableCount > 0)
            return qsTr("Some files couldn't be reached")
        if (root.controller.cacheHealthUnresolvedCount > 0)
            return qsTr("Some files couldn't be checked")
        return qsTr("Saved scan data looks good")
    }

    function healthSummaryDetail() {
        if (!root.controller)
            return ""
        if (root.controller.cacheHealthUnavailableCount > 0)
            return qsTr("Reconnect any missing drives, then select Check all now.")
        if (root.controller.cacheHealthUnresolvedCount > 0)
            return qsTr("Select Check all now to try again.")
        return ""
    }

    function verificationStateLabel(state, remaining) {
        if (state === 1) return qsTr("Preparing")
        if (state === 2) return remaining === 0 ? qsTr("Finishing") : qsTr("Running")
        if (state === 3) return qsTr("Pausing")
        if (state === 4) return qsTr("Paused")
        if (state === 5) return qsTr("Cancelling")
        if (state === 6) return qsTr("Interrupted")
        if (state === 7) return qsTr("Completed")
        if (state === 8) return qsTr("Completed with issues")
        if (state === 9) return qsTr("Failed")
        if (state === 10) return qsTr("Superseded")
        return qsTr("Ready")
    }

    function verificationModeLabel(mode) {
        return mode === 1 ? qsTr("Manual full pass") : qsTr("Background slice")
    }

    function verificationOrderLabel(order) {
        return order === 1 ? qsTr("oldest verification first") : qsTr("canonical order")
    }

    function formatElapsed(elapsedMs) {
        if (elapsedMs === undefined || elapsedMs === null || elapsedMs < 0)
            return qsTr("preparing")
        var totalSeconds = Math.floor(elapsedMs / 1000)
        var hours = Math.floor(totalSeconds / 3600)
        var minutes = Math.floor((totalSeconds % 3600) / 60)
        var seconds = totalSeconds % 60
        function twoDigits(value) { return value < 10 ? "0" + value : "" + value }
        return twoDigits(hours) + ":" + twoDigits(minutes) + ":" + twoDigits(seconds)
    }

    function scopeRunOutcome(row) {
        if (row.unavailable)
            return qsTr("Unavailable; will be checked next time")
        if (row.runWithIssues || Number(row.runUnresolved || 0) > 0)
            return qsTr("Completed with issues")
        // The controller exposes the durable run-state label as "Complete".
        if (Number(row.runRemaining) === 0 && row.runStateLabel === "Complete")
            return qsTr("Complete")
        if (Number(row.runRemaining) > 0)
            return qsTr("In progress")
        return qsTr("Waiting for verification")
    }

    background: Rectangle {
        color: FluentTheme.surface
        radius: FluentTheme.surfaceRadius
        border.color: FluentTheme.stroke
        border.width: 1
    }

    header: Rectangle {
        implicitHeight: 72
        color: FluentTheme.surfaceSecondary
        radius: FluentTheme.surfaceRadius

        ColumnLayout {
            anchors.fill: parent
            anchors.margins: FluentTheme.space16
            spacing: 2

            Text {
                Layout.fillWidth: true
                text: qsTr("Check saved results")
                color: FluentTheme.textPrimary
                font.family: FluentTheme.strongFontFamily
                font.pixelSize: 20
            }
            Text {
                Layout.fillWidth: true
                text: qsTr("Find files that moved, changed, or were deleted since the last scan.")
                color: FluentTheme.textSecondary
                font.family: FluentTheme.fontFamily
                font.pixelSize: 12
                elide: Text.ElideRight
            }
        }
    }

    footer: Rectangle {
        objectName: "cacheHealthFooter"
        implicitHeight: cacheHealthFooterContent.implicitHeight + FluentTheme.space12 * 2
        color: FluentTheme.surfaceSecondary
        radius: FluentTheme.surfaceRadius

        ColumnLayout {
            id: cacheHealthFooterContent
            anchors.fill: parent
            anchors.margins: FluentTheme.space12
            spacing: FluentTheme.space8

            Text {
                Layout.fillWidth: true
                text: root.controller ? root.controller.cacheHealthStatus : ""
                color: FluentTheme.textSecondary
                font.pixelSize: 11
                wrapMode: Text.Wrap
                maximumLineCount: 2
                elide: Text.ElideRight
                Accessible.name: qsTr("Saved results status")
                Accessible.description: text
            }

            GridLayout {
                objectName: "cacheHealthFooterActions"
                Layout.fillWidth: true
                Layout.minimumWidth: 0
                columns: root.width >= 700 ? 3 : root.width >= 520 ? 2 : 1
                columnSpacing: FluentTheme.space8
                rowSpacing: FluentTheme.space8

                FluentButton {
                    objectName: "copyCacheHealthButton"
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    text: qsTr("Copy summary")
                    visible: root.showTechnicalDetails
                    enabled: root.controller !== null
                    accessibleDescription: qsTr("Copy a summary of saved scan data for support")
                    onClicked: root.controller.copyCacheHealthSummary()
                }
                FluentButton {
                    objectName: "copyStorageDiagnosticsButton"
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    text: qsTr("Copy technical details")
                    visible: root.showTechnicalDetails
                    enabled: root.controller
                             && (root.controller.storageDiagnosticsAvailable
                                 || root.controller.storageDiagnosticsUnavailableReason.length > 0)
                    accessibleDescription: qsTr("Copy technical details about saved scan data for support")
                    onClicked: root.controller.copyStorageDiagnostics()
                }
                FluentButton {
                    objectName: "resetScanCacheButton"
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    text: qsTr("Clear saved data…")
                    enabled: root.controller && root.controller.canResetScanCache
                    accessibleDescription: enabled
                                           ? qsTr("Remove saved scan data after you confirm. Your files are not affected.")
                                           : root.controller.resetScanCacheBlockReason
                    onClicked: cacheHealthResetScanCacheDialog.open()
                    ToolTip.visible: hovered && !enabled
                    ToolTip.text: root.controller ? root.controller.resetScanCacheBlockReason : ""
                }
                FluentButton {
                    objectName: "optimizeStorageButton"
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    text: qsTr("Free up space")
                    visible: !root.controller || !root.controller.storageMaintenanceInProgress
                    enabled: root.controller && root.controller.canOptimizeStorage
                    accessibleDescription: enabled
                                           ? qsTr("Remove old saved scan data to free disk space. Your files are not affected.")
                                           : root.controller.optimizeStorageBlockReason
                    onClicked: root.controller.optimizeStorage()
                    ToolTip.visible: hovered && !enabled
                    ToolTip.text: root.controller ? root.controller.optimizeStorageBlockReason : ""
                }
                FluentButton {
                    objectName: "cancelStorageOptimizationButton"
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    text: qsTr("Cancel")
                    visible: root.controller && root.controller.storageMaintenanceInProgress
                    enabled: root.controller && root.controller.canCancelStorageOptimization
                    accessibleDescription: enabled
                                           ? qsTr("Stop freeing up space. Progress so far is kept.")
                                           : root.controller ? root.controller.storageMaintenanceStage : ""
                    onClicked: root.controller.cancelStorageOptimization()
                    ToolTip.visible: hovered && !enabled
                    ToolTip.text: accessibleDescription
                }
                FluentButton {
                    objectName: "closeCacheHealthButton"
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    text: qsTr("Close")
                    kind: "primary"
                    enabled: true
                    accessibleDescription: qsTr("Close this window; a check in progress continues in the background")
                    onClicked: root.close()
                }
            }
        }
    }

    Dialog {
        id: cacheHealthResetScanCacheDialog
        objectName: "cacheHealthResetScanCacheDialog"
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
                text: qsTr("This removes all saved scan results. Your files are not affected.")
                color: FluentTheme.textPrimary
                font.family: FluentTheme.strongFontFamily
                wrapMode: Text.Wrap
            }
            Text {
                Layout.fillWidth: true
                text: qsTr("Your scan locations, skipped folders, settings, and Recycle Bin history are kept. The next scan starts fresh when you start it.")
                color: FluentTheme.textSecondary
                wrapMode: Text.Wrap
            }
        }
    }

    contentItem: Flickable {
        id: cacheHealthFlickable
        objectName: "cacheHealthFlickable"
        clip: true
        contentWidth: width
        contentHeight: cacheHealthContent.implicitHeight
        boundsBehavior: Flickable.StopAtBounds
        ScrollBar.vertical: FluentScrollBar {
            objectName: "cacheHealthVerticalScrollBar"
            policy: ScrollBar.AsNeeded
        }

        ColumnLayout {
            id: cacheHealthContent
            width: cacheHealthFlickable.width
            spacing: FluentTheme.space12

            ColumnLayout {
                objectName: "cacheHealthSimpleSummary"
                Layout.fillWidth: true
                Layout.minimumWidth: 0
                spacing: 2

                Text {
                    objectName: "cacheHealthSimpleSummaryText"
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    text: root.healthSummaryTitle()
                    color: root.healthNeedsAttention ? FluentTheme.warning : FluentTheme.textPrimary
                    font.family: FluentTheme.strongFontFamily
                    font.pixelSize: 14
                    wrapMode: Text.Wrap
                    Accessible.name: qsTr("Saved results summary")
                    Accessible.description: text
                }
                Text {
                    objectName: "cacheHealthSimpleSummaryDetailText"
                    visible: text.length > 0
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    text: root.healthSummaryDetail()
                    color: FluentTheme.textSecondary
                    wrapMode: Text.Wrap
                    Accessible.name: qsTr("What to do")
                    Accessible.description: text
                }
                Text {
                    objectName: "cacheHealthSavedDataSizeText"
                    visible: !!root.controller && root.controller.databaseFootprintBytes > 0
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    text: root.controller
                          ? qsTr("Saved scan data uses %1")
                            .arg(root.controller.formatBytesForUi(root.controller.databaseFootprintBytes))
                          : ""
                    color: FluentTheme.textSecondary
                    wrapMode: Text.Wrap
                    Accessible.name: qsTr("Size of saved scan data")
                    Accessible.description: text
                }
            }

            Rectangle {
                objectName: "cacheHealthStorageMaintenancePanel"
                Layout.fillWidth: true
                Layout.minimumWidth: 0
                visible: root.controller && (root.controller.storageMaintenanceInProgress
                         || root.controller.storageMaintenanceError.length > 0
                         || root.controller.storageMaintenanceRowsRemoved > 0
                         || root.controller.storageMaintenanceSessionsCleared > 0
                         || root.controller.storageMaintenanceReclaimedBytes > 0)
                implicitHeight: storageMaintenanceContent.implicitHeight + FluentTheme.space12 * 2
                color: FluentTheme.surfaceSecondary
                radius: FluentTheme.controlRadius
                border.color: FluentTheme.stroke

                ColumnLayout {
                    id: storageMaintenanceContent
                    anchors.fill: parent
                    anchors.margins: FluentTheme.space12
                    spacing: FluentTheme.space8

                    Text {
                        objectName: "cacheHealthStorageMaintenanceStatusText"
                        Layout.fillWidth: true
                        Layout.minimumWidth: 0
                        text: !root.controller ? "" : root.controller.storageMaintenanceInProgress
                              ? root.controller.storageMaintenanceStage
                              : root.controller.storageMaintenanceError.length > 0
                                ? root.controller.storageMaintenanceError
                                : root.controller.storageLastMaintenanceOutcome
                        color: root.controller && root.controller.storageMaintenanceError.length > 0
                               ? FluentTheme.danger : FluentTheme.textPrimary
                        wrapMode: Text.Wrap
                        Accessible.name: qsTr("Storage maintenance status")
                        Accessible.description: text
                    }
                    Text {
                        objectName: "cacheHealthStorageMaintenanceProgressText"
                        Layout.fillWidth: true
                        Layout.minimumWidth: 0
                        text: root.controller ? qsTr("%1 records removed · %2 old scans cleared · %3 recovered")
                              .arg(root.controller.formatCountForUi(root.controller.storageMaintenanceRowsRemoved))
                              .arg(root.controller.formatCountForUi(root.controller.storageMaintenanceSessionsCleared))
                              .arg(root.controller.formatBytesForUi(root.controller.storageMaintenanceReclaimedBytes)) : ""
                        color: FluentTheme.textSecondary
                        wrapMode: Text.Wrap
                        Accessible.name: qsTr("Free up space progress")
                        Accessible.description: text
                    }
                }
            }

            Rectangle {
                id: cacheVerificationActionPanel
                objectName: "cacheVerificationActionPanel"
                Layout.fillWidth: true
                Layout.minimumWidth: 0
                Layout.preferredWidth: parent ? parent.width : 0
                Layout.maximumWidth: parent ? parent.width : Infinity
                readonly property real requiredHeight: Math.max(
                    304,
                    healthActionColumn.implicitHeight + FluentTheme.space12 * 2
                )
                // Size the panel from wrapped content and the responsive action grid;
                // an inner item's y position can remain stale after resizing.
                implicitHeight: requiredHeight
                Layout.minimumHeight: requiredHeight
                Layout.preferredHeight: requiredHeight
                color: FluentTheme.surfaceSecondary
                radius: FluentTheme.controlRadius
                border.color: FluentTheme.stroke

                Item {
                    id: healthActionColumn
                    objectName: "cacheVerificationActionColumn"
                    anchors.fill: parent
                    anchors.margins: FluentTheme.space12
                    implicitHeight: cacheVerificationSummaryText.height
                                    + FluentTheme.space8
                                    + healthActionControlsHost.height

                    Text {
                        id: cacheVerificationSummaryText
                        objectName: "cacheVerificationSummaryText"
                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.top: parent.top
                        // The durable run id is assigned after the short
                        // reservation/counting phase.  Keep showing the
                        // active lifecycle during that gap instead of
                        // falling back to the previous run's timestamp.
                        text: root.controller
                                   && (root.controller.cacheVerificationRunId
                                       || (root.controller.cacheVerificationState >= 1
                                           && root.controller.cacheVerificationState <= 10))
                              ? qsTr("%1 · %2 of %3 checked · %4 remaining%5")
                                .arg(root.verificationStateLabel(
                                       root.controller.cacheVerificationState,
                                       root.controller.cacheVerificationRemaining))
                                .arg(root.controller.formatCountForUi(root.controller.cacheVerificationChecked || 0))
                                .arg(root.controller.cacheVerificationTotal < 0
                                     ? qsTr("preparing")
                                     : root.controller.formatCountForUi(root.controller.cacheVerificationTotal))
                                .arg(root.controller.cacheVerificationRemaining < 0
                                     ? qsTr("preparing")
                                     : root.controller.formatCountForUi(root.controller.cacheVerificationRemaining))
                                .arg((root.controller.cacheVerificationCurrentScope || "").length > 0
                                     ? qsTr(" · %1").arg(root.controller.cacheVerificationCurrentScope)
                                     : "")
                              : root.controller && root.controller.cacheHealthLastRun.length > 0
                                ? qsTr("Last checked: %1").arg(root.controller.cacheHealthLastRun)
                                : qsTr("Not checked yet.")
                        color: FluentTheme.textSecondary
                        font.pixelSize: 11
                        wrapMode: Text.Wrap
                        maximumLineCount: 2
                        elide: Text.ElideRight
                        height: implicitHeight
                        Accessible.name: qsTr("Check progress")
                        Accessible.description: text
                    }
                    Item {
                        id: healthActionControlsHost
                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.top: cacheVerificationSummaryText.bottom
                        anchors.topMargin: FluentTheme.space8
                        height: healthActionControls.height

                        Item {
                            id: healthActionControls
                            objectName: "cacheVerificationActionControls"
                            anchors.left: parent.left
                            anchors.right: parent.right
                            anchors.top: parent.top
                            height: cacheVerificationOldestFirstCheckBox.height
                                    + FluentTheme.space8
                                    + healthActionButtons.height

                            CheckBox {
                                id: cacheVerificationOldestFirstCheckBox
                                objectName: "cacheVerificationOldestFirstCheckBox"
                                anchors.left: parent.left
                                anchors.right: parent.right
                                anchors.top: parent.top
                                text: qsTr("Check older files first")
                                height: Math.max(64, implicitHeight)
                                enabled: root.controller
                                         && !(root.controller.cacheVerificationState >= 1
                                              && root.controller.cacheVerificationState <= 6)
                                contentItem: Text {
                                    text: cacheVerificationOldestFirstCheckBox.text
                                    font: cacheVerificationOldestFirstCheckBox.font
                                    color: cacheVerificationOldestFirstCheckBox.palette.windowText
                                    wrapMode: Text.Wrap
                                    verticalAlignment: Text.AlignVCenter
                                    leftPadding: cacheVerificationOldestFirstCheckBox.indicator
                                                  ? cacheVerificationOldestFirstCheckBox.indicator.width
                                                    + cacheVerificationOldestFirstCheckBox.spacing
                                                  : 0
                                }
                                onToggled: {
                                    if (root.controller)
                                        root.controller.setCacheVerificationPrioritizeOldest(checked)
                                    Qt.callLater(function() {
                                        if (!cacheVerificationOldestFirstCheckBox)
                                            return
                                        cacheVerificationOldestFirstCheckBox.checked = Qt.binding(function() {
                                            return root.controller
                                                   ? root.controller.cacheVerificationPrioritizeOldest
                                                   : true
                                        })
                                    })
                                }
                                Accessible.name: qsTr("Check older files first")
                                Accessible.description: qsTr("Check files that were never checked first, then those checked longest ago")
                            }

                            Binding {
                                target: cacheVerificationOldestFirstCheckBox
                                property: "checked"
                                value: root.controller ? root.controller.cacheVerificationPrioritizeOldest : true
                            }

                            // Keep action placement deterministic at compact
                            // widths.  GridLayout can retain an intrinsic
                            // label column while a popup is being resized;
                            // explicit cells avoid clipping and stale rows.
                            Item {
                                id: healthActionButtons
                                objectName: "cacheVerificationActionGrid"
                                anchors.left: parent.left
                                anchors.right: parent.right
                                anchors.top: cacheVerificationOldestFirstCheckBox.bottom
                                anchors.topMargin: FluentTheme.space8
                                // Use the popup width for the breakpoint rather
                                // than the inner content width.  The latter is
                                // narrower after padding, which would make a
                                // 520 px dialog unexpectedly use the compact
                                // one-column layout.
                                readonly property int columns: root.width >= 520 ? 2 : 1
                                readonly property real columnSpacing: FluentTheme.space8
                                readonly property real rowSpacing: FluentTheme.space8
                                readonly property bool pauseVisible: root.controller
                                                                   && (root.controller.cacheVerificationCanPause
                                                                       || root.controller.cacheVerificationState === 3)
                                readonly property bool resumeVisible: root.controller
                                                                    && root.controller.cacheVerificationCanResume
                                readonly property bool cancelVisible: root.controller
                                                                    && root.controller.cacheVerificationCanCancel
                                readonly property bool restartVisible: root.controller
                                                                     && root.controller.cacheVerificationCanRestart
                                function actionIsVisible(index) {
                                    if (index === 0 || index === 5)
                                        return true
                                    if (index === 1)
                                        return pauseVisible
                                    if (index === 2)
                                        return resumeVisible
                                    if (index === 3)
                                        return cancelVisible
                                    return restartVisible
                                }
                                function actionRank(index) {
                                    // Keep the two idle actions together.  A
                                    // resume/pause control may be visible at
                                    // the same time, but it must not push
                                    // Refresh onto a different row from
                                    // Verify all now.
                                    if (index === 0)
                                        return 0
                                    if (index === 5)
                                        return actionIsVisible(0) ? 1 : 0

                                    var rank = actionIsVisible(0) ? 2 : 0
                                    for (var candidate = 1; candidate < index; ++candidate) {
                                        if (actionIsVisible(candidate))
                                            ++rank
                                    }
                                    return rank
                                }
                                function actionRow(index) {
                                    return Math.floor(actionRank(index) / columns)
                                }
                                function actionColumn(index) {
                                    return actionRank(index) % columns
                                }
                                readonly property int visibleActionCount: {
                                    var count = 0
                                    for (var index = 0; index < 6; ++index) {
                                        if (actionIsVisible(index))
                                            ++count
                                    }
                                    return count
                                }
                                readonly property int rowCount: Math.max(
                                    1, Math.ceil(visibleActionCount / columns))
                                readonly property real rowHeight: Math.max(
                                    40,
                                    verifyCacheHealthButton.implicitHeight,
                                    pauseCacheVerificationButton.implicitHeight,
                                    resumeCacheVerificationButton.implicitHeight,
                                    cancelCacheVerificationButton.implicitHeight,
                                    restartCacheVerificationButton.implicitHeight,
                                    refreshCacheHealthButton.implicitHeight
                                )
                                readonly property real cellWidth: columns > 1
                                                                   ? Math.max(0, (width - columnSpacing)
                                                                                 / columns)
                                                                   : width
                                height: rowHeight * rowCount
                                        + rowSpacing * Math.max(0, rowCount - 1)

                                FluentButton {
                                    id: verifyCacheHealthButton
                                    objectName: "verifyCacheHealthButton"
                                    text: qsTr("Check all now")
                                    x: healthActionButtons.actionColumn(0)
                                       * (healthActionButtons.cellWidth + healthActionButtons.columnSpacing)
                                    y: healthActionButtons.actionRow(0)
                                       * (healthActionButtons.rowHeight + healthActionButtons.rowSpacing)
                                    width: healthActionButtons.cellWidth
                                    height: healthActionButtons.rowHeight
                                    implicitWidth: 0
                                    kind: "primary"
                                    enabled: root.controller && (root.controller.cacheVerificationCanStart !== undefined
                                                                   ? root.controller.cacheVerificationCanStart
                                                                   : root.controller.cacheHealthCanVerify)
                                    accessibleDescription: enabled
                                                           ? qsTr("Check every saved file in your scan locations")
                                                           : qsTr("Available when the current scan or task finishes")
                                    onClicked: root.controller.startFullCacheVerification !== undefined
                                               ? root.controller.startFullCacheVerification()
                                               : root.controller.verifyCacheHealth()
                                }
                                FluentButton {
                                    id: pauseCacheVerificationButton
                                    objectName: "pauseCacheVerificationButton"
                                    text: qsTr("Pause")
                                    x: healthActionButtons.actionColumn(1)
                                       * (healthActionButtons.cellWidth + healthActionButtons.columnSpacing)
                                    y: healthActionButtons.actionRow(1)
                                       * (healthActionButtons.rowHeight + healthActionButtons.rowSpacing)
                                    width: healthActionButtons.cellWidth
                                    height: healthActionButtons.rowHeight
                                    implicitWidth: 0
                                    visible: healthActionButtons.pauseVisible
                                    enabled: root.controller && root.controller.cacheVerificationCanPause
                                    accessibleDescription: qsTr("Pause at the next safe point")
                                    onClicked: root.controller.pauseFullCacheVerification()
                                }
                                FluentButton {
                                    id: resumeCacheVerificationButton
                                    objectName: "resumeCacheVerificationButton"
                                    text: qsTr("Resume")
                                    x: healthActionButtons.actionColumn(2)
                                       * (healthActionButtons.cellWidth + healthActionButtons.columnSpacing)
                                    y: healthActionButtons.actionRow(2)
                                       * (healthActionButtons.rowHeight + healthActionButtons.rowSpacing)
                                    width: healthActionButtons.cellWidth
                                    height: healthActionButtons.rowHeight
                                    implicitWidth: 0
                                    visible: healthActionButtons.resumeVisible
                                    enabled: root.controller && root.controller.cacheVerificationCanResume
                                    accessibleDescription: qsTr("Continue the paused check")
                                    onClicked: root.controller.resumeFullCacheVerification()
                                }
                                FluentButton {
                                    id: cancelCacheVerificationButton
                                    objectName: "cancelCacheVerificationButton"
                                    text: qsTr("Cancel")
                                    x: healthActionButtons.actionColumn(3)
                                       * (healthActionButtons.cellWidth + healthActionButtons.columnSpacing)
                                    y: healthActionButtons.actionRow(3)
                                       * (healthActionButtons.rowHeight + healthActionButtons.rowSpacing)
                                    width: healthActionButtons.cellWidth
                                    height: healthActionButtons.rowHeight
                                    implicitWidth: 0
                                    visible: healthActionButtons.cancelVisible
                                    enabled: root.controller && root.controller.cacheVerificationCanCancel
                                    accessibleDescription: qsTr("Stop the check; progress is saved")
                                    onClicked: root.controller.cancelFullCacheVerification()
                                }
                                FluentButton {
                                    id: restartCacheVerificationButton
                                    objectName: "restartCacheVerificationButton"
                                    text: healthActionButtons.width < 480
                                           ? qsTr("Restart") : qsTr("Restart from beginning")
                                    x: healthActionButtons.actionColumn(4)
                                       * (healthActionButtons.cellWidth + healthActionButtons.columnSpacing)
                                    y: healthActionButtons.actionRow(4)
                                       * (healthActionButtons.rowHeight + healthActionButtons.rowSpacing)
                                    width: healthActionButtons.cellWidth
                                    height: healthActionButtons.rowHeight
                                    implicitWidth: 0
                                    visible: healthActionButtons.restartVisible
                                    enabled: root.controller && root.controller.cacheVerificationCanRestart
                                    accessibleDescription: qsTr("Start the check again from the beginning")
                                    onClicked: restartVerificationConfirmation.open()
                                }
                                FluentButton {
                                    id: refreshCacheHealthButton
                                    objectName: "refreshCacheHealthButton"
                                    text: qsTr("Refresh")
                                    // Bind directly to the popup breakpoint to avoid stale
                                    // GridLayout rows after resizing into one-column mode.
                                    x: healthActionButtons.actionColumn(5)
                                       * (healthActionButtons.cellWidth + healthActionButtons.columnSpacing)
                                    y: healthActionButtons.actionRow(5)
                                       * (healthActionButtons.rowHeight + healthActionButtons.rowSpacing)
                                    width: healthActionButtons.cellWidth
                                    height: healthActionButtons.rowHeight
                                    implicitWidth: 0
                                    enabled: root.controller !== null
                                    accessibleDescription: qsTr("Refresh these results")
                                    onClicked: root.controller.refreshCacheHealth()
                                }
                            }
                        }
                    }
                }
            }

            Text {
                visible: !root.controller || root.controller.cacheHealthScopeRows.length === 0
                Layout.fillWidth: true
                text: qsTr("No scan locations to check yet.")
                color: FluentTheme.textSecondary
                wrapMode: Text.Wrap
            }

            FluentButton {
                objectName: "cacheHealthTechnicalDetailsButton"
                Layout.alignment: Qt.AlignLeft
                kind: "subtle"
                text: root.showTechnicalDetails ? qsTr("Hide technical details") : qsTr("Show technical details")
                accessibleDescription: qsTr("Show or hide detailed counts, storage information, and per-folder status")
                onClicked: root.showTechnicalDetails = !root.showTechnicalDetails
            }

            GridLayout {
                id: cacheHealthSummaryBadges
                objectName: "cacheHealthSummaryBadges"
                visible: root.showTechnicalDetails
                Layout.fillWidth: true
                Layout.minimumWidth: 0
                Layout.minimumHeight: 56
                Layout.preferredHeight: 56
                columns: 2
                columnSpacing: FluentTheme.space8
                rowSpacing: FluentTheme.space8

                StatusBadge {
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    text: qsTr("Removed %1")
                          .arg(root.controller
                               ? root.controller.formatCountForUi(root.controller.cacheHealthConfirmedStaleCount)
                               : "0")
                    tone: "accent"
                }
                StatusBadge {
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    text: qsTr("Changed %1")
                          .arg(root.controller
                               ? root.controller.formatCountForUi(root.controller.cacheHealthChangedCount)
                               : "0")
                    tone: "info"
                }
                StatusBadge {
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    text: qsTr("Unavailable %1")
                          .arg(root.controller
                               ? root.controller.formatCountForUi(root.controller.cacheHealthUnavailableCount)
                               : "0")
                    tone: "warning"
                }
                StatusBadge {
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    text: qsTr("Unresolved %1")
                          .arg(root.controller
                               ? root.controller.formatCountForUi(root.controller.cacheHealthUnresolvedCount)
                               : "0")
                    tone: "warning"
                }
            }

            Rectangle {
                id: storageDiagnosticsPanel
                objectName: "storageDiagnosticsPanel"
                visible: root.showTechnicalDetails
                Layout.fillWidth: true
                Layout.minimumWidth: 0
                implicitHeight: storageDiagnosticsColumn.implicitHeight + FluentTheme.space12 * 2
                color: FluentTheme.surfaceSecondary
                radius: FluentTheme.controlRadius
                border.color: FluentTheme.stroke

                ColumnLayout {
                    id: storageDiagnosticsColumn
                    anchors.fill: parent
                    anchors.margins: FluentTheme.space12
                    spacing: FluentTheme.space8

                    Text {
                        Layout.fillWidth: true
                        text: qsTr("Saved scan data storage")
                        color: FluentTheme.textPrimary
                        font.family: FluentTheme.strongFontFamily
                        font.pixelSize: 14
                    }
                    Text {
                        objectName: "storageDiagnosticsAvailabilityText"
                        Layout.fillWidth: true
                        text: root.controller && root.controller.storageDiagnosticsLoading
                              ? qsTr("Reading saved scan data without changing it…")
                              : root.controller && root.controller.storageDiagnosticsAvailable
                                ? qsTr("Read-only snapshot available")
                                : root.controller
                                  ? root.controller.storageDiagnosticsUnavailableReason
                                  : qsTr("Unavailable")
                        color: root.controller && root.controller.storageDiagnosticsAvailable
                               ? FluentTheme.success : FluentTheme.warning
                        wrapMode: Text.Wrap
                        Accessible.name: qsTr("Storage diagnostics availability")
                        Accessible.description: text
                    }

                    CheckBox {
                        id: storageAdvanced
                        objectName: "cacheHealthStorageAdvancedCheckBox"
                        text: qsTr("More storage details")
                        Accessible.description: qsTr("Show database file sizes and counts without running analysis")
                    }

                    GridLayout {
                        visible: storageAdvanced.checked
                        Layout.fillWidth: true
                        Layout.minimumWidth: 0
                        columns: root.width >= 520 ? 2 : 1
                        columnSpacing: FluentTheme.space12
                        rowSpacing: FluentTheme.space4

                        Text { text: qsTr("Main / WAL / SHM"); color: FluentTheme.textSecondary }
                        Text {
                            objectName: "storageDiagnosticsFootprintText"
                            Layout.fillWidth: true
                            Layout.minimumWidth: 0
                            text: root.controller && root.controller.storageDiagnosticsAvailable
                                  ? qsTr("%1 / %2 / %3")
                                      .arg(root.controller.formatBytesForUi(root.controller.storageMainBytes))
                                      .arg(root.controller.formatBytesForUi(root.controller.storageWalBytes))
                                      .arg(root.controller.formatBytesForUi(root.controller.storageShmBytes))
                                  : qsTr("Unavailable")
                            color: FluentTheme.textPrimary
                            wrapMode: Text.Wrap
                            Accessible.name: qsTr("Storage footprint")
                            Accessible.description: text
                        }

                        Text { text: qsTr("Pages / freelist"); color: FluentTheme.textSecondary }
                        Text {
                            objectName: "storageDiagnosticsPagesText"
                            Layout.fillWidth: true
                            Layout.minimumWidth: 0
                            text: root.controller && root.controller.storageDiagnosticsAvailable
                                  ? qsTr("%1 / %2")
                                      .arg(root.controller.formatCountForUi(root.controller.storagePageCount))
                                      .arg(root.controller.formatCountForUi(root.controller.storageFreelistPages))
                                  : qsTr("Unavailable")
                            color: FluentTheme.textPrimary
                            wrapMode: Text.Wrap
                            Accessible.name: qsTr("Page and freelist counts")
                            Accessible.description: text
                        }

                        Text { text: qsTr("Sessions / frontier"); color: FluentTheme.textSecondary }
                        Text {
                            objectName: "storageDiagnosticsSessionsText"
                            Layout.fillWidth: true
                            Layout.minimumWidth: 0
                            text: root.controller && root.controller.storageDiagnosticsAvailable
                                  && root.controller.storageDiscoverySessions >= 0
                                  && root.controller.storageDiscoveryDirectoryRows >= 0
                                  ? qsTr("%1 / %2")
                                      .arg(root.controller.formatCountForUi(root.controller.storageDiscoverySessions))
                                      .arg(root.controller.formatCountForUi(root.controller.storageDiscoveryDirectoryRows))
                                  : qsTr("Unavailable")
                            color: FluentTheme.textPrimary
                            wrapMode: Text.Wrap
                            Accessible.name: qsTr("Session and frontier counts")
                            Accessible.description: text
                        }

                        Text { text: qsTr("Last maintenance"); color: FluentTheme.textSecondary }
                        Text {
                            objectName: "storageDiagnosticsLastMaintenanceText"
                            Layout.fillWidth: true
                            Layout.minimumWidth: 0
                            text: root.controller
                                  ? root.controller.storageLastMaintenanceOutcome
                                  : qsTr("Unavailable")
                            color: FluentTheme.textPrimary
                            wrapMode: Text.Wrap
                            Accessible.name: qsTr("Last storage maintenance outcome")
                            Accessible.description: text
                        }
                    }

                    RowLayout {
                        Layout.fillWidth: true
                        spacing: FluentTheme.space8
                        Item { Layout.fillWidth: true }
                        FluentButton {
                            objectName: "refreshStorageSummaryButton"
                            text: qsTr("Refresh")
                            enabled: root.controller && root.controller.canRefreshStorageDiagnostics
                            accessibleDescription: qsTr("Refresh the size of saved scan data without detailed analysis")
                            onClicked: root.controller.refreshStorageSummary()
                        }
                        FluentButton {
                            objectName: "refreshStorageDiagnosticsButton"
                            visible: storageAdvanced.checked
                            text: qsTr("Run detailed analysis")
                            enabled: root.controller && root.controller.canRefreshStorageDiagnostics
                            accessibleDescription: enabled
                                ? qsTr("Count table rows and analyse table and index sizes")
                                : qsTr("Available after scanning and other tasks finish.")
                            onClicked: root.controller.refreshStorageDiagnostics()
                        }
                    }
                }
            }

            Rectangle {
                id: cacheVerificationTelemetryPanel
                objectName: "cacheVerificationTelemetryPanel"
                visible: root.showTechnicalDetails
                         && root.controller
                         && (root.controller.cacheVerificationRunId
                             || root.controller.cacheVerificationState !== 0
                             || root.controller.cacheVerificationElapsedMs > 0
                             || root.controller.cacheVerificationRemoved > 0
                             || root.controller.cacheVerificationChanged > 0
                             || root.controller.cacheVerificationUnresolved > 0)
                Layout.fillWidth: true
                implicitHeight: cacheVerificationTelemetryColumn.implicitHeight
                                + FluentTheme.space12 * 2
                color: FluentTheme.surfaceSecondary
                radius: FluentTheme.controlRadius
                border.color: FluentTheme.stroke
                Accessible.role: Accessible.Grouping
                Accessible.name: qsTr("Cache verification run details")
                Accessible.description: cacheVerificationTelemetryBoundaryText.text

                ColumnLayout {
                    id: cacheVerificationTelemetryColumn
                    anchors.fill: parent
                    anchors.margins: FluentTheme.space12
                    spacing: 3

                    Text {
                        objectName: "cacheVerificationModeText"
                        Layout.fillWidth: true
                        Layout.minimumWidth: 0
                        text: root.controller
                              ? qsTr("Mode: %1 · %2")
                                .arg(root.verificationModeLabel(root.controller.cacheVerificationMode))
                                .arg(root.verificationOrderLabel(root.controller.cacheVerificationOrder))
                              : ""
                        color: FluentTheme.textPrimary
                        font.family: FluentTheme.strongFontFamily
                        wrapMode: Text.Wrap
                        maximumLineCount: 2
                        elide: Text.ElideRight
                        Accessible.name: qsTr("Cache verification mode")
                        Accessible.description: text
                    }
                    Text {
                        objectName: "cacheVerificationRunStatusText"
                        Layout.fillWidth: true
                        Layout.minimumWidth: 0
                        text: root.controller
                              ? qsTr("Run: %1 · %2 of %3 checked · %4 remaining · %5 elapsed")
                                .arg(root.verificationStateLabel(
                                       root.controller.cacheVerificationState,
                                       root.controller.cacheVerificationRemaining))
                                .arg(root.controller.formatCountForUi(
                                       root.controller.cacheVerificationChecked || 0))
                                .arg(root.controller.cacheVerificationTotal < 0
                                     ? qsTr("preparing")
                                     : root.controller.formatCountForUi(root.controller.cacheVerificationTotal))
                                .arg(root.controller.cacheVerificationRemaining < 0
                                     ? qsTr("preparing")
                                     : root.controller.formatCountForUi(root.controller.cacheVerificationRemaining))
                                .arg(root.formatElapsed(root.controller.cacheVerificationElapsedMs))
                              : ""
                        color: FluentTheme.textSecondary
                        wrapMode: Text.Wrap
                        maximumLineCount: 2
                        elide: Text.ElideRight
                        Accessible.name: qsTr("Cache verification progress")
                        Accessible.description: text
                    }
                    Text {
                        objectName: "cacheVerificationOutcomeText"
                        Layout.fillWidth: true
                        Layout.minimumWidth: 0
                        text: root.controller
                              ? qsTr("Outcomes: %1 removed · %2 changed · %3 unresolved")
                                .arg(root.controller.formatCountForUi(root.controller.cacheVerificationRemoved || 0))
                                .arg(root.controller.formatCountForUi(root.controller.cacheVerificationChanged || 0))
                                .arg(root.controller.formatCountForUi(root.controller.cacheVerificationUnresolved || 0))
                              : ""
                        color: root.controller && root.controller.cacheVerificationUnresolved > 0
                               ? FluentTheme.warning : FluentTheme.textSecondary
                        wrapMode: Text.Wrap
                        maximumLineCount: 2
                        elide: Text.ElideRight
                        Accessible.name: qsTr("Cache verification outcomes")
                        Accessible.description: text
                    }
                    Text {
                        objectName: "cacheVerificationTelemetryBoundaryText"
                        id: cacheVerificationTelemetryBoundaryText
                        Layout.fillWidth: true
                        text: root.controller
                              ? qsTr("Safe boundary: %1%2")
                                .arg(root.controller.cacheHealthPhaseLabel || qsTr("Idle"))
                                .arg((root.controller.cacheVerificationWaitReason || "").length > 0
                                     ? qsTr(" · %1").arg(root.controller.cacheVerificationWaitReason)
                                     : "")
                              : ""
                        color: root.controller && (root.controller.cacheVerificationWaitReason || "").length > 0
                               ? FluentTheme.warning : FluentTheme.textSecondary
                        wrapMode: Text.Wrap
                        Accessible.name: qsTr("Cache verification safe-boundary activity")
                        Accessible.description: text
                    }
                    Text {
                        objectName: "cacheVerificationResumeStatusText"
                        Layout.fillWidth: true
                        Layout.minimumWidth: 0
                        visible: root.controller && root.controller.cacheVerificationSavedRunCompatible
                        text: root.controller
                              ? qsTr("Saved run: compatible; %1")
                                .arg((root.controller.cacheVerificationState === 4
                                      || root.controller.cacheVerificationState === 6)
                                     ? qsTr("resume is available")
                                     : qsTr("progress is safely persisted"))
                              : ""
                        color: FluentTheme.textSecondary
                        wrapMode: Text.Wrap
                        maximumLineCount: 2
                        elide: Text.ElideRight
                        Accessible.name: qsTr("Saved verification run")
                        Accessible.description: text
                    }
                }
            }

            Rectangle {
                objectName: "cacheHealthLiveStatusPanel"
                visible: root.showTechnicalDetails
                         && root.controller && (root.controller.cacheHealthVerificationInProgress
                                              || root.controller.cacheHealthPhase === 8
                                              || root.controller.cacheHealthPhase === 9)
                Layout.fillWidth: true
                // Reserve the complete four-line diagnostic block from the
                // first frame. Release font metrics can otherwise settle
                // after the parent layout and briefly clip the wait reason.
                implicitHeight: Math.max(
                    160,
                    cacheHealthLiveStatus.implicitHeight + FluentTheme.space12 * 2
                )
                color: FluentTheme.surfaceSecondary
                radius: FluentTheme.controlRadius
                border.color: root.controller && root.controller.cacheHealthPhase === 9
                              ? FluentTheme.warning : FluentTheme.stroke

                ColumnLayout {
                    id: cacheHealthLiveStatus
                    anchors.fill: parent
                    anchors.margins: FluentTheme.space12
                    spacing: 3

                    Text {
                        objectName: "cacheHealthVerificationModeText"
                        Layout.fillWidth: true
                        Layout.minimumWidth: 0
                        text: root.controller
                              ? qsTr("Mode: %1")
                                .arg(root.verificationModeLabel(root.controller.cacheVerificationMode))
                              : ""
                        color: FluentTheme.textSecondary
                        font.pixelSize: 11
                        wrapMode: Text.Wrap
                        maximumLineCount: 2
                        elide: Text.ElideRight
                        Accessible.name: qsTr("Cache verification mode")
                        Accessible.description: text
                    }
                    Text {
                        objectName: "cacheVerificationLiveStatusText"
                        Layout.fillWidth: true
                        Layout.minimumWidth: 0
                        text: root.controller
                              ? qsTr("%1 · %2 of %3 checked · %4 remaining")
                                .arg(root.controller.cacheHealthPhaseLabel || qsTr("Working"))
                                .arg(root.controller.formatCountForUi(root.controller.cacheHealthCheckedThisRun || 0))
                                .arg(root.controller.cacheVerificationTotal < 0
                                     ? qsTr("preparing")
                                     : root.controller.formatCountForUi(root.controller.cacheVerificationTotal))
                                .arg(root.controller.cacheVerificationRemaining < 0
                                     ? qsTr("preparing")
                                     : root.controller.formatCountForUi(root.controller.cacheVerificationRemaining))
                              : ""
                        color: FluentTheme.textPrimary
                        font.family: FluentTheme.strongFontFamily
                        wrapMode: Text.Wrap
                        maximumLineCount: 2
                        elide: Text.ElideRight
                    }
                    Text {
                        visible: root.controller && (root.controller.cacheHealthCurrentScope || "").length > 0
                        Layout.fillWidth: true
                        Layout.minimumWidth: 0
                        objectName: "cacheHealthLiveScopeText"
                        text: root.controller ? qsTr("Folder: %1").arg(root.controller.cacheHealthCurrentScope) : ""
                        color: FluentTheme.textSecondary
                        elide: Text.ElideMiddle
                    }
                    Text {
                        visible: root.controller && (root.controller.cacheHealthWaitReason || "").length > 0
                        Layout.fillWidth: true
                        Layout.minimumWidth: 0
                        objectName: "cacheHealthLiveWaitText"
                        text: root.controller ? root.controller.cacheHealthWaitReason : ""
                        color: FluentTheme.warning
                        wrapMode: Text.Wrap
                    }
                }
            }

            Repeater {
                objectName: "cacheHealthScopeRepeater"
                model: root.controller ? root.controller.cacheHealthScopeRows : []

                delegate: Rectangle {
                    id: scopeDelegate
                    required property var modelData
                    objectName: "cacheHealthScopeRow"
                    visible: root.showTechnicalDetails
                    Layout.fillWidth: true
                    implicitHeight: scopeRow.implicitHeight + FluentTheme.space12 * 2
                    color: FluentTheme.surfaceSecondary
                    radius: FluentTheme.controlRadius
                    border.color: scopeDelegate.modelData.unavailable || scopeDelegate.modelData.unresolved > 0
                                  ? FluentTheme.warning : FluentTheme.stroke

                    RowLayout {
                        id: scopeRow
                        anchors.fill: parent
                        anchors.margins: FluentTheme.space12
                        spacing: FluentTheme.space8

                        ColumnLayout {
                            Layout.fillWidth: true
                            spacing: 3
                            Text {
                                Layout.fillWidth: true
                                text: scopeDelegate.modelData.scope || qsTr("Unknown location")
                                color: FluentTheme.textPrimary
                                font.family: FluentTheme.strongFontFamily
                                elide: Text.ElideMiddle
                                ToolTip.visible: scopeHover.hovered
                                ToolTip.text: text
                                HoverHandler { id: scopeHover }
                            }
                            Text {
                                objectName: "cacheHealthScopeStatusText"
                                Layout.fillWidth: true
                                Layout.minimumWidth: 0
                                text: scopeDelegate.modelData.manualRun
                                      ? qsTr("Full run: %1 · %2 of %3 checked · %4 remaining · %5 unresolved")
                                        .arg(scopeDelegate.modelData.runStateLabel || qsTr("Queued"))
                                        .arg(root.controller.formatCountForUi(scopeDelegate.modelData.runChecked || 0))
                                        .arg(scopeDelegate.modelData.runTotal < 0
                                             ? qsTr("preparing")
                                             : root.controller.formatCountForUi(scopeDelegate.modelData.runTotal))
                                        .arg(scopeDelegate.modelData.runRemaining < 0
                                             ? qsTr("preparing")
                                             : root.controller.formatCountForUi(scopeDelegate.modelData.runRemaining))
                                        .arg(root.controller.formatCountForUi(scopeDelegate.modelData.runUnresolved || 0))
                                      : qsTr("%1 · %2 checked · %3 removed · %4 changed · %5 unresolved")
                                        .arg(scopeDelegate.modelData.stateLabel || qsTr("Not verified"))
                                        .arg(root.controller.formatCountForUi(scopeDelegate.modelData.checked || 0))
                                        .arg(root.controller.formatCountForUi(scopeDelegate.modelData.removed || 0))
                                        .arg(root.controller.formatCountForUi(scopeDelegate.modelData.changed || 0))
                                        .arg(root.controller.formatCountForUi(scopeDelegate.modelData.unresolved || 0))
                                color: scopeDelegate.modelData.unavailable || scopeDelegate.modelData.unresolved > 0
                                       || scopeDelegate.modelData.runWithIssues
                                       ? FluentTheme.warning : FluentTheme.textSecondary
                                font.pixelSize: 11
                                wrapMode: Text.Wrap
                                maximumLineCount: 2
                                elide: Text.ElideRight
                            }
                            Text {
                                objectName: "cacheHealthScopeRunOutcomeText"
                                visible: !!scopeDelegate.modelData.manualRun
                                Layout.fillWidth: true
                                Layout.minimumWidth: 0
                                text: scopeDelegate.modelData.manualRun
                                      ? qsTr("Run outcome: %1 · %2 unresolved")
                                        .arg(root.scopeRunOutcome(scopeDelegate.modelData))
                                        .arg(root.controller.formatCountForUi(
                                          scopeDelegate.modelData.runUnresolved || 0))
                                      : ""
                                color: scopeDelegate.modelData.unavailable
                                       || scopeDelegate.modelData.runWithIssues
                                       || scopeDelegate.modelData.runUnresolved > 0
                                       ? FluentTheme.warning : FluentTheme.textSecondary
                                font.pixelSize: 11
                                wrapMode: Text.Wrap
                                maximumLineCount: 2
                                elide: Text.ElideRight
                                Accessible.name: qsTr("Folder check outcome")
                                Accessible.description: text
                            }
                            Text {
                                visible: (scopeDelegate.modelData.reason || "").length > 0
                                Layout.fillWidth: true
                                text: scopeDelegate.modelData.reason || ""
                                color: FluentTheme.textSecondary
                                font.pixelSize: 11
                                wrapMode: Text.Wrap
                                maximumLineCount: 2
                                elide: Text.ElideRight
                            }
                        }

                        FluentButton {
                            objectName: "openCacheHealthScopeButton"
                            text: qsTr("Open")
                            enabled: (scopeDelegate.modelData.scope || "").length > 0
                            accessibleDescription: qsTr("Open this folder in File Explorer")
                            onClicked: root.controller.openCacheHealthScope(scopeDelegate.modelData.scope)
                        }
                    }

                    Accessible.role: Accessible.ListItem
                    Accessible.name: qsTr("Saved results for %1").arg(scopeDelegate.modelData.scope || qsTr("unknown location"))
                    Accessible.description: scopeRow.children.length > 0
                                           ? (scopeDelegate.modelData.stateLabel || qsTr("Not verified"))
                                           : ""
                }
            }
        }
    }

    Dialog {
        id: restartVerificationConfirmation
        objectName: "restartCacheVerificationConfirmation"
        parent: Overlay.overlay
        modal: true
        title: qsTr("Start the check over?")
        standardButtons: Dialog.NoButton
        closePolicy: Popup.CloseOnEscape
        implicitWidth: 480
        contentItem: ColumnLayout {
            spacing: FluentTheme.space12
            Text {
                Layout.fillWidth: true
                text: qsTr("The check will start again from the beginning and revisit every saved file. Your files are not affected.")
                color: FluentTheme.textPrimary
                wrapMode: Text.Wrap
                Accessible.name: qsTr("Start over warning")
            }
        }
        footer: DialogButtonBox {
            id: restartVerificationButtons
            standardButtons: DialogButtonBox.Cancel
            alignment: Qt.AlignRight
            Button {
                objectName: "confirmRestartCacheVerificationButton"
                text: qsTr("Restart from beginning")
                DialogButtonBox.buttonRole: DialogButtonBox.AcceptRole
                onClicked: {
                    restartVerificationConfirmation.close()
                    if (root.controller)
                        root.controller.restartFullCacheVerification()
                }
            }
        }
        onOpened: {
            const cancelButton = restartVerificationButtons.standardButton(DialogButtonBox.Cancel)
            if (cancelButton)
                cancelButton.forceActiveFocus()
        }
    }
}
