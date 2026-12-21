pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

Item {
    id: root

    required property var controller
    property var chrome: null
    property bool windowMaximized: false

    readonly property bool customChromeActive: Boolean(chrome && chrome.customChromeActive)
    readonly property bool micaActive: Boolean(chrome && chrome.micaActive)
    // Below this width the labelled secondary commands collapse to icons
    // (their text stays as accessible name and tooltip).
    readonly property bool compactSecondaryCommands: width < (customChromeActive ? 1860 : 1720)
    readonly property string currentThemeMode: {
        const mode = controller && controller.themeMode !== undefined
                ? String(controller.themeMode) : "system"
        if (mode === "light" || mode === "dark")
            return mode
        return "system"
    }
    readonly property string searchText: globalSearchField.text
    property bool syncingSearchFromController: false

    signal startScanRequested()
    signal restartScanRequested()
    signal pauseScanRequested()
    signal resumeScanRequested()
    signal cancelScanRequested()
    signal resetScanIndexRequested()
    signal settingsRequested()
    signal statusPillClicked()
    signal searchSubmitted(string query)
    signal minimizeRequested()
    signal maximizeToggleRequested()
    signal closeRequested()

    objectName: "appTitleBar"
    implicitHeight: FluentTheme.titleBarHeight

    function focusSearchField() {
        globalSearchField.forceActiveFocus()
        globalSearchField.selectAll()
    }

    function registerChrome() {
        if (!root.chrome || !root.chrome.customChromeActive)
            return
        root.chrome.registerTitleBar(root)
        const interactiveControls = [
            startScanButton,
            restartScanButton,
            pauseResumeButton,
            cancelScanButton,
            globalSearchField,
            resetScanIndexButton,
            statusPillButton,
            themeMenuButton,
            settingsButton
        ]
        for (let i = 0; i < interactiveControls.length; ++i) {
            root.chrome.setHitTestVisible(interactiveControls[i], true)
        }
        root.chrome.registerSystemButton(0, minimizeWindowButton)
        root.chrome.registerSystemButton(1, maximizeWindowButton)
        root.chrome.registerSystemButton(2, closeWindowButton)
    }

    function syncThemeMenuSelection() {
        const mode = root.currentThemeMode
        themeOptionSystem.checked = (mode === "system")
        themeOptionLight.checked = (mode === "light")
        themeOptionDark.checked = (mode === "dark")
    }

    function commitSearch(query) {
        searchDebounceTimer.stop()
        const normalized = String(query || "").trim()
        if (root.controller && root.controller.groupSearchQuery !== undefined
                && String(root.controller.groupSearchQuery) !== normalized) {
            root.controller.groupSearchQuery = normalized
        }
        root.searchSubmitted(normalized)
    }

    function syncSearchFromController() {
        if (!root.controller || root.controller.groupSearchQuery === undefined)
            return
        const next = String(root.controller.groupSearchQuery)
        if (globalSearchField.text.trim() === next
                && !(next.length === 0 && globalSearchField.text.length > 0)) {
            return
        }
        root.syncingSearchFromController = true
        searchDebounceTimer.stop()
        globalSearchField.text = next
        root.syncingSearchFromController = false
    }

    onCurrentThemeModeChanged: syncThemeMenuSelection()

    Component.onCompleted: {
        syncThemeMenuSelection()
        syncSearchFromController()
        registerChrome()
    }

    Timer {
        id: searchDebounceTimer
        interval: 250
        repeat: false
        onTriggered: root.commitSearch(globalSearchField.text)
    }

    Connections {
        target: root.controller
        enabled: root.controller !== null && root.controller !== undefined
        function onGroupSearchQueryChanged() {
            root.syncSearchFromController()
        }
    }

    Connections {
        target: root.chrome
        enabled: root.chrome !== null && root.chrome !== undefined
        function onChromeStateChanged() {
            root.registerChrome()
        }
    }

    Rectangle {
        anchors.fill: parent
        color: root.micaActive ? FluentTheme.micaChromeTint : FluentTheme.canvas
    }

    RowLayout {
        anchors.fill: parent
        spacing: 0

        // Main command strip (keeps objectName "titleCommandBar" for contract continuity).
        RowLayout {
            id: titleCommandBar
            objectName: "titleCommandBar"
            Layout.fillWidth: true
            Layout.minimumWidth: 0
            Layout.fillHeight: true
            Layout.leftMargin: FluentTheme.space12
            Layout.rightMargin: root.customChromeActive ? FluentTheme.space8 : FluentTheme.space12
            spacing: FluentTheme.space4

            // Brand mark (only shown alongside custom title bar chrome, or subtle icon).
            RowLayout {
                visible: root.customChromeActive
                spacing: FluentTheme.space8
                Layout.rightMargin: FluentTheme.space8

                Image {
                    source: root.customChromeActive ? "qrc:/icons/fs_dedup_cleaner.ico" : ""
                    sourceSize.width: 16
                    sourceSize.height: 16
                    Layout.preferredWidth: 16
                    Layout.preferredHeight: 16
                    fillMode: Image.PreserveAspectFit
                    smooth: true
                    Accessible.ignored: true
                }

                Text {
                    visible: root.width >= 1360
                    text: qsTr("FS Dedup Cleaner")
                    color: FluentTheme.textPrimary
                    font.family: FluentTheme.strongFontFamily
                    font.pixelSize: FluentTheme.fontCaption
                    verticalAlignment: Text.AlignVCenter
                    Accessible.ignored: true
                }
            }

            FluentButton {
                id: startScanButton
                objectName: "startScanButton"
                visible: !root.controller.scanning
                iconGlyph: FluentTheme.glyphPlay
                text: root.controller.scanStartPhase !== undefined
                      && root.controller.scanStartPhase > 0
                      && root.controller.scanStartPhase < 6
                      ? qsTr("Preparing scan...")
                      : root.controller.scanKind === 1
                      ? qsTr("Resume scan")
                      : root.controller.scanKind === 2
                        ? qsTr("Scan changes")
                        : root.controller.scanKind === 3
                          ? qsTr("Rescan folders")
                          : qsTr("Start scan")
                kind: "primary"
                enabled: root.controller.canRequestScanStart !== undefined
                         ? root.controller.canRequestScanStart
                         : !root.controller.trashOperationInProgress
                           && root.controller.scanPhase === 0
                           && !root.controller.scanIndexResetRequired
                           && !root.controller.scanIndexResetInProgress
                           && root.controller.enabledScopes.length > 0
                accessibleDescription: root.controller.scanStartBlockReason !== undefined
                                       && root.controller.scanStartBlockReason.length > 0
                                       ? root.controller.scanStartBlockReason
                                       : root.controller.enabledScopes.length === 0
                                       ? qsTr("Add a folder to scan first")
                                       : root.controller.scanIndexResetRequired
                                         ? qsTr("Clear saved scan data first")
                                         : root.controller.scanKind === 1
                                           ? qsTr("Continue where the last scan stopped")
                                           : root.controller.scanKind === 2
                                             ? qsTr("Check only what changed since the last scan")
                                             : root.controller.scanKind === 3
                                               ? qsTr("Scan the affected folders again")
                                               : qsTr("Scan all your folders for duplicates")
                ToolTip.visible: hovered && !enabled && accessibleDescription.length > 0
                ToolTip.delay: 400
                ToolTip.text: accessibleDescription
                onClicked: root.startScanRequested()
            }

            FluentButton {
                id: restartScanButton
                objectName: "restartScanButton"
                visible: !root.controller.scanning && root.controller.scanKind === 1
                iconGlyph: FluentTheme.glyphRefresh
                text: qsTr("Restart scan")
                kind: "standard"
                enabled: startScanButton.enabled
                accessibleDescription: root.controller.scanStartBlockReason !== undefined
                                       && root.controller.scanStartBlockReason.length > 0
                                       ? root.controller.scanStartBlockReason
                                       : qsTr("Start over and scan all your folders again")
                ToolTip.visible: hovered && !enabled && accessibleDescription.length > 0
                ToolTip.delay: 400
                ToolTip.text: accessibleDescription
                onClicked: root.restartScanRequested()
            }

            FluentButton {
                id: pauseResumeButton
                objectName: "pauseResumeButton"
                visible: root.controller.scanning
                iconGlyph: root.controller.scanPauseState === 0
                           ? FluentTheme.glyphPause : FluentTheme.glyphPlay
                text: root.controller.scanPauseState === 1
                      ? qsTr("Resume")
                      : root.controller.scanPauseState === 2
                        ? qsTr("Resume")
                        : root.controller.scanPauseState === 3
                          ? qsTr("Resuming...")
                          : qsTr("Pause")
                kind: "standard"
                enabled: root.controller.scanPauseState === 0
                         || ((root.controller.scanPauseState === 1
                              || root.controller.scanPauseState === 2)
                             && (root.controller.canResumePausedScan === undefined
                                 || root.controller.canResumePausedScan))
                accessibleDescription: (root.controller.scanPauseState === 1
                                        || root.controller.scanPauseState === 2)
                                       && root.controller.resumePausedScanBlockReason !== undefined
                                       && root.controller.resumePausedScanBlockReason.length > 0
                                       ? root.controller.resumePausedScanBlockReason
                                       : root.controller.scanPauseState === 1
                                         ? qsTr("Keep scanning")
                                         : root.controller.scanPauseState === 2
                                           ? qsTr("Continue scanning")
                                           : root.controller.scanPauseState === 3
                                             ? qsTr("Resuming the scan")
                                             : qsTr("Pause the scan")
                ToolTip.visible: hovered && !enabled && accessibleDescription.length > 0
                ToolTip.delay: 400
                ToolTip.text: accessibleDescription
                onClicked: {
                    if (root.controller.scanPauseState === 1
                            || root.controller.scanPauseState === 2)
                        root.resumeScanRequested()
                    else if (root.controller.scanPauseState === 0)
                        root.pauseScanRequested()
                }
            }

            FluentButton {
                id: cancelScanButton
                objectName: "cancelScanButton"
                visible: root.controller.scanning
                iconGlyph: FluentTheme.glyphCancel
                text: qsTr("Cancel")
                kind: "standard"
                enabled: !root.controller.trashOperationInProgress
                accessibleDescription: qsTr("Stop the scan. Results found so far are kept.")
                onClicked: root.cancelScanRequested()
            }

            Item {
                Layout.fillWidth: true
                Layout.minimumWidth: FluentTheme.space4
            }

            TextField {
                id: globalSearchField
                objectName: "globalSearchField"
                Layout.fillWidth: true
                Layout.minimumWidth: 140
                Layout.maximumWidth: 320
                Layout.preferredHeight: 30
                leftPadding: 30
                rightPadding: clearSearchButton.visible ? 28 : 10
                font.family: FluentTheme.fontFamily
                font.pixelSize: FluentTheme.fontCaption
                placeholderText: qsTr("Search duplicates, paths, extensions…")
                maximumLength: 1024
                selectByMouse: true
                Accessible.name: qsTr("Search duplicates")
                Accessible.description: qsTr("Filter duplicate groups by file name, path, or extension")
                onTextChanged: {
                    if (!root.syncingSearchFromController)
                        searchDebounceTimer.restart()
                }
                onAccepted: root.commitSearch(text)
                Keys.onEscapePressed: function(event) {
                    globalSearchField.focus = false
                    event.accepted = true
                }

                FluentIcon {
                    anchors.left: parent.left
                    anchors.leftMargin: 9
                    anchors.verticalCenter: parent.verticalCenter
                    glyph: FluentTheme.glyphSearch
                    size: 13
                    color: FluentTheme.textSecondary
                }

                AbstractButton {
                    id: clearSearchButton
                    objectName: "clearGlobalSearchButton"
                    anchors.right: parent.right
                    anchors.rightMargin: 4
                    anchors.verticalCenter: parent.verticalCenter
                    width: 22
                    height: 22
                    visible: globalSearchField.text.length > 0
                    Accessible.name: qsTr("Clear search")
                    onClicked: {
                        root.syncingSearchFromController = true
                        globalSearchField.clear()
                        root.syncingSearchFromController = false
                        root.commitSearch("")
                    }

                    background: Rectangle {
                        radius: FluentTheme.controlRadius
                        color: clearSearchButton.down
                               ? FluentTheme.surfacePressed
                               : clearSearchButton.hovered
                                 ? FluentTheme.surfaceHover
                                 : "transparent"
                    }

                    contentItem: FluentIcon {
                        anchors.centerIn: parent
                        glyph: FluentTheme.glyphCancel
                        size: 10
                        color: FluentTheme.textSecondary
                    }
                }
            }

            Item {
                Layout.fillWidth: true
                Layout.minimumWidth: FluentTheme.space4
            }

            FluentButton {
                id: resetScanIndexButton
                objectName: "resetScanIndexButton"
                visible: root.controller.scanIndexResetRequired
                text: qsTr("Clear saved scan data")
                kind: "primary"
                enabled: !root.controller.scanIndexResetInProgress
                         && !root.controller.databaseInitializing
                accessibleDescription: qsTr("Clear saved scan data so you can keep scanning")
                onClicked: root.resetScanIndexRequested()
            }

            FluentButton {
                id: statusPillButton
                objectName: "statusPillButton"
                readonly property bool hasIssues: Number(root.controller.directoryIssueActiveCount || 0) > 0
                readonly property bool hasCacheAlert:
                    Number(root.controller.cacheHealthUnavailableCount || 0) > 0
                    || Number(root.controller.cacheHealthUnresolvedCount || 0) > 0
                readonly property bool hasTrashAlert:
                    Number(root.controller.unresolvedTrashHistoryCount || 0) > 0
                readonly property bool scanPausedState:
                    root.controller.scanning
                    && (Boolean(root.controller.scanPaused)
                        || Number(root.controller.scanPauseState || 0) === 1
                        || Number(root.controller.scanPauseState || 0) === 2)
                iconGlyph: hasIssues || hasTrashAlert
                           ? FluentTheme.glyphWarning
                           : hasCacheAlert
                             ? FluentTheme.glyphHealth
                             : scanPausedState
                               ? FluentTheme.glyphPause
                               : root.controller.scanning
                                 ? FluentTheme.glyphRefresh
                                 : FluentTheme.glyphCompleted
                iconOnly: root.width < 1120
                text: hasIssues
                      ? (Number(root.controller.directoryIssueActiveCount || 0) === 1
                         ? qsTr("1 issue")
                         : qsTr("%1 issues").arg(root.controller.formatCountForUi(
                                                     root.controller.directoryIssueActiveCount)))
                      : hasTrashAlert
                        ? qsTr("Cleanup issue")
                        : hasCacheAlert
                          ? qsTr("Health check")
                          : scanPausedState
                            ? qsTr("Paused")
                            : root.controller.scanning
                              ? qsTr("Scanning")
                              : root.controller.partialResultsAvailable
                                ? qsTr("Partial results")
                                : root.controller.showingPreviousResults
                                  ? qsTr("Saved results")
                                  : qsTr("Ready")
                kind: hasIssues || hasCacheAlert || hasTrashAlert ? "standard" : "subtle"
                accessibleDescription: hasIssues
                                       ? qsTr("Open scan problems")
                                       : hasTrashAlert
                                         ? qsTr("Open cleanup recovery")
                                         : hasCacheAlert
                                           ? qsTr("Open saved results health check")
                                           : qsTr("Open scan status details")
                onClicked: root.statusPillClicked()
            }

            FluentButton {
                id: themeMenuButton
                objectName: "themeMenuButton"
                iconGlyph: root.currentThemeMode === "light"
                           ? FluentTheme.glyphBrightness
                           : root.currentThemeMode === "dark"
                             ? FluentTheme.glyphQuietHours
                             : FluentTheme.glyphTheme
                iconOnly: true
                text: qsTr("Theme")
                kind: "subtle"
                accessibleDescription: qsTr("Switch between System, Light, and Dark theme")
                onClicked: {
                    if (themeMenu.visible)
                        themeMenu.close()
                    else
                        themeMenu.open()
                }

                Menu {
                    id: themeMenu
                    objectName: "themeMenu"
                    x: themeMenuButton.width - width
                    y: themeMenuButton.height + 2
                    onAboutToShow: root.syncThemeMenuSelection()

                    ButtonGroup {
                        id: themeMenuGroup
                        exclusive: true
                    }

                    MenuItem {
                        id: themeOptionSystem
                        objectName: "themeOptionSystem"
                        text: qsTr("System")
                        checkable: true
                        ButtonGroup.group: themeMenuGroup
                        onTriggered: {
                            root.controller.setThemeMode("system")
                            root.syncThemeMenuSelection()
                            themeMenu.close()
                        }
                    }

                    MenuItem {
                        id: themeOptionLight
                        objectName: "themeOptionLight"
                        text: qsTr("Light")
                        checkable: true
                        ButtonGroup.group: themeMenuGroup
                        onTriggered: {
                            root.controller.setThemeMode("light")
                            root.syncThemeMenuSelection()
                            themeMenu.close()
                        }
                    }

                    MenuItem {
                        id: themeOptionDark
                        objectName: "themeOptionDark"
                        text: qsTr("Dark")
                        checkable: true
                        ButtonGroup.group: themeMenuGroup
                        onTriggered: {
                            root.controller.setThemeMode("dark")
                            root.syncThemeMenuSelection()
                            themeMenu.close()
                        }
                    }
                }
            }

            FluentButton {
                id: settingsButton
                objectName: "settingsButton"
                iconGlyph: FluentTheme.glyphSettings
                iconOnly: root.compactSecondaryCommands
                text: qsTr("Settings")
                kind: "subtle"
                accessibleDescription: qsTr("Open settings")
                onClicked: root.settingsRequested()
            }
        }

        // Custom Windows 11 caption buttons (hidden when QWindowKit chrome is inactive).
        Row {
            id: windowCaptionButtons
            visible: root.customChromeActive
            Layout.fillHeight: true
            spacing: 0

            AbstractButton {
                id: minimizeWindowButton
                objectName: "minimizeWindowButton"
                visible: root.customChromeActive
                width: 46
                height: root.height
                Accessible.name: qsTr("Minimize")
                Accessible.description: qsTr("Minimize window")
                onClicked: root.minimizeRequested()

                background: Rectangle {
                    color: minimizeWindowButton.down
                           ? FluentTheme.surfacePressed
                           : minimizeWindowButton.hovered
                             ? FluentTheme.surfaceHover
                             : "transparent"
                }

                contentItem: FluentIcon {
                    anchors.centerIn: parent
                    glyph: FluentTheme.glyphChromeMinimize
                    size: 10
                    color: FluentTheme.textPrimary
                }
            }

            AbstractButton {
                id: maximizeWindowButton
                objectName: "maximizeWindowButton"
                visible: root.customChromeActive
                width: 46
                height: root.height
                Accessible.name: root.windowMaximized ? qsTr("Restore") : qsTr("Maximize")
                Accessible.description: root.windowMaximized
                                        ? qsTr("Restore window size")
                                        : qsTr("Maximize window")
                onClicked: root.maximizeToggleRequested()

                background: Rectangle {
                    color: maximizeWindowButton.down
                           ? FluentTheme.surfacePressed
                           : maximizeWindowButton.hovered
                             ? FluentTheme.surfaceHover
                             : "transparent"
                }

                contentItem: FluentIcon {
                    anchors.centerIn: parent
                    glyph: root.windowMaximized
                           ? FluentTheme.glyphChromeRestore
                           : FluentTheme.glyphChromeMaximize
                    size: 10
                    color: FluentTheme.textPrimary
                }
            }

            AbstractButton {
                id: closeWindowButton
                objectName: "closeWindowButton"
                visible: root.customChromeActive
                width: 46
                height: root.height
                Accessible.name: qsTr("Close")
                Accessible.description: qsTr("Close window")
                onClicked: root.closeRequested()

                background: Rectangle {
                    color: closeWindowButton.down
                           ? FluentTheme.dangerPressed
                           : closeWindowButton.hovered
                             ? FluentTheme.dangerFill
                             : "transparent"
                }

                contentItem: FluentIcon {
                    anchors.centerIn: parent
                    glyph: FluentTheme.glyphChromeClose
                    size: 10
                    color: closeWindowButton.hovered || closeWindowButton.down
                           ? FluentTheme.dangerText
                           : FluentTheme.textPrimary
                }
            }
        }
    }
}
