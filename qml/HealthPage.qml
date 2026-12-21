pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

Item {
    id: page

    required property var controller
    property real bottomClearance: 0
    property string lastScanTitle: ""
    property string lastScanSummary: ""
    property string lastScanFailure: ""
    property bool scanDetailsAvailable: false

    signal openScanIssuesRequested()
    signal openCacheHealthRequested()
    signal openScanDetailsRequested()
    signal openTrashRecoveryRequested()

    objectName: "healthPage"

    readonly property int activeIssueCount: Number(page.controller.directoryIssueActiveCount || 0)
    readonly property int historyIssueCount: Number(page.controller.directoryIssueHistoryCount || 0)
    readonly property bool cacheNeedsAttention:
        Number(page.controller.cacheHealthUnavailableCount || 0) > 0
        || Number(page.controller.cacheHealthUnresolvedCount || 0) > 0
    readonly property int unresolvedTrashCount: Number(page.controller.unresolvedTrashHistoryCount || 0)

    component HealthCard: FluentSurface {
        id: card

        required property string iconGlyph
        required property string titleText
        required property string badgeText
        required property string badgeTone
        required property string summaryText
        required property string actionText
        required property string actionButtonName
        required property string actionDescription
        property string actionKind: "standard"
        property bool highlightedWarning: false

        signal actionClicked()

        Layout.fillWidth: true
        Layout.fillHeight: true
        Layout.minimumWidth: 0
        implicitHeight: cardColumn.implicitHeight + FluentTheme.space16 * 2
        color: card.highlightedWarning
               ? FluentTheme.withAlpha(FluentTheme.warning, FluentTheme.darkMode ? 0.14 : 0.10)
               : FluentTheme.surface
        border.color: card.highlightedWarning
                      ? FluentTheme.withAlpha(FluentTheme.warning, 0.65)
                      : FluentTheme.stroke

        ColumnLayout {
            id: cardColumn
            anchors.fill: parent
            anchors.margins: FluentTheme.space16
            spacing: FluentTheme.space12

            RowLayout {
                Layout.fillWidth: true
                spacing: FluentTheme.space8

                FluentIcon {
                    glyph: card.iconGlyph
                    size: 18
                    color: card.badgeTone === "danger" || card.badgeTone === "error"
                           ? FluentTheme.danger
                           : card.badgeTone === "warning"
                             ? FluentTheme.warning
                             : card.badgeTone === "success"
                               ? FluentTheme.success
                               : FluentTheme.accent
                }

                Text {
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    text: card.titleText
                    color: FluentTheme.textPrimary
                    font.family: FluentTheme.strongFontFamily
                    font.pixelSize: 15
                    wrapMode: Text.Wrap
                    Accessible.role: Accessible.Heading
                    Accessible.name: text
                }

                StatusBadge {
                    text: card.badgeText
                    tone: card.badgeTone
                }
            }

            Text {
                Layout.fillWidth: true
                Layout.minimumWidth: 0
                Layout.fillHeight: true
                text: card.summaryText
                color: FluentTheme.textSecondary
                font.family: FluentTheme.fontFamily
                font.pixelSize: FluentTheme.fontCaption
                wrapMode: Text.Wrap
            }

            RowLayout {
                Layout.fillWidth: true

                FluentButton {
                    objectName: card.actionButtonName
                    text: card.actionText
                    kind: card.actionKind
                    accessibleDescription: card.actionDescription
                    onClicked: card.actionClicked()
                }

                Item { Layout.fillWidth: true }
            }
        }
    }

    Flickable {
        id: healthFlickable
        objectName: "healthFlickable"
        anchors.fill: parent
        clip: true
        contentWidth: width
        contentHeight: healthContent.implicitHeight + FluentTheme.space24 * 2
        bottomMargin: page.bottomClearance
        boundsBehavior: Flickable.StopAtBounds

        ScrollBar.vertical: FluentScrollBar { policy: ScrollBar.AsNeeded }

        ColumnLayout {
            id: healthContent
            x: Math.max(FluentTheme.space24, Math.round((healthFlickable.width - width) / 2))
            y: FluentTheme.space24
            width: Math.min(960, Math.max(320, healthFlickable.width - FluentTheme.space24 * 2))
            spacing: FluentTheme.space16

            SectionHeader {
                Layout.fillWidth: true
                title: qsTr("Health & diagnostics")
                subtitle: qsTr("Review scan problems, verify saved results, inspect scan diagnostics, and resolve Recycle Bin recovery items.")
            }

            GridLayout {
                Layout.fillWidth: true
                columns: healthContent.width >= 680 ? 2 : 1
                columnSpacing: FluentTheme.space16
                rowSpacing: FluentTheme.space16

                HealthCard {
                    objectName: "healthIssuesCard"
                    iconGlyph: page.activeIssueCount > 0
                               ? FluentTheme.glyphWarning : FluentTheme.glyphCompleted
                    titleText: qsTr("Scan problems & access issues")
                    badgeText: page.activeIssueCount > 0
                               ? qsTr("%1 active").arg(page.controller.formatCountForUi(page.activeIssueCount))
                               : qsTr("Healthy")
                    badgeTone: page.activeIssueCount > 0 ? "warning" : "success"
                    summaryText: page.activeIssueCount > 0
                                 ? qsTr("%1 folder or file problem(s) prevented full scanning (%2 recorded in history). Review to retry or skip.")
                                   .arg(page.controller.formatCountForUi(page.activeIssueCount))
                                   .arg(page.controller.formatCountForUi(page.historyIssueCount))
                                 : qsTr("No active folder access problems. Previously resolved items remain available in history.")
                    actionText: qsTr("Review problems…")
                    actionButtonName: "healthOpenIssuesButton"
                    actionKind: page.activeIssueCount > 0 ? "primary" : "standard"
                    actionDescription: qsTr("See files and folders that couldn't be checked")
                    highlightedWarning: page.activeIssueCount > 0
                    onActionClicked: page.openScanIssuesRequested()
                }

                HealthCard {
                    objectName: "healthCacheCard"
                    iconGlyph: FluentTheme.glyphHealth
                    titleText: qsTr("Saved results & cache verification")
                    badgeText: page.controller.cacheHealthVerificationInProgress
                               ? qsTr("Checking")
                               : page.cacheNeedsAttention
                                 ? qsTr("Needs attention")
                                 : qsTr("Healthy")
                    badgeTone: page.controller.cacheHealthVerificationInProgress
                               ? "info"
                               : page.cacheNeedsAttention ? "warning" : "success"
                    summaryText: {
                        if (page.controller.cacheHealthVerificationInProgress)
                            return qsTr("Checking saved results (%1 checked so far).")
                                   .arg(page.controller.formatCountForUi(
                                            Number(page.controller.cacheVerificationChecked
                                                   || page.controller.cacheHealthCheckedThisRun || 0)))
                        if (page.cacheNeedsAttention)
                            return qsTr("%1 unavailable · %2 unresolved saved result entries need verification.")
                                   .arg(page.controller.formatCountForUi(
                                            Number(page.controller.cacheHealthUnavailableCount || 0)))
                                   .arg(page.controller.formatCountForUi(
                                            Number(page.controller.cacheHealthUnresolvedCount || 0)))
                        if (String(page.controller.cacheHealthStatus || "").length > 0)
                            return String(page.controller.cacheHealthStatus)
                        return qsTr("Verify that saved duplicate results still match files on disk and inspect cache storage.")
                    }
                    actionText: qsTr("Check saved results…")
                    actionButtonName: "healthOpenCacheButton"
                    actionKind: page.cacheNeedsAttention ? "primary" : "standard"
                    actionDescription: qsTr("Make sure saved results are still up to date")
                    highlightedWarning: page.cacheNeedsAttention
                    onActionClicked: page.openCacheHealthRequested()
                }

                HealthCard {
                    objectName: "healthScanDetailsCard"
                    iconGlyph: FluentTheme.glyphDiagnostic
                    titleText: qsTr("Last scan details & diagnostics")
                    badgeText: page.lastScanFailure.length > 0
                               ? qsTr("Failed")
                               : page.controller.scanning
                                 ? qsTr("Scanning")
                                 : page.scanDetailsAvailable
                                   ? qsTr("Available")
                                   : qsTr("Ready")
                    badgeTone: page.lastScanFailure.length > 0
                               ? "danger"
                               : page.controller.scanning
                                 ? "info"
                                 : "neutral"
                    summaryText: {
                        if (page.lastScanFailure.length > 0)
                            return page.lastScanFailure
                        if (page.lastScanSummary.length > 0)
                            return page.lastScanSummary
                        if (String(page.controller.lastScanCommitSummary || "").length > 0)
                            return String(page.controller.lastScanCommitSummary)
                        return qsTr("Inspect pipeline throughput, per-volume progress, and technical diagnostics from the current or most recent scan.")
                    }
                    actionText: qsTr("View scan details…")
                    actionButtonName: "healthOpenScanDetailsButton"
                    actionKind: page.lastScanFailure.length > 0 ? "primary" : "standard"
                    actionDescription: qsTr("Show scan progress and technical diagnostics")
                    highlightedWarning: page.lastScanFailure.length > 0
                    onActionClicked: page.openScanDetailsRequested()
                }

                HealthCard {
                    objectName: "healthTrashRecoveryCard"
                    iconGlyph: page.unresolvedTrashCount > 0
                               ? FluentTheme.glyphWarning : FluentTheme.glyphHistory
                    titleText: qsTr("Cleanup recovery")
                    badgeText: page.unresolvedTrashCount > 0
                               ? qsTr("%1 unresolved")
                                 .arg(page.controller.formatCountForUi(page.unresolvedTrashCount))
                               : qsTr("Healthy")
                    badgeTone: page.unresolvedTrashCount > 0 ? "warning" : "success"
                    summaryText: page.unresolvedTrashCount > 0
                                 ? qsTr("%1 file(s) sent to the Recycle Bin earlier had an interrupted status. Review and re-check before continuing cleanup.")
                                   .arg(page.controller.formatCountForUi(page.unresolvedTrashCount))
                                 : qsTr("No interrupted Recycle Bin operations need attention.")
                    actionText: qsTr("Review cleanup history…")
                    actionButtonName: "healthOpenTrashRecoveryButton"
                    actionKind: page.unresolvedTrashCount > 0 ? "primary" : "standard"
                    actionDescription: qsTr("Review interrupted Recycle Bin history")
                    highlightedWarning: page.unresolvedTrashCount > 0
                    onActionClicked: page.openTrashRecoveryRequested()
                }
            }
        }
    }
}
