pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

Dialog {
    id: root

    required property var controller
    required property bool minimizeToTray
    required property bool trayAvailable

    property double storageClockMs: Date.now()
    property bool recoveryReviewRequested: false
    property bool showTechnicalDetails: false

    signal minimizeToTrayToggled(bool enabled)
    signal requestDatabaseFolderPicker()
    signal requestReturnDatabaseToDefault()
    signal requestResetScanCache()
    signal requestOpenScanIssues(string scope)
    signal requestOpenUnresolvedTrashHistory()
    signal requestRejectDatabaseDecision()

    objectName: "settingsDialog"
    parent: Overlay.overlay
    modal: true
    padding: FluentTheme.space16
    standardButtons: Dialog.NoButton
    closePolicy: root.controller.databaseStorageOperationInProgress
                 || root.controller.storageMaintenanceInProgress
                 ? Popup.NoAutoClose : Popup.CloseOnEscape
    implicitWidth: 720
    implicitHeight: 640
    width: Math.min(implicitWidth,
                    parent ? Math.max(0, parent.width - 32) : implicitWidth)
    height: Math.min(implicitHeight,
                     parent ? Math.max(0, parent.height - 32) : implicitHeight)
    x: parent ? Math.max(0, Math.round((parent.width - width) / 2)) : 0
    y: parent ? Math.max(0, Math.round((parent.height - height) / 2)) : 0
    title: qsTr("Settings")

    onOpened: {
        recoveryReviewRequested = false
        root.controller.setDatabaseStorageMetricsVisible(true)
    }
    // A Dialog can become visible through the popup stack before its
    // opened signal is delivered while the window is being restored.
    // Keep the storage probe lease tied to actual visibility as well.
    onVisibleChanged: {
        if (visible) {
            root.controller.setDatabaseStorageMetricsVisible(true)
            root.storageClockMs = Date.now()
            root.controller.refreshStorageSummary()
        }
    }
    onClosed: {
        root.requestRejectDatabaseDecision()
        root.controller.setDatabaseStorageMetricsVisible(false)
    }

    Timer {
        interval: 1000
        repeat: true
        running: root.visible
        onTriggered: root.storageClockMs = Date.now()
    }

    background: Rectangle {
        color: FluentTheme.surface
        radius: FluentTheme.surfaceRadius
        border.width: 1
        border.color: FluentTheme.stroke
    }

    footer: Rectangle {
        objectName: "settingsFooter"
        implicitHeight: 68
        color: FluentTheme.surfaceSecondary
        radius: FluentTheme.surfaceRadius

        RowLayout {
            anchors.right: parent.right
            anchors.verticalCenter: parent.verticalCenter
            anchors.rightMargin: FluentTheme.space16

            FluentButton {
                objectName: "closeSettingsButton"
                text: qsTr("Close")
                kind: "primary"
                enabled: !root.controller.databaseStorageOperationInProgress
                         && !root.controller.storageMaintenanceInProgress
                accessibleDescription: enabled
                                       ? qsTr("Close Settings")
                                       : qsTr("Please wait until saved scan data is updated")
                onClicked: root.close()
            }
        }
    }

    contentItem: Flickable {
        id: settingsFlickable
        objectName: "settingsFlickable"
        clip: true
        contentWidth: width
        // Keep a small breathing room between the last action row and the
        // dialog footer.  The explicit child height also makes the
        // Flickable's bounds agree with the layout after wrapped text or
        // asynchronous storage information changes.
        contentHeight: settingsContent.implicitHeight + settingsBottomPadding
        property real settingsBottomPadding: FluentTheme.space16
        property real retainedContentY: 0
        property real previousContentHeight: 0
        property bool viewportInitialized: false
        property bool followBottom: false
        property bool viewportInteractionActive: false
        property bool restoringViewport: false
        property int layoutRevision: 0

        function maximumContentY() {
            return Math.max(0, contentHeight - height)
        }

        function isNearBottom(position, availableHeight) {
            return Math.max(0, availableHeight - height - position) <= 2
        }

        function rememberViewport() {
            if (restoringViewport)
                return
            const maximum = maximumContentY()
            retainedContentY = Math.max(0, Math.min(contentY, maximum))
            if (viewportInteractionActive)
                followBottom = isNearBottom(retainedContentY, contentHeight)
        }

        function settleViewport(revision) {
            if (revision !== layoutRevision || viewportInteractionActive)
                return
            const maximum = maximumContentY()
            const target = followBottom
                    ? maximum
                    : Math.max(0, Math.min(retainedContentY, maximum))
            if (Math.abs(contentY - target) > 0.5) {
                restoringViewport = true
                contentY = target
                restoringViewport = false
            }
            retainedContentY = target
        }

        function scheduleViewportSettlement() {
            if (!viewportInitialized) {
                previousContentHeight = contentHeight
                return
            }
            const previousMaximum = Math.max(0, previousContentHeight - height)
            if (previousMaximum - retainedContentY <= 2
                    || previousMaximum - contentY <= 2)
                followBottom = true
            previousContentHeight = contentHeight
            ++layoutRevision
            const revision = layoutRevision
            Qt.callLater(function() { settleViewport(revision) })
        }

        function finishViewportInteraction() {
            if (moving || flicking || settingsVerticalScrollBar.pressed)
                return
            viewportInteractionActive = false
            rememberViewport()
            scheduleViewportSettlement()
        }

        Component.onCompleted: {
            previousContentHeight = contentHeight
            retainedContentY = contentY
            followBottom = false
            viewportInitialized = true
        }
        onContentHeightChanged: scheduleViewportSettlement()
        onHeightChanged: scheduleViewportSettlement()
        onContentYChanged: rememberViewport()
        onMovementStarted: {
            viewportInteractionActive = true
            rememberViewport()
        }
        onMovementEnded: finishViewportInteraction()
        onFlickStarted: viewportInteractionActive = true
        onFlickEnded: finishViewportInteraction()
        boundsBehavior: Flickable.StopAtBounds
        Accessible.role: Accessible.Dialog
        Accessible.name: root.title
        Accessible.description: qsTr("App preferences and saved scan data")
        ScrollBar.vertical: FluentScrollBar {
            id: settingsVerticalScrollBar
            objectName: "settingsVerticalScrollBar"
            policy: ScrollBar.AsNeeded
            onPressedChanged: {
                if (pressed) {
                    settingsFlickable.viewportInteractionActive = true
                    settingsFlickable.rememberViewport()
                } else {
                    settingsFlickable.finishViewportInteraction()
                }
            }
        }

        ColumnLayout {
            id: settingsContent
            objectName: "settingsContent"
            width: settingsFlickable.width
            height: implicitHeight
            spacing: FluentTheme.space16

            SectionHeader {
                Layout.fillWidth: true
                title: qsTr("General")
                subtitle: qsTr("How the app behaves")
            }

            CheckBox {
                objectName: "minimizeToTrayCheckBox"
                Layout.fillWidth: true
                text: qsTr("Close window to tray")
                checked: root.minimizeToTray
                enabled: root.trayAvailable || checked
                Accessible.description: root.trayAvailable
                                        ? qsTr("Closing the window keeps the app running in the system tray")
                                        : qsTr("The system tray is unavailable")
                onToggled: root.minimizeToTrayToggled(checked)
                ToolTip.visible: hovered && !root.trayAvailable
                ToolTip.text: qsTr("System tray is not available.")
            }

            CheckBox {
                objectName: "recycleCompletionSoundCheckBox"
                Layout.fillWidth: true
                text: qsTr("Play a sound when moving to Recycle Bin finishes")
                checked: root.controller.recycleCompletionSoundEnabled
                Accessible.description: qsTr("Plays a short chime when files have been moved to the Recycle Bin")
                onToggled: root.controller.recycleCompletionSoundEnabled = checked
            }

            CheckBox {
                id: hashDuringDiscoveryCheckBox
                objectName: "hashDuringDiscoveryCheckBox"
                Layout.fillWidth: true
                text: qsTr("Check files while still finding them")
                checked: Boolean(root.controllerValue("hashDuringDiscoveryEnabled", false))
                // The running scan keeps the order it started with.
                enabled: !root.controller.scanning && root.controller.scanPhase === 0
                Accessible.description: qsTr("Start checking files before the whole scan has found every file, so duplicates show up sooner. Cleanup mode always finds every file first.")
                onToggled: root.controller.hashDuringDiscoveryEnabled = checked
                ToolTip.visible: hovered
                ToolTip.delay: 600
                ToolTip.text: enabled
                              ? qsTr("Duplicates show up sooner on very large drives. Off by default: the scan finds every file first, then checks them. Cleanup mode always finds every file first.")
                              : qsTr("Can be changed when no scan is running.")
            }

            Rectangle {
                Layout.fillWidth: true
                Layout.preferredHeight: 1
                color: FluentTheme.stroke
            }

            SectionHeader {
                objectName: "profileConfigurationSectionHeader"
                Layout.fillWidth: true
                title: qsTr("Your settings")
                subtitle: qsTr("Your folders and preferences")
            }

            Rectangle {
                objectName: "profileConfigurationCard"
                Layout.fillWidth: true
                implicitHeight: profileConfigurationLayout.implicitHeight
                                + FluentTheme.space16 * 2
                color: FluentTheme.surfaceSecondary
                radius: FluentTheme.controlRadius
                border.width: 1
                border.color: FluentTheme.stroke

                ColumnLayout {
                    id: profileConfigurationLayout
                    anchors.fill: parent
                    anchors.margins: FluentTheme.space16
                    spacing: FluentTheme.space8

                    Text {
                        objectName: "profileConfigurationDescriptionText"
                        Layout.fillWidth: true
                        text: qsTr("Your folders, skipped folders and preferences are kept even if you clear or move saved scan data.")
                        color: FluentTheme.textSecondary
                        wrapMode: Text.Wrap
                        Accessible.name: qsTr("About your settings")
                        Accessible.description: text
                    }

                    RowLayout {
                        Layout.fillWidth: true
                        visible: root.showTechnicalDetails
                        spacing: FluentTheme.space12

                        Text {
                            Layout.preferredWidth: 128
                            Layout.minimumWidth: 0
                            text: qsTr("Settings file")
                            color: FluentTheme.textSecondary
                            wrapMode: Text.Wrap
                        }
                        Text {
                            objectName: "settingsProfileStatePathText"
                            Layout.fillWidth: true
                            Layout.minimumWidth: 0
                            text: root.profileStateValue(
                                      "profileStatePath", qsTr("Unavailable"))
                            color: FluentTheme.textPrimary
                            wrapMode: Text.WrapAnywhere
                            Accessible.name: qsTr("Settings file")
                            Accessible.description: text
                        }
                    }

                    RowLayout {
                        Layout.fillWidth: true
                        visible: root.showTechnicalDetails
                        spacing: FluentTheme.space12

                        Text {
                            Layout.preferredWidth: 128
                            Layout.minimumWidth: 0
                            text: qsTr("Settings folder")
                            color: FluentTheme.textSecondary
                            wrapMode: Text.Wrap
                        }
                        Text {
                            objectName: "settingsProfileStateDirectoryText"
                            Layout.fillWidth: true
                            Layout.minimumWidth: 0
                            text: root.profileStateValue(
                                      "profileStateDirectory", qsTr("Unavailable"))
                            color: FluentTheme.textPrimary
                            wrapMode: Text.WrapAnywhere
                            Accessible.name: qsTr("Settings folder")
                            Accessible.description: text
                        }
                    }

                    RowLayout {
                        Layout.fillWidth: true
                        visible: root.showTechnicalDetails
                        spacing: FluentTheme.space12

                        Text {
                            Layout.preferredWidth: 128
                            Layout.minimumWidth: 0
                            text: qsTr("Settings size")
                            color: FluentTheme.textSecondary
                            wrapMode: Text.Wrap
                        }
                        Text {
                            objectName: "settingsProfileStateFootprintText"
                            Layout.fillWidth: true
                            Layout.minimumWidth: 0
                            text: root.controller.formatBytesForUi(
                                      root.controllerValue(
                                          "profileStateFootprintBytes", 0))
                            color: FluentTheme.textPrimary
                            wrapMode: Text.Wrap
                            Accessible.name: qsTr("Settings size")
                            Accessible.description: text
                        }
                    }

                    RowLayout {
                        Layout.fillWidth: true
                        spacing: FluentTheme.space12

                        Text {
                            Layout.preferredWidth: 128
                            Layout.minimumWidth: 0
                            text: qsTr("Settings status")
                            color: FluentTheme.textSecondary
                            wrapMode: Text.Wrap
                        }
                        Text {
                            objectName: "settingsProfileStateStatusText"
                            Layout.fillWidth: true
                            Layout.minimumWidth: 0
                            text: root.profileStateStatus()
                            color: root.profileStateIsReady()
                                   ? FluentTheme.success : FluentTheme.warning
                            wrapMode: Text.Wrap
                            Accessible.name: qsTr("Settings status")
                            Accessible.description: text
                        }
                    }
                }
            }

            Rectangle {
                id: scanCacheLocationReviewBanner
                objectName: "scanCacheLocationReviewBanner"
                Layout.fillWidth: true
                implicitHeight: visible ? scanCacheLocationReviewLayout.implicitHeight
                                         + FluentTheme.space16 * 2 : 0
                visible: root.controller.scanCacheResetReviewRequired === true
                color: FluentTheme.withAlpha(FluentTheme.warning, 0.14)
                radius: FluentTheme.controlRadius
                border.width: 1
                border.color: FluentTheme.withAlpha(FluentTheme.warning, 0.65)

                ColumnLayout {
                    id: scanCacheLocationReviewLayout
                    anchors.fill: parent
                    anchors.margins: FluentTheme.space16
                    spacing: FluentTheme.space8

                    Text {
                        Layout.fillWidth: true
                        text: qsTr("Check where saved scan data is kept before scanning.")
                        color: FluentTheme.textPrimary
                        font.family: FluentTheme.strongFontFamily
                        wrapMode: Text.Wrap
                        Accessible.name: qsTr("Check saved scan data folder")
                        Accessible.description: text
                    }

                    Text {
                        Layout.fillWidth: true
                        text: qsTr("Saved scan data was cleared. Make sure the folder below is right. Your settings and files are not affected.")
                        color: FluentTheme.textSecondary
                        wrapMode: Text.Wrap
                        Accessible.name: qsTr("Saved scan data folder check")
                        Accessible.description: text
                    }

                    FluentButton {
                        id: reviewScanCacheLocationButton
                        objectName: "reviewScanCacheLocationButton"
                        Layout.alignment: Qt.AlignLeft
                        text: qsTr("The folder is right")
                        kind: "primary"
                        accessibleDescription: qsTr("Confirm the folder and allow scanning")
                        onClicked: root.controller.acknowledgeScanCacheResetReview()
                    }
                }
            }

            SectionHeader {
                id: scanCacheStorageSectionHeader
                objectName: "scanCacheStorageSectionHeader"
                Layout.fillWidth: true
                title: qsTr("Saved scan data")
                subtitle: qsTr("Where scan results are kept")
            }

            Rectangle {
                objectName: "databaseUnavailableCard"
                Layout.fillWidth: true
                implicitHeight: unavailableLayout.implicitHeight + FluentTheme.space16 * 2
                visible: !root.controller.databaseLocationAvailable
                color: FluentTheme.withAlpha(FluentTheme.warning, 0.12)
                radius: FluentTheme.controlRadius
                border.width: 1
                border.color: FluentTheme.withAlpha(FluentTheme.warning, 0.55)

                ColumnLayout {
                    id: unavailableLayout
                    anchors.fill: parent
                    anchors.margins: FluentTheme.space16
                    spacing: FluentTheme.space8

                    Text {
                        Layout.fillWidth: true
                        text: qsTr("The folder for saved scan data can't be reached.")
                        color: FluentTheme.textPrimary
                        font.family: FluentTheme.strongFontFamily
                        wrapMode: Text.Wrap
                    }
                    Text {
                        Layout.fillWidth: true
                        text: root.controller.databaseStorageError.length > 0
                              ? root.controller.databaseStorageError
                              : qsTr("Reconnect the drive and try again, or choose another folder.")
                        color: FluentTheme.textSecondary
                        wrapMode: Text.Wrap
                    }
                    RowLayout {
                        Layout.fillWidth: true
                        spacing: FluentTheme.space8
                        FluentButton {
                            objectName: "retryDatabaseLocationButton"
                            text: qsTr("Try again")
                            enabled: !root.controller.databaseStorageOperationInProgress
                            accessibleDescription: qsTr("Try the saved scan data folder again")
                            onClicked: root.controller.retryDatabaseLocation()
                        }
                        FluentButton {
                            objectName: "returnDatabaseToDefaultButton"
                            text: qsTr("Return to default")
                            enabled: root.controller.canChangeDatabaseLocation
                                     && !root.controller.databaseStorageOperationInProgress
                accessibleDescription: qsTr("Use the standard folder for saved scan data")
                            onClicked: root.requestReturnDatabaseToDefault()
                        }
                        FluentButton {
                            objectName: "chooseAnotherDatabaseLocationButton"
                            text: qsTr("Choose another folder")
                            enabled: root.controller.canChangeDatabaseLocation
                                     && !root.controller.databaseStorageOperationInProgress
                accessibleDescription: qsTr("Pick another folder for saved scan data")
                            onClicked: root.requestDatabaseFolderPicker()
                        }
                    }
                }
            }

            GridLayout {
                objectName: "settingsCacheSummaryGrid"
                Layout.fillWidth: true
                Layout.minimumWidth: 0
                columns: width >= 520 ? 2 : 1
                columnSpacing: FluentTheme.space16
                rowSpacing: FluentTheme.space8

                Text {
                    visible: root.showTechnicalDetails
                            text: qsTr("Data file")
                    color: FluentTheme.textSecondary
                }
                Text {
                    objectName: "settingsDatabasePathText"
                    visible: root.showTechnicalDetails
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    text: root.controller.databasePath.length > 0
                          ? root.controller.databasePath : qsTr("Unavailable")
                    color: FluentTheme.textPrimary
                    wrapMode: Text.WrapAnywhere
                    Accessible.name: qsTr("Data file")
                    Accessible.description: text
                }

                Text {
                            text: qsTr("Folder")
                    color: FluentTheme.textSecondary
                }
                Text {
                    objectName: "settingsDatabaseDirectoryText"
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    text: root.controller.databaseDirectory.length > 0
                          ? root.controller.databaseDirectory : qsTr("Unavailable")
                    color: FluentTheme.textPrimary
                    wrapMode: Text.WrapAnywhere
                    Accessible.name: qsTr("Folder")
                    Accessible.description: text
                }

                Text {
                    text: qsTr("Size")
                    color: FluentTheme.textSecondary
                }
                Text {
                    objectName: "settingsDatabaseFootprintText"
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    text: root.controller.storageSummaryComplete
                          ? root.controller.formatBytesForUi(root.controller.storageMainBytes
                              + root.controller.storageWalBytes + root.controller.storageShmBytes
                              + root.controller.storageJournalBytes)
                          : qsTr("Unavailable")
                    color: FluentTheme.textPrimary
                    wrapMode: Text.Wrap
                    Accessible.description: qsTr("Space used by saved scan data")
                }

                Text {
                    visible: root.showTechnicalDetails
                    text: qsTr("Reusable space")
                    color: FluentTheme.textSecondary
                }
                Text {
                    id: reusableSpaceValue
                    objectName: "settingsReusableSpaceText"
                    visible: root.showTechnicalDetails
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    text: root.controller.storageSummaryComplete
                          ? root.controller.formatBytesForUi(root.controller.storageReclaimableBytes)
                          : qsTr("Unavailable")
                    color: FluentTheme.textPrimary
                    wrapMode: Text.Wrap
                    Accessible.description: text + ". " + qsTr("Space inside saved scan data that can be reused. It is already counted in the size.")
                    HoverHandler { id: reusableSpaceHover }
                    ToolTip {
                        objectName: "settingsReusableSpaceToolTip"
                        visible: reusableSpaceHover.hovered
                        text: reusableSpaceValue.Accessible.description
                        width: Math.min(360, root.availableWidth)
                        x: 0
                    }
                }

                Text {
                    visible: root.showTechnicalDetails
                    text: qsTr("Last measured")
                    color: FluentTheme.textSecondary
                }
                Text {
                    objectName: "settingsStorageMeasurementText"
                    visible: root.showTechnicalDetails
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    readonly property bool outdated: root.controller.storageMeasuredAtMs > 0
                        && root.storageClockMs - root.controller.storageMeasuredAtMs > 30000
                    text: root.controller.storageDiagnosticsLoading
                          ? qsTr("Measuring…")
                          : !root.controller.storageSummaryComplete || root.controller.storageMeasuredAtMs <= 0
                            ? (root.controller.storageDiagnosticsUnavailableReason.length > 0
                               ? root.controller.storageDiagnosticsUnavailableReason : qsTr("Unavailable — refresh to measure"))
                            : qsTr("%1%2")
                                .arg(new Date(root.controller.storageMeasuredAtMs).toLocaleString(Qt.locale(), Locale.ShortFormat))
                                .arg(outdated ? qsTr(" · Outdated — refresh to update") : "")
                    color: outdated || !root.controller.storageSummaryComplete
                           ? FluentTheme.warning : FluentTheme.textSecondary
                    wrapMode: Text.Wrap
                    Accessible.name: qsTr("Last measured")
                    Accessible.description: text
                }

                Text {
                    visible: storageAdvancedDetails.checked
                            text: qsTr("Write-ahead log")
                    color: FluentTheme.textSecondary
                }
                Text {
                    objectName: "settingsDatabaseWalText"
                    visible: storageAdvancedDetails.checked
                    Layout.fillWidth: true
                    text: root.controller.formatBytesForUi(root.controller.databaseWalBytes)
                    color: root.controller.databaseWalBytes > 512 * 1024 * 1024
                           ? FluentTheme.warning : FluentTheme.textPrimary
                    Accessible.description: root.controller.databaseWalBytes > 512 * 1024 * 1024
                                            ? qsTr("The write-ahead log exceeds the 512 MiB maintenance target")
                                            : qsTr("Write-ahead log size")
                }

                Text {
                    visible: storageAdvancedDetails.checked && root.controller.databaseWalCheckpointStatus.length > 0
                            text: qsTr("Checkpoint")
                    color: FluentTheme.textSecondary
                }
                Text {
                    objectName: "settingsDatabaseWalCheckpointText"
                    visible: storageAdvancedDetails.checked && root.controller.databaseWalCheckpointStatus.length > 0
                    Layout.fillWidth: true
                    text: root.controller.databaseWalCheckpointStatus
                    color: text.indexOf("failed") >= 0 || text.indexOf("incomplete") >= 0
                           ? FluentTheme.warning : FluentTheme.textPrimary
                    wrapMode: Text.Wrap
                    Accessible.name: qsTr("Checkpoint status")
                    Accessible.description: text
                }

                Text {
                    visible: root.showTechnicalDetails
                            text: qsTr("File system")
                    color: FluentTheme.textSecondary
                }
                Text {
                    objectName: "settingsDatabaseFilesystemText"
                    visible: root.showTechnicalDetails
                    Layout.fillWidth: true
                    text: root.controller.databaseFilesystem.length > 0
                          ? root.controller.databaseFilesystem : qsTr("Unknown")
                    color: FluentTheme.textPrimary
                }

                Text {
                    text: qsTr("Free space on drive")
                    color: FluentTheme.textSecondary
                }
                Text {
                    id: freeSpaceValue
                    objectName: "settingsDatabaseFreeSpaceText"
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    readonly property bool freeSpaceValid:
                        root.controller.databaseFreeBytesValid === undefined
                        || root.controller.databaseFreeBytesValid
                    text: freeSpaceValid
                          ? root.controller.formatBytesForUi(
                                root.controller.databaseFreeBytes)
                          : qsTr("Unavailable")
                    color: freeSpaceValid ? FluentTheme.textPrimary : FluentTheme.warning
                    wrapMode: Text.Wrap
                    Accessible.name: qsTr("Free space on drive")
                    Accessible.description: text + ". " + qsTr("Free space on this drive. The app needs at least 5 GiB free to work safely.")
                    HoverHandler { id: freeSpaceHover }
                    ToolTip {
                        objectName: "settingsFreeSpaceToolTip"
                        visible: freeSpaceHover.hovered
                        text: freeSpaceValue.Accessible.description
                        width: Math.min(360, root.availableWidth)
                        x: 0
                    }
                }

                Text {
                    visible: root.showTechnicalDetails
                             && root.controller.inactiveDatabaseBackupPath.length > 0
                    text: qsTr("Old copy")
                    color: FluentTheme.textSecondary
                }
                Text {
                    objectName: "settingsInactiveDatabaseBackupText"
                    visible: root.showTechnicalDetails
                             && root.controller.inactiveDatabaseBackupPath.length > 0
                    Layout.fillWidth: true
                    text: root.controller.inactiveDatabaseBackupPath
                    color: FluentTheme.textPrimary
                    wrapMode: Text.WrapAnywhere
                    Accessible.name: qsTr("Old copy")
                    Accessible.description: text
                }

                Text {
                    text: qsTr("Status")
                    color: FluentTheme.textSecondary
                }
                Text {
                    objectName: "settingsDatabaseStatusText"
                    Layout.fillWidth: true
                    text: root.controller.databaseStorageOperationInProgress
                          ? root.controller.databaseStorageStage
                          : root.controller.databaseStorageError.length > 0
                            ? root.controller.databaseStorageError
                            : root.controller.databasePath.length > 0
                              ? qsTr("Available") : qsTr("Unavailable")
                    color: root.controller.databaseStorageError.length > 0
                           ? FluentTheme.danger : FluentTheme.textPrimary
                    wrapMode: Text.Wrap
                    Accessible.name: qsTr("Saved scan data status")
                    Accessible.description: text
                }
            }

            FluentButton {
                objectName: "settingsTechnicalDetailsToggle"
                Layout.alignment: Qt.AlignLeft
                kind: "subtle"
                text: root.showTechnicalDetails
                      ? qsTr("Hide technical details")
                      : qsTr("Show technical details")
                accessibleDescription: qsTr("File paths and storage details for support")
                onClicked: root.showTechnicalDetails
                           = !root.showTechnicalDetails
            }

            Rectangle {
                objectName: "databaseStorageNoticeCard"
                Layout.fillWidth: true
                implicitHeight: databaseStorageNoticeLayout.implicitHeight + FluentTheme.space16 * 2
                visible: root.controller.databaseStorageNotice.length > 0
                color: FluentTheme.withAlpha(FluentTheme.info, 0.10)
                radius: FluentTheme.controlRadius
                border.width: 1
                border.color: FluentTheme.withAlpha(FluentTheme.info, 0.45)

                RowLayout {
                    id: databaseStorageNoticeLayout
                    anchors.fill: parent
                    anchors.margins: FluentTheme.space16
                    spacing: FluentTheme.space8

                    Text {
                        objectName: "databaseStorageNoticeText"
                        Layout.fillWidth: true
                        Layout.minimumWidth: 0
                        text: root.controller.databaseStorageNotice
                        color: FluentTheme.textPrimary
                        wrapMode: Text.WrapAtWordBoundaryOrAnywhere
                        Accessible.name: qsTr("Saved scan data notice")
                        Accessible.description: text
                    }
                    FluentButton {
                        objectName: "dismissDatabaseStorageNoticeButton"
                        text: qsTr("Dismiss")
                        accessibleDescription: qsTr("Hide this notice. The old copy is kept.")
                        onClicked: root.controller.dismissDatabaseStorageNotice()
                    }
                }
            }

            GridLayout {
                objectName: "scanCacheActionsRow"
                Layout.fillWidth: true
                columns: width >= 650 ? 4 : width >= 460 ? 2 : 1
                columnSpacing: FluentTheme.space8
                rowSpacing: FluentTheme.space8

                FluentButton {
                    objectName: "copyDatabasePathButton"
                    Layout.fillWidth: true
                    text: qsTr("Copy path")
                    enabled: root.controller.databasePath.length > 0
                    accessibleDescription: qsTr("Copy the saved scan data path")
                    onClicked: root.controller.copyDatabasePath()
                }

                FluentButton {
                    objectName: "openDatabaseDirectoryButton"
                    Layout.fillWidth: true
                    text: qsTr("Open folder")
                    enabled: root.controller.databaseDirectory.length > 0
                    accessibleDescription: qsTr("Open the saved scan data folder")
                    onClicked: root.controller.openDatabaseDirectory()
                }

                FluentButton {
                    objectName: "restoreDefaultDatabaseLocationButton"
                    Layout.fillWidth: true
                    text: qsTr("Use standard folder…")
                    enabled: root.controller.canChangeDatabaseLocation
                             && !root.controller.databaseStorageOperationInProgress
                             && !root.controller.databaseLocationIsDefault
                    accessibleDescription: root.controller.databaseLocationIsDefault
                                           ? qsTr("Saved scan data already uses the standard folder")
                                           : !root.controller.canChangeDatabaseLocation
                                             ? root.controller.databaseLocationBlockReason
                                             : qsTr("Move saved scan data back to the standard folder")
                    onClicked: root.requestReturnDatabaseToDefault()
                    ToolTip.visible: hovered
                    ToolTip.text: accessibleDescription
                }

                FluentButton {
                    objectName: "changeDatabaseLocationButton"
                    Layout.fillWidth: true
                    text: qsTr("Change folder…")
                    kind: "primary"
                    enabled: root.controller.canChangeDatabaseLocation
                             && !root.controller.databaseStorageOperationInProgress
                    accessibleDescription: enabled
                                           ? qsTr("Choose another folder for saved scan data")
                                           : root.controller.databaseLocationBlockReason
                    onClicked: root.requestDatabaseFolderPicker()
                    ToolTip.visible: hovered && !enabled
                    ToolTip.text: root.controller.databaseLocationBlockReason
                }
            }

            Rectangle {
                id: storageMaintenanceCard
                objectName: "storageMaintenanceCard"
                readonly property var retention: root.controller.storageRetention
                readonly property bool pageMetricsAvailable:
                    root.controller.storageDiagnosticsAvailable
                    || (root.controller.storagePageSize > 0
                        && root.controller.storagePageCount > 0)
                Layout.fillWidth: true
                Layout.minimumWidth: 0
                Layout.maximumWidth: settingsFlickable.width
                implicitHeight: storageMaintenanceColumn.implicitHeight
                                + FluentTheme.space16 * 2
                color: FluentTheme.surfaceSecondary
                radius: FluentTheme.controlRadius
                border.color: FluentTheme.stroke
                border.width: 1

                ColumnLayout {
                    id: storageMaintenanceColumn
                    anchors.fill: parent
                    anchors.margins: FluentTheme.space16
                    spacing: FluentTheme.space8

                    Text {
                        Layout.fillWidth: true
                        Layout.minimumWidth: 0
                        text: qsTr("Storage")
                        color: FluentTheme.textPrimary
                        font.family: FluentTheme.strongFontFamily
                        font.pixelSize: 14
                        wrapMode: Text.Wrap
                    }

                    Text {
                        Layout.fillWidth: true
                        Layout.minimumWidth: 0
                        text: qsTr("Free up space by removing old scan data. Your files and current results are kept.")
                        color: FluentTheme.textSecondary
                        wrapMode: Text.Wrap
                        Accessible.name: qsTr("About freeing up space")
                        Accessible.description: text
                    }

                    FluentButton {
                        objectName: "refreshStorageSummaryButton"
                        Layout.fillWidth: true
                        Layout.minimumWidth: 0
                        text: qsTr("Refresh sizes")
                        enabled: root.controller.canRefreshStorageDiagnostics
                        accessibleDescription: qsTr("Measure saved scan data again")
                        onClicked: root.controller.refreshStorageSummary()
                    }

                    Text {
                        objectName: "storageCleanupSummaryText"
                        Layout.fillWidth: true
                        Layout.minimumWidth: 0
                        text: qsTr("Cleanup · %1").arg(root.controller.storageCleanupSummary)
                        color: FluentTheme.textPrimary
                        font.family: FluentTheme.strongFontFamily
                        wrapMode: Text.Wrap
                        Accessible.name: text
                    }
                    Text {
                        objectName: "storageCleanupDetailText"
                        Layout.fillWidth: true
                        Layout.minimumWidth: 0
                        text: root.controller.storageCleanupDetail
                        color: FluentTheme.textSecondary
                        wrapMode: Text.Wrap
                        Accessible.description: text
                    }
                    FluentButton {
                        objectName: "inspectStorageRetentionButton"
                        Layout.fillWidth: true
                        Layout.minimumWidth: 0
                        text: storageMaintenanceCard.retention.requested
                              ? qsTr("Refresh kept scan data") : qsTr("Why is scan data kept?")
                        enabled: root.controller.canRefreshStorageDiagnostics
                        accessibleDescription: qsTr("See why some scan data is kept. Nothing is removed.")
                        onClicked: root.controller.inspectStorageRetention(0)
                    }
                    ColumnLayout {
                        objectName: "storageRetentionPanel"
                        Layout.fillWidth: true
                        Layout.minimumWidth: 0
                        visible: storageMaintenanceCard.retention.requested
                        spacing: FluentTheme.space8
                        Text {
                            objectName: "storageRetentionStateText"
                            Layout.fillWidth: true
                            Layout.minimumWidth: 0
                            text: storageMaintenanceCard.retention.loading ? qsTr("Checking…")
                                  : !storageMaintenanceCard.retention.available
                                    ? (storageMaintenanceCard.retention.error || qsTr("Unavailable. Try again when the app is idle."))
                                    : storageMaintenanceCard.retention.rows.length === 0
                                      ? qsTr("No kept scan data here.")
                                      : qsTr("Kept scan data · checked %1")
                                        .arg(new Date(storageMaintenanceCard.retention.measuredAtMs).toLocaleString(Qt.locale(), Locale.ShortFormat))
                            color: FluentTheme.textSecondary
                            wrapMode: Text.Wrap
                            Accessible.name: text
                        }
                        Repeater {
                            model: storageMaintenanceCard.retention.rows
                            delegate: ColumnLayout {
                                id: retainedScanRow
                                required property var modelData
                                objectName: "storageRetainedSessionRow"
                                Layout.fillWidth: true
                                Layout.minimumWidth: 0
                                spacing: FluentTheme.space4
                                Text {
                                    objectName: "storageRetainedSessionReason"
                                    Layout.fillWidth: true
                                    Layout.minimumWidth: 0
                                    text: retainedScanRow.modelData.createdMs > 0
                                          ? qsTr("%1 · %2")
                                            .arg(new Date(retainedScanRow.modelData.createdMs).toLocaleString(Qt.locale(), Locale.ShortFormat))
                                            .arg(retainedScanRow.modelData.reason)
                                          : retainedScanRow.modelData.reason
                                    textFormat: Text.PlainText
                                    color: FluentTheme.textPrimary
                                    wrapMode: Text.Wrap
                                    Accessible.name: text
                                }
                                Text {
                                    objectName: "storageRetainedSessionScopes"
                                    Layout.fillWidth: true
                                    Layout.minimumWidth: 0
                                    text: (retainedScanRow.modelData.scopes || qsTr("Folder not recorded"))
                                          + (retainedScanRow.modelData.moreScopes ? qsTr("\nMore folders") : "")
                                    textFormat: Text.PlainText
                                    color: FluentTheme.textSecondary
                                    wrapMode: Text.WrapAnywhere
                                    Accessible.description: text
                                }
                                GridLayout {
                                    Layout.fillWidth: true
                                    Layout.minimumWidth: 0
                                    columns: width >= 520 ? 2 : 1
                                    visible: retainedScanRow.modelData.hasIssues || retainedScanRow.modelData.canResume
                                    FluentButton {
                                        objectName: "retainedWorkScanIssuesButton"
                                        Layout.fillWidth: true
                                        Layout.minimumWidth: 0
                                        visible: retainedScanRow.modelData.hasIssues
                                        text: qsTr("See problems")
                                        accessibleDescription: qsTr("See problems found in this folder")
                                        onClicked: {
                                            root.close()
                                            root.requestOpenScanIssues(retainedScanRow.modelData.issueScope || "")
                                        }
                                    }
                                    FluentButton {
                                        objectName: "retainedWorkResumeButton"
                                        Layout.fillWidth: true
                                        Layout.minimumWidth: 0
                                        visible: retainedScanRow.modelData.canResume
                                        text: qsTr("Resume scan")
                                        accessibleDescription: qsTr("Continue the saved scan")
                                        onClicked: {
                                            root.close()
                                            root.controller.startScan()
                                        }
                                    }
                                }
                            }
                        }
                        FluentButton {
                            objectName: "storageRetentionOlderButton"
                            Layout.fillWidth: true
                            Layout.minimumWidth: 0
                            visible: storageMaintenanceCard.retention.moreAvailable
                            enabled: root.controller.canRefreshStorageDiagnostics
                            text: qsTr("Show older")
                            accessibleDescription: qsTr("Show older kept scan data")
                            onClicked: root.controller.inspectStorageRetention(storageMaintenanceCard.retention.nextBeforeSessionId)
                        }
                    }

                    CheckBox {
                        id: storageAdvancedDetails
                        objectName: "storageAdvancedDetailsCheckBox"
                        text: qsTr("Technical details")
                        Accessible.description: qsTr("Show storage details for support. Nothing runs until you ask.")
                    }

                    ColumnLayout {
                        objectName: "storageAdvancedDetailsPanel"
                        Layout.fillWidth: true
                        Layout.minimumWidth: 0
                        visible: storageAdvancedDetails.checked

                        Text {
                            objectName: "storageDetailsCompletenessText"
                            Layout.fillWidth: true
                            Layout.minimumWidth: 0
                            text: !root.controller.storageDetailsRequested
                                  ? qsTr("Detailed analysis has not been run.")
                                  : root.controller.storageDiagnosticsError.length > 0
                                    ? root.controller.storageDiagnosticsError
                                    : root.controller.storageDetailsComplete
                                      ? qsTr("Detailed analysis complete. Figures are from the cache measurement above.")
                                      : qsTr("Detailed analysis is incomplete; some statistics are unavailable.")
                            color: FluentTheme.textSecondary
                            wrapMode: Text.Wrap
                            Accessible.description: text
                        }

                        GridLayout {
                            Layout.fillWidth: true
                            Layout.minimumWidth: 0
                            columns: width >= 520 ? 2 : 1
                            columnSpacing: FluentTheme.space16
                            rowSpacing: FluentTheme.space8

                            Text { text: qsTr("Main database"); color: FluentTheme.textSecondary }
                            Text {
                                objectName: "storageMainBytesText"
                                Layout.fillWidth: true
                                Layout.minimumWidth: 0
                                text: storageMaintenanceCard.pageMetricsAvailable
                                      ? root.controller.formatBytesForUi(root.controller.storageMainBytes)
                                      : qsTr("Unavailable")
                                color: FluentTheme.textPrimary
                                wrapMode: Text.Wrap
                                Accessible.name: qsTr("Main database size")
                                Accessible.description: text
                            }

                            Text { text: qsTr("WAL / SHM / journal"); color: FluentTheme.textSecondary }
                            Text {
                                objectName: "storageSidecarsText"
                                Layout.fillWidth: true
                                Layout.minimumWidth: 0
                                text: qsTr("%1 / %2 / %3")
                                      .arg(storageMaintenanceCard.pageMetricsAvailable
                                           ? root.controller.formatBytesForUi(root.controller.storageWalBytes)
                                           : qsTr("Unavailable"))
                                      .arg(root.controller.storageDiagnosticsAvailable
                                           ? root.controller.formatBytesForUi(root.controller.storageShmBytes)
                                           : qsTr("Unavailable"))
                                      .arg(root.controller.storageDiagnosticsAvailable
                                           ? root.controller.formatBytesForUi(root.controller.storageJournalBytes)
                                           : qsTr("Unavailable"))
                                color: FluentTheme.textPrimary
                                wrapMode: Text.Wrap
                                Accessible.name: qsTr("SQLite sidecar sizes")
                                Accessible.description: text
                            }

                            Text { text: qsTr("Pages / freelist"); color: FluentTheme.textSecondary }
                            Text {
                                objectName: "storagePagesText"
                                Layout.fillWidth: true
                                Layout.minimumWidth: 0
                                text: storageMaintenanceCard.pageMetricsAvailable
                                      ? qsTr("%1 pages; %2 free")
                                          .arg(root.controller.formatCountForUi(root.controller.storagePageCount))
                                          .arg(root.controller.formatCountForUi(root.controller.storageFreelistPages))
                                      : qsTr("Unavailable")
                                color: FluentTheme.textPrimary
                                wrapMode: Text.Wrap
                                Accessible.name: qsTr("SQLite page and freelist counts")
                                Accessible.description: text
                            }

                            Text { text: qsTr("Sessions / resumable"); color: FluentTheme.textSecondary }
                            Text {
                                objectName: "storageSessionsText"
                                Layout.fillWidth: true
                                Layout.minimumWidth: 0
                                text: root.controller.storageDiagnosticsAvailable
                                      && root.controller.storageDiscoverySessions >= 0
                                      && root.controller.storageResumableSessions >= 0
                                      && root.controller.storageRetiredSessions >= 0
                                      ? qsTr("%1 sessions; %2 resumable; %3 retired")
                                          .arg(root.controller.formatCountForUi(root.controller.storageDiscoverySessions))
                                          .arg(root.controller.formatCountForUi(root.controller.storageResumableSessions))
                                          .arg(root.controller.formatCountForUi(root.controller.storageRetiredSessions))
                                      : qsTr("Unavailable")
                                color: FluentTheme.textPrimary
                                wrapMode: Text.Wrap
                                Accessible.name: qsTr("Discovery session counts")
                                Accessible.description: text
                            }

                            Text { text: qsTr("Cache rows"); color: FluentTheme.textSecondary }
                            Text {
                                objectName: "storageCacheRowsText"
                                Layout.fillWidth: true
                                Layout.minimumWidth: 0
                                text: root.controller.storageDiagnosticsAvailable
                                      && root.controller.storageDiscoveryFileRows >= 0
                                      && root.controller.storageDiscoveryDirectoryRows >= 0
                                      && root.controller.storageDiscoverySpoolRows >= 0
                                      && root.controller.storageValidationStateRows >= 0
                                      && root.controller.storageCanonicalFileRows >= 0
                                      ? qsTr("files %1; directories %2; spool %3; validation %4; canonical %5")
                                          .arg(root.controller.formatCountForUi(root.controller.storageDiscoveryFileRows))
                                          .arg(root.controller.formatCountForUi(root.controller.storageDiscoveryDirectoryRows))
                                          .arg(root.controller.formatCountForUi(root.controller.storageDiscoverySpoolRows))
                                          .arg(root.controller.formatCountForUi(root.controller.storageValidationStateRows))
                                          .arg(root.controller.formatCountForUi(root.controller.storageCanonicalFileRows))
                                      : qsTr("Unavailable")
                                color: FluentTheme.textPrimary
                                wrapMode: Text.Wrap
                                Accessible.name: qsTr("Cache row counts")
                                Accessible.description: text
                            }

                            Text { text: qsTr("Largest objects"); color: FluentTheme.textSecondary }
                            Text {
                                objectName: "storageLargestObjectsText"
                                Layout.fillWidth: true
                                text: root.controller.storageDiagnosticsAvailable
                                      ? root.storageObjectSummary()
                                      : (root.controller.storageDiagnosticsUnavailableReason.length > 0
                                         ? root.controller.storageDiagnosticsUnavailableReason
                                         : qsTr("Unavailable"))
                                color: root.controller.storageObjectBreakdownError.length > 0
                                       ? FluentTheme.warning : FluentTheme.textPrimary
                                wrapMode: Text.Wrap
                                Accessible.name: qsTr("Largest SQLite objects")
                                Accessible.description: text
                            }
                        }

                        GridLayout {
                            Layout.fillWidth: true
                            Layout.minimumWidth: 0
                            columns: width >= 520 ? 2 : 1
                            columnSpacing: FluentTheme.space8
                            rowSpacing: FluentTheme.space8

                            FluentButton {
                                objectName: "refreshStorageDiagnosticsButton"
                                Layout.fillWidth: true
                                Layout.minimumWidth: 0
                                text: root.controller.storageDiagnosticsLoading
                                      ? qsTr("Analysing…") : qsTr("Run detailed analysis")
                                enabled: root.controller.canRefreshStorageDiagnostics
                                accessibleDescription: enabled
                                    ? qsTr("Measure saved scan data in detail. This can take a while.")
                                    : qsTr("Available after scanning and other tasks finish.")
                                onClicked: root.controller.refreshStorageDiagnostics()
                            }
                            FluentButton {
                                objectName: "copyStorageDiagnosticsButton"
                                Layout.fillWidth: true
                                Layout.minimumWidth: 0
                                text: qsTr("Copy diagnostics")
                                enabled: root.controller.storageDiagnosticsAvailable
                                         || root.controller.storageDiagnosticsUnavailableReason.length > 0
                                accessibleDescription: qsTr("Copy storage diagnostics and the last maintenance outcome")
                                onClicked: root.controller.copyStorageDiagnostics()
                            }
                        }
                    }

                    GridLayout {
                        objectName: "storageMaintenanceActions"
                        Layout.fillWidth: true
                        Layout.minimumWidth: 0
                        columns: width >= 520 ? 2 : 1
                        columnSpacing: FluentTheme.space8
                        rowSpacing: FluentTheme.space8

                        FluentButton {
                            objectName: "resetScanCacheButton"
                            Layout.fillWidth: true
                            Layout.minimumWidth: 0
                            text: qsTr("Clear saved data…")
                            enabled: root.controller.canResetScanCache
                            accessibleDescription: enabled
                                                   ? qsTr("Clear saved scan results. Your settings and files are not affected.")
                                                   : root.controller.resetScanCacheBlockReason
                            onClicked: root.requestResetScanCache()
                            ToolTip.visible: hovered && !enabled
                            ToolTip.text: root.controller.resetScanCacheBlockReason
                        }
                        FluentButton {
                            objectName: "optimizeStorageButton"
                            Layout.fillWidth: true
                            Layout.minimumWidth: 0
                            text: qsTr("Free up space")
                            kind: "primary"
                            visible: !root.controller.storageMaintenanceInProgress
                            enabled: root.controller.canOptimizeStorage
                            accessibleDescription: enabled
                                                   ? qsTr("Remove old scan data to free up disk space. Your files are not affected.")
                                                   : root.controller.optimizeStorageBlockReason
                            onClicked: root.controller.optimizeStorage()
                            ToolTip.visible: hovered && !enabled
                            ToolTip.text: root.controller.optimizeStorageBlockReason
                        }
                        FluentButton {
                            objectName: "cancelStorageOptimizationButton"
                            Layout.fillWidth: true
                            Layout.minimumWidth: 0
                            text: qsTr("Cancel")
                            visible: root.controller.storageMaintenanceInProgress
                            enabled: root.controller.canCancelStorageOptimization
                            accessibleDescription: enabled
                                                   ? qsTr("Stop freeing up space. Progress so far is kept.")
                                                   : root.controller.storageMaintenanceStage
                            onClicked: root.controller.cancelStorageOptimization()
                            ToolTip.visible: hovered && !enabled
                            ToolTip.text: accessibleDescription
                        }
                    }

                    Text {
                        objectName: "storageMaintenanceBlockReasonText"
                        Layout.fillWidth: true
                        visible: !root.controller.storageMaintenanceInProgress
                                 && (!root.controller.canResetScanCache
                                     || !root.controller.canOptimizeStorage)
                        text: !root.controller.canResetScanCache
                              ? root.controller.resetScanCacheBlockReason
                              : root.controller.optimizeStorageBlockReason
                        color: FluentTheme.warning
                        wrapMode: Text.Wrap
                        Accessible.name: qsTr("Why this isn't available")
                        Accessible.description: text
                    }

                    FluentButton {
                        objectName: "reviewStorageRecoveryButton"
                        Layout.fillWidth: true
                        Layout.minimumWidth: 0
                        visible: root.controller.unresolvedTrashHistoryCount > 0
                                 || root.controller.trashHistoryAcknowledgementInProgress
                        text: root.controller.trashHistoryAcknowledgementInProgress
                              ? qsTr("Re-checking history…")
                              : qsTr("Review Recycle Bin history…")
                        enabled: root.controller.canAcknowledgeUnresolvedTrashHistory
                        accessibleDescription: enabled
                            ? qsTr("Check Recycle Bin history before changing saved scan data")
                            : root.controller.trashHistoryAcknowledgementInProgress
                              ? qsTr("Checking Recycle Bin history. Please wait.")
                              : qsTr("Available when the scan and other tasks finish.")
                        onClicked: root.requestOpenUnresolvedTrashHistory()
                        onActiveFocusChanged: {
                            if (activeFocus) {
                                const top = mapToItem(settingsFlickable.contentItem, 0, 0).y
                                const bottom = top + height
                                let target = settingsFlickable.contentY
                                if (top < target)
                                    target = top
                                else if (bottom > target + settingsFlickable.height)
                                    target = bottom - settingsFlickable.height
                                settingsFlickable.contentY = Math.max(0,
                                    Math.min(target, settingsFlickable.maximumContentY()))
                            }
                        }
                        ToolTip.visible: hovered && !enabled
                        ToolTip.text: accessibleDescription
                    }

                    Text {
                        objectName: "storageRecoveryStatusText"
                        Layout.fillWidth: true
                        Layout.minimumWidth: 0
                        visible: root.controller.unresolvedTrashHistoryCount > 0
                                 || root.controller.trashHistoryAcknowledgementInProgress
                                 || root.recoveryReviewRequested
                        text: root.controller.trashHistoryAcknowledgementInProgress
                              ? qsTr("Re-checking history…") : root.controller.statusMessage
                        color: root.controller.unresolvedTrashHistoryCount > 0
                               ? FluentTheme.warning : FluentTheme.textSecondary
                        wrapMode: Text.Wrap
                        Accessible.name: qsTr("Recycle Bin history status")
                        Accessible.description: text
                    }

                    Text {
                        objectName: "storageMaintenanceStatusText"
                        Layout.fillWidth: true
                        Layout.minimumWidth: 0
                        visible: root.controller.storageMaintenanceInProgress
                                 || root.controller.storageMaintenanceError.length > 0
                                 || root.controller.storageLastMaintenanceOutcome.length > 0
                        text: root.controller.storageMaintenanceInProgress
                              ? root.controller.storageMaintenanceStage
                              : root.controller.storageMaintenanceError.length > 0
                                ? root.controller.storageMaintenanceError
                                : root.controller.storageLastMaintenanceOutcome
                        color: root.controller.storageMaintenanceError.length > 0
                               ? FluentTheme.danger : FluentTheme.textSecondary
                        wrapMode: Text.Wrap
                        Accessible.name: qsTr("Free up space status")
                        Accessible.description: text
                    }

                    Text {
                        objectName: "storageMaintenanceProgressText"
                        Layout.fillWidth: true
                        Layout.minimumWidth: 0
                        visible: root.controller.storageMaintenanceInProgress
                                 || root.controller.storageMaintenanceRowsRemoved > 0
                                 || root.controller.storageMaintenanceSessionsCleared > 0
                                 || root.controller.storageMaintenanceReclaimedBytes > 0
                        text: qsTr("%1 records removed · %2 old scans cleared · %3 recovered")
                              .arg(root.controller.formatCountForUi(root.controller.storageMaintenanceRowsRemoved))
                              .arg(root.controller.formatCountForUi(root.controller.storageMaintenanceSessionsCleared))
                              .arg(root.controller.formatBytesForUi(root.controller.storageMaintenanceReclaimedBytes))
                        color: FluentTheme.textSecondary
                        wrapMode: Text.Wrap
                        Accessible.name: qsTr("Free up space progress")
                        Accessible.description: text
                    }
                }
            }

            Text {
                objectName: "databaseLocationBlockReasonText"
                Layout.fillWidth: true
                visible: !root.controller.canChangeDatabaseLocation
                         && root.controller.databaseLocationBlockReason.length > 0
                text: root.controller.databaseLocationBlockReason
                color: FluentTheme.warning
                wrapMode: Text.Wrap
                Accessible.name: qsTr("Can't change folder right now")
                Accessible.description: text
            }

            ColumnLayout {
                objectName: "databaseStorageProgressPanel"
                Layout.fillWidth: true
                visible: root.controller.databaseStorageOperationInProgress
                spacing: FluentTheme.space8

                Text {
                    Layout.fillWidth: true
                    text: root.controller.databaseStorageStage
                    color: FluentTheme.textPrimary
                    font.family: FluentTheme.strongFontFamily
                    wrapMode: Text.Wrap
                }
                ProgressBar {
                    objectName: "databaseStorageProgressBar"
                    Layout.fillWidth: true
                    from: 0
                    to: 1
                    value: Math.max(0, Math.min(1,
                                              root.controller.databaseStorageProgress))
                    indeterminate: root.controller.databaseStorageProgress < 0
                    Accessible.name: qsTr("Saved scan data progress")
                    Accessible.description: root.controller.databaseStorageStage
                }
                RowLayout {
                    Layout.fillWidth: true
                    Item { Layout.fillWidth: true }
                    FluentButton {
                        objectName: "cancelDatabaseStorageOperationButton"
                        text: qsTr("Cancel")
                        enabled: root.controller.databaseStorageCancellable
                        accessibleDescription: enabled
                                               ? qsTr("Stop before the switch begins")
                                               : qsTr("This step can't be cancelled")
                        onClicked: root.controller.cancelDatabaseStorageOperation()
                    }
                }
            }

            Text {
                objectName: "databaseStorageErrorText"
                Layout.fillWidth: true
                visible: root.controller.databaseStorageError.length > 0
                         && root.controller.databasePath.length > 0
                         && !root.controller.databaseStorageOperationInProgress
                text: root.controller.databaseStorageError
                color: FluentTheme.danger
                wrapMode: Text.Wrap
                 Accessible.name: qsTr("Saved scan data error")
                Accessible.description: text
            }
        }
    }

    function focusScanCacheLocationReview() {
        root.open()
        Qt.callLater(function() {
            if (!root.visible)
                return
            settingsFlickable.contentY = Math.max(
                        0,
                        scanCacheStorageSectionHeader.y - FluentTheme.space16)
            reviewScanCacheLocationButton.forceActiveFocus()
        })
    }

    function controllerValue(name, fallback) {
        const value = root.controller[name]
        return value === undefined || value === null ? fallback : value
    }

    function profileStateValue(name, fallback) {
        const value = root.controller[name]
        if (value === undefined || value === null || String(value).length === 0)
            return fallback
        return String(value)
    }

    function profileStateIsReady() {
        const value = root.controller["profileStateReady"]
        return value === true || value === 1
    }

    function profileStateStatus() {
        const error = root.profileStateValue("profileStateError", "")
        if (error.length > 0)
            return error
        return root.profileStateIsReady() ? qsTr("Available") : qsTr("Unavailable")
    }

    function storageObjectSummary() {
        const objects = root.controller.storageLargestObjects || []
        if (objects.length === 0)
            return root.controller.storageObjectBreakdownError.length > 0
                    ? root.controller.storageObjectBreakdownError
                    : qsTr("Unavailable")
        return objects.map(function(object) {
            const label = object.type && object.type.length > 0
                    ? object.name + " (" + object.type + ")" : object.name
            return label + ": "
                    + root.controller.formatBytesForUi(Number(object.bytes || -1))
        }).join("\n")
    }
}
