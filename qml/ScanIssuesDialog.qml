pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

Dialog {
    id: root

    required property var controller

    objectName: "scanIssuesDialog"
    parent: Overlay.overlay
    modal: true
    closePolicy: Popup.CloseOnEscape
    standardButtons: Dialog.NoButton
    width: Math.min(1120, parent ? parent.width - 32 : 1120)
    height: Math.min(760, parent ? parent.height - 32 : 760)
    x: parent ? Math.round((parent.width - width) / 2) : 0
    y: parent ? Math.round((parent.height - height) / 2) : 0
    title: qsTr("Scan problems")
    padding: FluentTheme.space16

    property bool showTechnicalDetails: false

    // Shared by the header spacer and every wide row so the action column,
    // and therefore the reason column beside it, lines up with its heading.
    // Two equal cells hold the widest label ("Restart location").
    readonly property int issueActionColumnWidth: 288
    readonly property int issueActionMinimumCellWidth: 132

    property bool initialHistory: false
    property string initialScope: ""
    function openForRetainedScope(scope) {
        initialHistory = true
        initialScope = scope
        open()
    }
    onOpened: {
        sessionFilter.currentIndex = initialHistory ? 1 : 0
        activityFilter.currentIndex = initialHistory ? 2 : 0
        searchField.text = ""
        scopeField.text = initialScope
        reasonFilter.currentIndex = 0
        controller.openDirectoryIssues(initialHistory, initialScope)
        initialHistory = false
        initialScope = ""
    }
    onClosed: {
        excludeConfirmation.close()
        clearConfirmation.close()
        controller.closeDirectoryIssues()
    }

    background: Rectangle {
        color: FluentTheme.surface
        radius: FluentTheme.surfaceRadius
        border.width: 1
        border.color: FluentTheme.stroke
    }

    function refresh() {
        controller.refreshDirectoryIssues(
                    sessionFilter.currentIndex,
                    activityFilter.currentIndex,
                    searchField.text,
                    scopeField.text,
                    reasonFilter.currentIndex - 1)
    }

    // Capability-detect the controller's bounded per-issue and per-scope recovery APIs.
    function retryIssue(issueId, path) {
        if (typeof controller.retryDirectoryIssue === "function")
            controller.retryDirectoryIssue(issueId)
        else if (typeof controller.retryScanDirectoryIssue === "function")
            controller.retryScanDirectoryIssue(issueId, path)
        else
            return
        Qt.callLater(root.refresh)
    }

    function retryScope(scope) {
        if (typeof controller.retryDirectoryIssuesForScope === "function")
            controller.retryDirectoryIssuesForScope(scope)
        else if (typeof controller.retryActiveDirectoryIssuesInScope === "function")
            controller.retryActiveDirectoryIssuesInScope(scope)
        else
            return
        Qt.callLater(root.refresh)
    }

    function restartIssueLocation(issueId) {
        if (typeof controller.restartDirectoryIssueLocation === "function")
            controller.restartDirectoryIssueLocation(issueId)
        else
            return
        Qt.callLater(root.refresh)
    }

    readonly property string retryError: {
        const value = controller["directoryIssueRetryError"]
        return value === undefined || value === null ? "" : String(value)
    }

    readonly property bool retryInProgress: {
        const value = controller["directoryIssueRetryInProgress"]
        return value === true
    }

    Connections {
        target: root.controller

        function onDirectoryIssueExclusionPreviewReady() {
            if (root.visible
                    && root.controller.directoryIssueExclusionPreviewError.length === 0)
                excludeConfirmation.open()
        }
    }

    Dialog {
        id: excludeConfirmation
        objectName: "excludeDirectoryIssueConfirmation"
        parent: Overlay.overlay
        modal: true
        implicitWidth: 568
        width: Math.min(implicitWidth,
                        parent ? Math.max(0, parent.width - 32) : implicitWidth)
        // Do not bind height back to Dialog.implicitHeight here.  In Qt 6.11
        // the dialog style derives its implicit height from the content item
        // after available dimensions are resolved, which creates a loop for
        // a wrapped confirmation message.  Measure the owned content directly
        // and measure this dialog's title, padding, and buttons instead.
        readonly property real boundedHeight:
            Math.max(192, excludeConfirmationContent.implicitHeight
                     + topPadding + bottomPadding
                     + implicitHeaderHeight + implicitFooterHeight
                     + (implicitHeaderHeight > 0 ? spacing : 0)
                     + (implicitFooterHeight > 0 ? spacing : 0))
        height: Math.min(boundedHeight,
                         parent ? Math.max(0, parent.height - 32) : boundedHeight)
        x: parent ? Math.max(0, Math.round((parent.width - width) / 2)) : 0
        y: parent ? Math.max(0, Math.round((parent.height - height) / 2)) : 0
        title: qsTr("Skip this folder in future scans?")
        standardButtons: Dialog.Yes | Dialog.Cancel
        closePolicy: Popup.CloseOnEscape
        onAccepted: root.controller.confirmDirectoryIssueExclusion()

        contentItem: ColumnLayout {
            id: excludeConfirmationContent
            width: Math.max(0, excludeConfirmation.availableWidth)
            spacing: FluentTheme.space12

            Text {
                Layout.fillWidth: true
                text: root.controller.pendingDirectoryIssueExclusionPath
                color: FluentTheme.textPrimary
                font.family: FluentTheme.strongFontFamily
                wrapMode: Text.WrapAnywhere
            }
            Text {
                Layout.fillWidth: true
                text: qsTr("This clears %1 problem(s) in this folder and its subfolders. They stay in the history. Your files are not affected.")
                      .arg(root.controller.formatCountForUi(root.controller.pendingDirectoryIssueExclusionImpact))
                color: FluentTheme.textSecondary
                wrapMode: Text.Wrap
            }
        }
    }

    Dialog {
        id: clearConfirmation
        objectName: "clearDirectoryIssueHistoryConfirmation"
        parent: Overlay.overlay
        modal: true
        implicitWidth: 548
        width: Math.min(implicitWidth,
                        parent ? Math.max(0, parent.width - 32) : implicitWidth)
        // Keep this independent from Dialog.implicitHeight for the same
        // wrapped-content cycle described above.
        readonly property real boundedHeight:
            Math.max(192, clearConfirmationMessage.implicitHeight
                     + topPadding + bottomPadding
                     + implicitHeaderHeight + implicitFooterHeight
                     + (implicitHeaderHeight > 0 ? spacing : 0)
                     + (implicitFooterHeight > 0 ? spacing : 0))
        height: Math.min(boundedHeight,
                         parent ? Math.max(0, parent.height - 32) : boundedHeight)
        x: parent ? Math.max(0, Math.round((parent.width - width) / 2)) : 0
        y: parent ? Math.max(0, Math.round((parent.height - height) / 2)) : 0
        title: qsTr("Clear problem history?")
        standardButtons: Dialog.Yes | Dialog.Cancel
        closePolicy: Popup.CloseOnEscape
        onAccepted: root.controller.clearDirectoryIssueHistory()

        contentItem: Text {
            id: clearConfirmationMessage
            width: Math.max(0, clearConfirmation.availableWidth)
            text: qsTr("%1 past problem(s) will be removed from this list. Your files, scan locations, skipped folders, and duplicate results are not affected.")
                  .arg(root.controller.formatCountForUi(root.controller.directoryIssueHistoryCount))
            color: FluentTheme.textPrimary
            wrapMode: Text.Wrap
        }
    }

    header: Rectangle {
        implicitHeight: 58
        color: FluentTheme.surfaceSecondary
        radius: FluentTheme.surfaceRadius

        RowLayout {
            anchors.fill: parent
            anchors.leftMargin: FluentTheme.space16
            anchors.rightMargin: FluentTheme.space16

            Text {
                Layout.fillWidth: true
                text: qsTr("Scan problems")
                color: FluentTheme.textPrimary
                font.family: FluentTheme.strongFontFamily
                font.pixelSize: 20
            }
            StatusBadge {
                text: qsTr("%1 active").arg(root.controller.formatCountForUi(root.controller.directoryIssueActiveCount))
                tone: root.controller.directoryIssueActiveCount > 0 ? "warning" : "neutral"
            }
            StatusBadge {
                text: qsTr("%1 in history").arg(root.controller.formatCountForUi(root.controller.directoryIssueHistoryCount))
                tone: "info"
            }
        }
    }

    footer: Rectangle {
        implicitHeight: 64
        color: FluentTheme.surfaceSecondary
        radius: FluentTheme.surfaceRadius

        RowLayout {
            anchors.fill: parent
            anchors.leftMargin: FluentTheme.space16
            anchors.rightMargin: FluentTheme.space16
            spacing: FluentTheme.space8

            Text {
                Layout.fillWidth: true
                text: root.controller.directoryIssueMatchingCount === 0
                      ? qsTr("No matching problems")
                      : qsTr("Showing %1–%2 of %3")
                        .arg(root.controller.formatCountForUi(root.controller.directoryIssuePageStart + 1))
                        .arg(root.controller.formatCountForUi(root.controller.directoryIssuePageEnd))
                        .arg(root.controller.formatCountForUi(root.controller.directoryIssueMatchingCount))
                color: FluentTheme.textSecondary
            }
            FluentButton {
                objectName: "previousDirectoryIssuesButton"
                text: qsTr("Previous")
                enabled: root.controller.directoryIssueCanLoadPrevious
                onClicked: root.controller.loadPreviousDirectoryIssues()
            }
            FluentButton {
                objectName: "nextDirectoryIssuesButton"
                text: qsTr("Next")
                enabled: root.controller.directoryIssueCanLoadNext
                onClicked: root.controller.loadNextDirectoryIssues()
            }
            FluentButton {
                text: qsTr("Close")
                kind: "primary"
                onClicked: root.close()
            }
        }
    }

    contentItem: ColumnLayout {
        id: dialogContent
        width: Math.max(0, root.availableWidth)
        Layout.minimumWidth: 0
        spacing: FluentTheme.space12

        Flow {
            id: filterLayout
            objectName: "directoryIssueFilterLayout"
            Layout.fillWidth: true
            Layout.minimumWidth: 0
            Layout.maximumWidth: Math.max(0, root.availableWidth)
            width: Math.max(0, root.availableWidth)
            spacing: FluentTheme.space8

            ComboBox {
                id: sessionFilter
                objectName: "directoryIssueSessionFilter"
                width: Math.min(180, Math.max(0, filterLayout.width))
                model: [qsTr("Latest scan"), qsTr("All scans")]
                Accessible.name: qsTr("Show problems from")
            }
            ComboBox {
                id: activityFilter
                objectName: "directoryIssueActivityFilter"
                width: Math.min(180, Math.max(0, filterLayout.width))
                model: [qsTr("Needs attention"), qsTr("Skipped folders"), qsTr("All")]
                Accessible.name: qsTr("Problem status")
            }
            ComboBox {
                id: reasonFilter
                objectName: "directoryIssueReasonFilter"
                width: Math.min(180, Math.max(0, filterLayout.width))
                model: [
                    qsTr("All problems"),
                    qsTr("Couldn't open safely"),
                    qsTr("Folder changed during scan"),
                    qsTr("Not fully scanned"),
                    qsTr("Other")
                ]
                Accessible.name: qsTr("Problem type")
            }
            TextField {
                id: searchField
                objectName: "directoryIssueSearchField"
                width: Math.min(320, Math.max(0, filterLayout.width))
                placeholderText: qsTr("Search folders or problems")
                Accessible.name: qsTr("Search scan problems")
                onAccepted: root.refresh()
            }
            TextField {
                id: scopeField
                objectName: "directoryIssueScopeField"
                width: Math.min(180, Math.max(0, filterLayout.width))
                placeholderText: qsTr("Scan location")
                Accessible.name: qsTr("Filter by scan location")
                onAccepted: root.refresh()
            }
            FluentButton {
                objectName: "retryDirectoryIssuesForScopeButton"
                text: qsTr("Retry all in this location")
                visible: scopeField.text.trim().length > 0
                enabled: root.controller.directoryIssueActionsAllowed
                         && !root.retryInProgress
                         && !root.controller.directoryIssueLoading
                accessibleDescription: qsTr("Check these folders again and include the ones that can be read in the next scan")
                onClicked: root.retryScope(scopeField.text.trim())
            }
            FluentButton {
                objectName: "directoryIssueTechnicalDetailsButton"
                kind: "subtle"
                text: root.showTechnicalDetails ? qsTr("Hide technical details") : qsTr("Show technical details")
                accessibleDescription: qsTr("Show or hide error codes and scan session numbers")
                onClicked: root.showTechnicalDetails = !root.showTechnicalDetails
            }
            FluentButton {
                objectName: "refreshDirectoryIssuesButton"
                text: qsTr("Refresh")
                enabled: !root.controller.directoryIssueLoading
                onClicked: root.refresh()
            }
            FluentButton {
                objectName: "clearDirectoryIssueHistoryButton"
                text: qsTr("Clear history")
                kind: "danger"
                enabled: root.controller.directoryIssueActionsAllowed
                         && root.controller.directoryIssueHistoryCount > 0
                accessibleDescription: qsTr("Permanently clear past scan problems after you confirm")
                onClicked: clearConfirmation.open()
            }
        }

        Rectangle {
            id: issueHeader
            Layout.fillWidth: true
            readonly property bool compactLayout: width < 1000
            implicitHeight: headerLayout.implicitHeight + FluentTheme.space24
            color: FluentTheme.surfaceSecondary
            radius: FluentTheme.controlRadius

            GridLayout {
                id: headerLayout
                x: FluentTheme.space12
                y: FluentTheme.space12
                width: Math.max(0, parent.width - FluentTheme.space24)
                columns: parent.compactLayout ? 1 : 4
                columnSpacing: FluentTheme.space12
                rowSpacing: parent.compactLayout ? FluentTheme.space4 : 0

                // Mirror the row delegate's column rules exactly: in the wide
                // layout only the reason column fills, so every heading sits
                // over its own content.
                Text {
                    Layout.minimumWidth: 0
                    Layout.preferredWidth: issueHeader.compactLayout ? 0 : 300
                    Layout.fillWidth: issueHeader.compactLayout
                    text: qsTr("Folder")
                    color: FluentTheme.textSecondary
                    font.family: FluentTheme.strongFontFamily
                    elide: Text.ElideRight
                }
                Text {
                    Layout.minimumWidth: 0
                    Layout.preferredWidth: issueHeader.compactLayout ? 0 : 150
                    Layout.fillWidth: issueHeader.compactLayout
                    text: qsTr("Scan location")
                    color: FluentTheme.textSecondary
                    font.family: FluentTheme.strongFontFamily
                    elide: Text.ElideRight
                }
                Text {
                    objectName: "directoryIssueHeaderReason"
                    Layout.minimumWidth: 0
                    Layout.preferredWidth: 0
                    Layout.fillWidth: true
                    text: qsTr("Problem")
                    color: FluentTheme.textSecondary
                    font.family: FluentTheme.strongFontFamily
                    elide: Text.ElideRight
                }
                Item {
                    visible: !issueHeader.compactLayout
                    Layout.preferredWidth: root.issueActionColumnWidth
                }
            }
        }

        Item {
            Layout.fillWidth: true
            Layout.minimumWidth: 0
            Layout.maximumWidth: Math.max(0, root.availableWidth)
            width: Math.max(0, root.availableWidth)
            Layout.fillHeight: true

            BusyIndicator {
                anchors.centerIn: parent
                running: root.controller.directoryIssueLoading
                visible: running
                Accessible.name: qsTr("Loading scan problems")
            }

            Column {
                anchors.centerIn: parent
                width: Math.min(parent.width - 48, 620)
                spacing: FluentTheme.space8
                visible: !root.controller.directoryIssueLoading
                         && (root.controller.directoryIssueError.length > 0
                             || root.controller.directoryIssuePageEnd
                                === root.controller.directoryIssuePageStart)

                Text {
                    width: parent.width
                    horizontalAlignment: Text.AlignHCenter
                    text: root.controller.directoryIssueError.length > 0
                          ? qsTr("Couldn't load scan problems")
                          : qsTr("No problems match these filters")
                    color: root.controller.directoryIssueError.length > 0
                           ? FluentTheme.danger : FluentTheme.textPrimary
                    font.family: FluentTheme.strongFontFamily
                    font.pixelSize: 16
                    wrapMode: Text.Wrap
                }
                Text {
                    width: parent.width
                    horizontalAlignment: Text.AlignHCenter
                    visible: root.controller.directoryIssueError.length > 0
                    text: root.controller.directoryIssueError
                    color: FluentTheme.textSecondary
                    wrapMode: Text.Wrap
                }
            }

            ListView {
                id: issuesList
                objectName: "directoryIssuesList"
                anchors.fill: parent
                clip: true
                spacing: FluentTheme.space8
                model: root.controller.directoryIssueModel
                visible: !root.controller.directoryIssueLoading
                         && root.controller.directoryIssueError.length === 0
                ScrollBar.vertical: FluentScrollBar {}

                delegate: Rectangle {
                    id: issueRow
                    required property var modelData
                    readonly property var issueId: modelData.id ?? 0
                    readonly property string path: modelData.path ?? ""
                    readonly property string scope: modelData.scope ?? ""
                    readonly property int sessionId: modelData.sessionId ?? 0
                    readonly property string categoryLabel: modelData.categoryLabel ?? ""
                    readonly property string reason: modelData.reason ?? ""
                    readonly property string firstSeen: modelData.firstSeen ?? ""
                    readonly property string lastSeen: modelData.lastSeen ?? ""
                    readonly property var occurrenceCount: modelData.occurrenceCount ?? 0
                    readonly property var retryCount: modelData.retryCount ?? 0
                    readonly property string lastRetry: modelData.lastRetry ?? ""
                    readonly property bool excluded: modelData.excluded ?? false
                    readonly property bool historical: modelData.historical === true
                    readonly property string statusLabel: modelData.statusLabel ?? ""
                    readonly property bool resolved: modelData.resolved === true
                            || statusLabel.toLowerCase() === "resolved"
                    readonly property bool retryable: !historical && (modelData.retryable === undefined
                            ? (modelData.retryAvailable === undefined
                               ? (!excluded && !resolved)
                               : modelData.retryAvailable === true)
                            : modelData.retryable === true)
                    readonly property bool restartable: !historical && (modelData.restartAvailable === true
                            || modelData.restartable === true)
                    readonly property string resolutionLabel: modelData.resolutionLabel
                            ?? (resolved ? statusLabel : "")
                    readonly property string resolutionTime: modelData.resolutionTimestamp
                            ?? modelData.resolvedAt ?? ""
                    readonly property string technicalReason: modelData.technicalReason
                            ?? modelData.nativeDetail
                            ?? modelData.failureDetail
                            ?? ((modelData.failureOperation || modelData.nativeErrorDomain
                                || modelData.nativeError)
                                ? qsTr("%1 · %2 · native %3")
                                  .arg(modelData.failureOperation || qsTr("Traversal"))
                                  .arg(modelData.nativeErrorDomain || qsTr("filesystem"))
                                  .arg(modelData.nativeError ?? qsTr("unknown"))
                                : "")
                    readonly property bool compactLayout: issueRow.width < 1000
                    readonly property real contentMargin: FluentTheme.space12

                    width: issuesList.width
                    implicitHeight: issueBody.implicitHeight + issueRow.contentMargin * 2
                    height: implicitHeight
                    color: FluentTheme.surfaceSecondary
                    border.width: 1
                    border.color: FluentTheme.stroke
                    radius: FluentTheme.controlRadius

                    GridLayout {
                        id: issueBody
                        objectName: "directoryIssueBody_" + issueRow.issueId
                        x: issueRow.contentMargin
                        y: issueRow.contentMargin
                        width: Math.max(0, issueRow.width - issueRow.contentMargin * 2)
                        columns: issueRow.compactLayout ? 1 : 4
                        columnSpacing: FluentTheme.space12
                        rowSpacing: FluentTheme.space12

                        // Every cell is top-aligned and every text is bounded
                        // by its own cell (elided or wrapped), so metadata can
                        // never paint underneath the action column.
                        ColumnLayout {
                            Layout.alignment: Qt.AlignTop
                            Layout.minimumWidth: 0
                            Layout.preferredWidth: issueRow.compactLayout ? 0 : 300
                            Layout.fillWidth: issueRow.compactLayout
                            Text {
                                Layout.fillWidth: true
                                Layout.minimumWidth: 0
                                text: issueRow.path
                                color: FluentTheme.textPrimary
                                font.family: FluentTheme.strongFontFamily
                                elide: Text.ElideMiddle
                                ToolTip.visible: pathHover.hovered
                                ToolTip.text: issueRow.path
                                HoverHandler { id: pathHover }
                            }
                            Text {
                                Layout.fillWidth: true
                                Layout.minimumWidth: 0
                                text: qsTr("Seen %1 time(s)").arg(
                                      root.controller.formatCountForUi(
                                          issueRow.occurrenceCount))
                                color: FluentTheme.textSecondary
                                elide: Text.ElideRight
                            }
                        }
                        ColumnLayout {
                            Layout.alignment: Qt.AlignTop
                            Layout.minimumWidth: 0
                            Layout.preferredWidth: issueRow.compactLayout ? 0 : 150
                            Layout.fillWidth: issueRow.compactLayout
                            Text {
                                Layout.fillWidth: true
                                Layout.minimumWidth: 0
                                text: issueRow.scope
                                color: FluentTheme.textPrimary
                                elide: Text.ElideMiddle
                            }
                            Text {
                                Layout.fillWidth: true
                                Layout.minimumWidth: 0
                                visible: root.showTechnicalDetails
                                text: qsTr("Session %1").arg(issueRow.sessionId)
                                color: FluentTheme.textSecondary
                                elide: Text.ElideRight
                            }
                        }
                        ColumnLayout {
                            objectName: "directoryIssueReasonColumn_" + issueRow.issueId
                            Layout.alignment: Qt.AlignTop
                            Layout.minimumWidth: 0
                            Layout.preferredWidth: 0
                            Layout.fillWidth: true
                            Text {
                                Layout.fillWidth: true
                                Layout.minimumWidth: 0
                                text: issueRow.categoryLabel + " · " + issueRow.statusLabel
                                color: issueRow.historical || issueRow.excluded || issueRow.resolved
                                       ? FluentTheme.textSecondary : FluentTheme.warning
                                font.family: FluentTheme.strongFontFamily
                                // Wrap: "Active, blocks the scan from finishing" must not lose its tail.
                                wrapMode: Text.Wrap
                            }
                            Text {
                                objectName: "directoryIssueHistoryGuidance_" + issueRow.issueId
                                Layout.fillWidth: true
                                Layout.minimumWidth: 0
                                visible: issueRow.historical
                                text: qsTr("Scan again to check this folder with your current settings.")
                                color: FluentTheme.textSecondary
                                wrapMode: Text.Wrap
                            }
                            Text {
                                Layout.fillWidth: true
                                Layout.minimumWidth: 0
                                text: issueRow.reason
                                color: FluentTheme.textPrimary
                                elide: Text.ElideRight
                                ToolTip.visible: reasonHover.hovered
                                ToolTip.text: issueRow.reason
                                HoverHandler { id: reasonHover }
                            }
                            Text {
                                Layout.fillWidth: true
                                Layout.minimumWidth: 0
                                visible: root.showTechnicalDetails
                                         && issueRow.technicalReason.length > 0
                                text: issueRow.technicalReason
                                color: FluentTheme.textSecondary
                                font.family: "Consolas"
                                font.pixelSize: 10
                                elide: Text.ElideRight
                                ToolTip.visible: technicalReasonHover.hovered
                                ToolTip.text: issueRow.technicalReason
                                HoverHandler { id: technicalReasonHover }
                            }
                            Text {
                                Layout.fillWidth: true
                                Layout.minimumWidth: 0
                                visible: issueRow.resolutionLabel.length > 0
                                text: issueRow.resolutionTime.length > 0
                                      ? qsTr("Resolution: %1 · %2")
                                        .arg(issueRow.resolutionLabel)
                                        .arg(issueRow.resolutionTime)
                                      : qsTr("Resolution: %1").arg(issueRow.resolutionLabel)
                                color: FluentTheme.textSecondary
                                elide: Text.ElideRight
                            }
                            // Timestamps wrap within the column rather than
                            // eliding so the full date and time stay readable.
                            Text {
                                Layout.fillWidth: true
                                Layout.minimumWidth: 0
                                visible: Number(issueRow.retryCount || 0) > 0
                                text: issueRow.lastRetry.length > 0
                                      ? qsTr("Retried %1 time(s) · Last try: %2")
                                        .arg(root.controller.formatCountForUi(issueRow.retryCount))
                                        .arg(issueRow.lastRetry)
                                      : qsTr("Retried %1 time(s)")
                                        .arg(root.controller.formatCountForUi(issueRow.retryCount))
                                color: FluentTheme.textSecondary
                                wrapMode: Text.Wrap
                                maximumLineCount: 2
                                elide: Text.ElideRight
                            }
                            Text {
                                Layout.fillWidth: true
                                Layout.minimumWidth: 0
                                text: qsTr("First seen %1 · Last seen %2")
                                      .arg(issueRow.firstSeen).arg(issueRow.lastSeen)
                                color: FluentTheme.textSecondary
                                font.pixelSize: 11
                                wrapMode: Text.Wrap
                                maximumLineCount: 2
                                elide: Text.ElideRight
                            }
                        }
                        // Equal cells in a grid keep action placement
                        // deterministic: the wide layout always shows two
                        // actions per line inside a fixed column, and the
                        // compact layout fits as many cells as the row allows.
                        // A Flow capped narrower than its buttons wrapped the
                        // last action on top of the reason column.
                        GridLayout {
                            id: actionRow
                            objectName: "directoryIssueActionRow_" + issueRow.issueId
                            readonly property int visibleActionCount:
                                3 + (issueRow.retryable ? 1 : 0) + (issueRow.restartable ? 1 : 0)
                            readonly property real cellWidth: Math.max(
                                0, (width - columnSpacing * (columns - 1)) / columns)
                            Layout.alignment: Qt.AlignTop
                            Layout.minimumWidth: 0
                            Layout.preferredWidth: issueRow.compactLayout
                                                   ? 0 : root.issueActionColumnWidth
                            Layout.maximumWidth: issueRow.compactLayout
                                                 ? issueBody.width : root.issueActionColumnWidth
                            Layout.fillWidth: issueRow.compactLayout
                            columns: issueRow.compactLayout
                                     ? Math.max(2, Math.min(
                                           visibleActionCount,
                                           Math.floor((issueBody.width + columnSpacing)
                                                      / (root.issueActionMinimumCellWidth
                                                         + columnSpacing))))
                                     : 2
                            columnSpacing: FluentTheme.space4
                            rowSpacing: FluentTheme.space4
                            FluentButton {
                                Layout.fillWidth: true
                                Layout.minimumWidth: 0
                                Layout.preferredWidth: actionRow.cellWidth
                                text: qsTr("Copy path")
                                kind: "subtle"
                                onClicked: root.controller.copyTextToClipboard(issueRow.path)
                            }
                            FluentButton {
                                Layout.fillWidth: true
                                Layout.minimumWidth: 0
                                Layout.preferredWidth: actionRow.cellWidth
                                text: qsTr("Open")
                                kind: "subtle"
                                onClicked: root.controller.openContainingFolder(issueRow.path)
                            }
                            FluentButton {
                                objectName: "retryDirectoryIssueButton"
                                Layout.fillWidth: true
                                Layout.minimumWidth: 0
                                Layout.preferredWidth: actionRow.cellWidth
                                visible: issueRow.retryable
                                enabled: root.controller.directoryIssueActionsAllowed
                                         && !root.retryInProgress
                                         && !root.controller.directoryIssueLoading
                                text: qsTr("Retry")
                                accessibleDescription: qsTr("Check this folder again. If it can be read, it is included in the next scan; if it no longer exists, the problem is removed")
                                onClicked: root.retryIssue(issueRow.issueId, issueRow.path)
                            }
                            FluentButton {
                                objectName: "restartDirectoryIssueLocationButton"
                                Layout.fillWidth: true
                                Layout.minimumWidth: 0
                                Layout.preferredWidth: actionRow.cellWidth
                                visible: issueRow.restartable
                                enabled: root.controller.directoryIssueActionsAllowed
                                         && !root.retryInProgress
                                         && !root.controller.directoryIssueLoading
                                text: qsTr("Restart location")
                                accessibleDescription: qsTr("Scan this whole location again from the start on the next scan")
                                onClicked: root.restartIssueLocation(issueRow.issueId)
                            }
                            FluentButton {
                                Layout.fillWidth: true
                                Layout.minimumWidth: 0
                                Layout.preferredWidth: actionRow.cellWidth
                                text: qsTr("Skip folder")
                                enabled: !issueRow.excluded
                                         && root.controller.directoryIssueActionsAllowed
                                         && !root.controller.directoryIssueExclusionPreviewLoading
                                accessibleDescription: qsTr("Skip this folder in future scans; you can review the change before confirming")
                                onClicked: root.controller.requestDirectoryIssueExclusionPreview(
                                               issueRow.issueId, issueRow.path)
                            }
                        }
                    }
                }
            }
        }

        Text {
            objectName: "directoryIssueExclusionErrorText"
            Layout.fillWidth: true
            visible: root.controller.directoryIssueExclusionPreviewError.length > 0
            text: root.controller.directoryIssueExclusionPreviewError
            color: FluentTheme.danger
            wrapMode: Text.Wrap
        }
        Text {
            objectName: "directoryIssueRetryErrorText"
            Layout.fillWidth: true
            visible: root.retryError.length > 0
            text: root.retryError
            color: FluentTheme.danger
            wrapMode: Text.Wrap
        }
    }
}
