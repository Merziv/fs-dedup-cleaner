pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import QtQuick.Shapes

Item {
    id: page

    required property var controller
    property real bottomClearance: 0

    signal navigateToReviewRequested()
    signal navigateToLocationsRequested()
    signal startScanRequested()
    signal openScanDetailsRequested()

    objectName: "overviewPage"

    readonly property var metrics:
        page.controller && page.controller.overviewMetrics
        ? page.controller.overviewMetrics : ({})
    readonly property bool metricsValid: Boolean(page.metrics.valid)
    readonly property real totalGroupCount: Math.max(
        0,
        Number(page.metricsValid && page.metrics.totalGroupCount !== undefined
               ? page.metrics.totalGroupCount
               : page.controller.duplicateGroupTotalCount) || 0)
    readonly property real totalReclaimableBytes:
        Math.max(0, Number(page.metrics.totalReclaimableBytes || 0))
    readonly property real photoGroupCount:
        Math.max(0, Number(page.metrics.photoGroupCount || 0))
    readonly property real photoReclaimableBytes:
        Math.max(0, Number(page.metrics.photoReclaimableBytes || 0))
    readonly property real videoGroupCount:
        Math.max(0, Number(page.metrics.videoGroupCount || 0))
    readonly property real videoReclaimableBytes:
        Math.max(0, Number(page.metrics.videoReclaimableBytes || 0))
    readonly property real highCopyGroupCount:
        Math.max(0, Number(page.metrics.highCopyGroupCount || 0))
    readonly property real highCopyReclaimableBytes:
        Math.max(0, Number(page.metrics.highCopyReclaimableBytes || 0))

    readonly property bool hasDuplicateResults: page.totalGroupCount > 0

    readonly property real checkedFileCount: {
        const displayChecked = Number(page.controller.scanDisplayChecked !== undefined
                                      ? page.controller.scanDisplayChecked : -1)
        if (isFinite(displayChecked) && displayChecked > 0)
            return displayChecked
        const checked = Number(page.controller.scanChecked !== undefined
                               ? page.controller.scanChecked : -1)
        if (isFinite(checked) && checked > 0)
            return checked
        return Math.max(0, Number(page.controller.scanProcessed || 0) || 0)
    }

    readonly property bool cleanZeroDuplicateCompletion:
        !page.hasDuplicateResults
        && !page.controller.scanning
        && Number(page.controller.scanPhase || 0) === 0
        && Number(page.controller.scanTerminationReason || 0) === 1
        && (page.checkedFileCount > 0
            || String(page.controller.lastScanCommitSummary || "").length > 0)

    readonly property bool canStartScan:
        page.controller.canRequestScanStart !== undefined
        ? Boolean(page.controller.canRequestScanStart)
        : !page.controller.scanning
          && !page.controller.trashOperationInProgress
          && Number(page.controller.scanPhase || 0) === 0
          && !page.controller.scanIndexResetRequired
          && !page.controller.scanIndexResetInProgress
          && page.controller.enabledScopes.length > 0

    readonly property bool manualVerificationBusy:
        Number(page.controller.cacheVerificationState || 0) >= 1
        && Number(page.controller.cacheVerificationState || 0) <= 5

    readonly property bool scanOptionsEditable:
        !page.controller.scanning
        && !page.manualVerificationBusy
        && Number(page.controller.scanPhase || 0) === 0
        && !page.controller.scanIndexResetRequired
        && !page.controller.scanIndexResetInProgress

    readonly property bool canResumeReview:
        String(page.controller.selectedGroupKey || "").length > 0
        || Number(page.controller.markedForTrashCount || 0) > 0

    // Donut geometry values derived directly from overviewMetrics.
    readonly property real mediaBytesTotal:
        page.videoReclaimableBytes + page.photoReclaimableBytes
    readonly property bool hasMediaBytes:
        page.metricsValid && page.mediaBytesTotal > 0
    readonly property real videoFraction:
        page.hasMediaBytes
        ? Math.max(0, Math.min(1, page.videoReclaimableBytes / page.mediaBytesTotal))
        : 0
    readonly property int videoPercent:
        page.hasMediaBytes ? Math.round(page.videoFraction * 100) : 0
    readonly property int photoPercent:
        page.hasMediaBytes ? Math.max(0, 100 - page.videoPercent) : 0
    readonly property bool bothMediaSlicesPresent:
        page.hasMediaBytes
        && page.videoReclaimableBytes > 0
        && page.photoReclaimableBytes > 0
    readonly property real videoRawSweep:
        page.bothMediaSlicesPresent
        ? Math.max(8, Math.min(352, page.videoFraction * 360))
        : (page.hasMediaBytes && page.videoReclaimableBytes > 0 ? 360 : 0)
    readonly property real videoSweepAngle:
        page.bothMediaSlicesPresent
        ? Math.max(4, page.videoRawSweep - 2)
        : page.videoRawSweep
    readonly property real photoStartOffset:
        page.bothMediaSlicesPresent ? page.videoRawSweep : 0
    readonly property real photoSweepAngle:
        page.bothMediaSlicesPresent
        ? Math.max(4, 360 - page.videoRawSweep - 2)
        : (page.hasMediaBytes && page.photoReclaimableBytes > 0 ? 360 : 0)

    function normalizedRootKey(locator) {
        const normalized = String(locator || "").trim().replace(/\\/g, "/")
        if (normalized.length >= 2 && normalized.charAt(1) === ":")
            return normalized.charAt(0).toUpperCase() + ":/"
        if (normalized.indexOf("//") === 0) {
            let parts = normalized.slice(2).split("/").filter(function(segment) {
                return segment.length > 0
            })
            if (parts.length >= 2 && parts[0] === "?"
                    && parts[1].toLowerCase() === "unc") {
                parts = parts.slice(2)
            }
            if (parts.length >= 2)
                return ("//" + parts[0] + "/" + parts[1] + "/").toLowerCase()
        }
        return normalized.toLowerCase()
    }

    function formatGroupCount(count) {
        const numeric = Math.max(0, Number(count || 0))
        return numeric === 1
                ? qsTr("1 group")
                : qsTr("%1 groups").arg(page.controller.formatCountForUi(numeric))
    }

    function formatQuickStartStats(groupCount, reclaimableBytes) {
        if (!page.metricsValid)
            return qsTr("Calculating…")
        return qsTr("%1 · %2 reclaimable")
                .arg(page.formatGroupCount(groupCount))
                .arg(page.controller.formatBytesForUi(reclaimableBytes))
    }

    function openFilteredReview(mediaModeValue, minCopiesValue, sortModeValue) {
        if (page.controller.groupSearchQuery !== undefined
                && String(page.controller.groupSearchQuery).length > 0) {
            page.controller.groupSearchQuery = ""
        }
        if (page.controller.mediaMode !== mediaModeValue)
            page.controller.mediaMode = mediaModeValue
        if (page.controller.minimumDuplicateCopies !== minCopiesValue)
            page.controller.minimumDuplicateCopies = minCopiesValue
        if (page.controller.groupSort !== sortModeValue)
            page.controller.groupSort = sortModeValue
        page.navigateToReviewRequested()
    }

    readonly property var driveRows: {
        var seen = {}
        var rows = []
        const scopes = page.controller && page.controller.scopes
                ? page.controller.scopes : []
        const storageMap = page.controller && page.controller.scopeStorageInfo
                ? page.controller.scopeStorageInfo : ({})
        for (let i = 0; i < scopes.length; ++i) {
            const raw = String(scopes[i] || "")
            const rootKey = page.normalizedRootKey(raw)
            if (rootKey.length === 0 || seen[rootKey])
                continue
            seen[rootKey] = true
            const entry = storageMap[rootKey] !== undefined ? storageMap[rootKey] : null
            rows.push({
                rootKey: rootKey,
                displayPath: rootKey.replace(/\/$/, ""),
                entry: entry
            })
        }
        const storageKeys = Object.keys(storageMap)
        for (let j = 0; j < storageKeys.length; ++j) {
            const key = storageKeys[j]
            if (seen[key])
                continue
            seen[key] = true
            rows.push({
                rootKey: key,
                displayPath: key.replace(/\/$/, ""),
                entry: storageMap[key]
            })
        }
        return rows
    }

    component QuickStartCard: AbstractButton {
        id: qsCard

        required property string iconGlyph
        required property color iconAccentColor
        required property string titleText
        required property string statsText
        required property string statsObjectName
        required property string descriptionText
        required property string accessibleDescriptionText

        Layout.fillWidth: true
        Layout.fillHeight: true
        Layout.minimumWidth: 0
        implicitHeight: qsCardRow.implicitHeight + FluentTheme.space16 * 2
        hoverEnabled: true
        focusPolicy: Qt.StrongFocus
        padding: 0

        Accessible.role: Accessible.Button
        Accessible.name: qsTr("%1. %2").arg(qsCard.titleText).arg(qsCard.statsText)
        Accessible.description: qsCard.accessibleDescriptionText

        background: FluentSurface {
            interactive: true
            color: qsCard.down
                   ? FluentTheme.surfacePressed
                   : qsCard.hovered
                     ? FluentTheme.surfaceHover
                     : FluentTheme.surface
            border.width: qsCard.visualFocus ? 2 : 1
            border.color: qsCard.visualFocus
                          ? FluentTheme.accent
                          : qsCard.hovered
                            ? FluentTheme.strokeStrong
                            : FluentTheme.stroke
        }

        contentItem: RowLayout {
            id: qsCardRow
            anchors.fill: parent
            anchors.margins: FluentTheme.space16
            spacing: FluentTheme.space12

            Rectangle {
                Layout.preferredWidth: 40
                Layout.preferredHeight: 40
                Layout.alignment: Qt.AlignTop
                radius: FluentTheme.surfaceRadius
                color: FluentTheme.withAlpha(qsCard.iconAccentColor,
                                             FluentTheme.darkMode ? 0.18 : 0.12)
                border.width: 1
                border.color: FluentTheme.withAlpha(qsCard.iconAccentColor, 0.30)

                FluentIcon {
                    anchors.centerIn: parent
                    glyph: qsCard.iconGlyph
                    size: 18
                    color: qsCard.iconAccentColor
                }
            }

            ColumnLayout {
                Layout.fillWidth: true
                Layout.minimumWidth: 0
                spacing: 3

                Text {
                    Layout.fillWidth: true
                    text: qsCard.titleText
                    color: FluentTheme.textPrimary
                    font.family: FluentTheme.strongFontFamily
                    font.pixelSize: FluentTheme.fontBody
                    wrapMode: Text.Wrap
                }

                Text {
                    objectName: qsCard.statsObjectName
                    Layout.fillWidth: true
                    text: qsCard.statsText
                    color: qsCard.iconAccentColor
                    font.family: FluentTheme.strongFontFamily
                    font.pixelSize: FluentTheme.fontCaption
                    font.features: FluentTheme.fontFeaturesTabular
                    wrapMode: Text.Wrap
                }

                Text {
                    Layout.fillWidth: true
                    text: qsCard.descriptionText
                    color: FluentTheme.textSecondary
                    font.family: FluentTheme.fontFamily
                    font.pixelSize: FluentTheme.fontCaption
                    wrapMode: Text.Wrap
                }
            }

            FluentIcon {
                Layout.alignment: Qt.AlignVCenter
                glyph: FluentTheme.glyphChevronRightSmall
                size: 12
                color: qsCard.hovered ? FluentTheme.textPrimary : FluentTheme.textTertiary
            }
        }
    }

    Flickable {
        id: overviewFlickable
        objectName: "overviewFlickable"
        anchors.fill: parent
        clip: true
        contentWidth: width
        contentHeight: overviewContent.implicitHeight + FluentTheme.space24 * 2
        bottomMargin: page.bottomClearance
        boundsBehavior: Flickable.StopAtBounds

        ScrollBar.vertical: FluentScrollBar { policy: ScrollBar.AsNeeded }

        ColumnLayout {
            id: overviewContent
            x: Math.max(FluentTheme.space24, Math.round((overviewFlickable.width - width) / 2))
            y: FluentTheme.space24
            width: Math.min(1040, Math.max(320, overviewFlickable.width - FluentTheme.space24 * 2))
            spacing: FluentTheme.space16

            // Page heading row
            RowLayout {
                Layout.fillWidth: true
                spacing: FluentTheme.space12

                SectionHeader {
                    Layout.fillWidth: true
                    title: qsTr("Overview")
                    subtitle: page.hasDuplicateResults
                              ? (page.controller.enabledScopes.length === 1
                                 ? qsTr("1 scan location active")
                                 : qsTr("%1 scan locations active")
                                   .arg(page.controller.formatCountForUi(
                                            page.controller.enabledScopes.length)))
                              : qsTr("Review reclaimable space, quick cleanup starting points, and drive storage health.")
                }

                FluentButton {
                    id: overviewHeaderResumeButton
                    objectName: "overviewResumeReviewButton"
                    visible: page.hasDuplicateResults && page.canResumeReview
                    kind: "subtle"
                    iconGlyph: FluentTheme.glyphHistory
                    text: qsTr("Resume last review")
                    accessibleDescription: qsTr("Return to your current duplicate group or marked files in Review")
                    onClicked: page.navigateToReviewRequested()
                }
            }

            // 1A. Empty-state onboarding or clean 0-duplicate completion card.
            FluentSurface {
                id: overviewOnboardingCard
                objectName: "overviewOnboardingCard"
                visible: !page.hasDuplicateResults
                Layout.fillWidth: true
                implicitHeight: onboardingColumn.implicitHeight + FluentTheme.space24 * 2

                ColumnLayout {
                    id: onboardingColumn
                    anchors.fill: parent
                    anchors.margins: FluentTheme.space24
                    spacing: FluentTheme.space16

                    // Positive 0-duplicate completion state after a clean scan.
                    RowLayout {
                        id: overviewZeroDuplicatesSummary
                        objectName: "overviewZeroDuplicatesSummary"
                        visible: page.cleanZeroDuplicateCompletion
                        Layout.fillWidth: true
                        spacing: FluentTheme.space12

                        Rectangle {
                            Layout.preferredWidth: 44
                            Layout.preferredHeight: 44
                            Layout.alignment: Qt.AlignTop
                            radius: 22
                            color: FluentTheme.successBackground

                            FluentIcon {
                                anchors.centerIn: parent
                                glyph: FluentTheme.glyphCompleted
                                size: 22
                                color: FluentTheme.success
                                visible: overviewZeroDuplicatesSummary.visible
                                Accessible.ignored: !visible
                                Accessible.role: Accessible.StaticText
                                Accessible.name: qsTr("Scan complete with no duplicates")
                            }
                        }

                        ColumnLayout {
                            Layout.fillWidth: true
                            Layout.minimumWidth: 0
                            spacing: FluentTheme.space4

                            Text {
                                Layout.fillWidth: true
                                text: qsTr("No duplicates found")
                                color: FluentTheme.textPrimary
                                font.family: FluentTheme.strongFontFamily
                                font.pixelSize: FluentTheme.fontSubtitle
                                wrapMode: Text.Wrap
                                Accessible.role: Accessible.Heading
                                Accessible.name: text
                            }

                            Text {
                                Layout.fillWidth: true
                                text: {
                                    if (page.checkedFileCount > 0) {
                                        return qsTr("%1 file(s) checked across your selected locations with no duplicate photos or videos found.")
                                                .arg(page.controller.formatCountForUi(page.checkedFileCount))
                                    }
                                    if (String(page.controller.lastScanCommitSummary || "").length > 0)
                                        return String(page.controller.lastScanCommitSummary)
                                    return qsTr("Your last scan finished cleanly with no duplicate files found.")
                                }
                                color: FluentTheme.textSecondary
                                font.family: FluentTheme.fontFamily
                                font.pixelSize: FluentTheme.fontBody
                                font.features: FluentTheme.fontFeaturesTabular
                                wrapMode: Text.Wrap
                            }

                            RowLayout {
                                Layout.topMargin: FluentTheme.space8
                                spacing: FluentTheme.space8

                                FluentButton {
                                    text: qsTr("Start scan")
                                    iconGlyph: FluentTheme.glyphPlay
                                    kind: "primary"
                                    enabled: page.canStartScan
                                    accessibleDescription: qsTr("Run a new duplicate scan")
                                    onClicked: page.startScanRequested()
                                }

                                FluentButton {
                                    text: qsTr("View scan details")
                                    iconGlyph: FluentTheme.glyphDiagnostic
                                    kind: "standard"
                                    accessibleDescription: qsTr("Inspect details from the last scan")
                                    onClicked: page.openScanDetailsRequested()
                                }

                                FluentButton {
                                    text: qsTr("Manage locations")
                                    kind: "subtle"
                                    accessibleDescription: qsTr("Open Locations to configure drives and folders")
                                    onClicked: page.navigateToLocationsRequested()
                                }
                            }
                        }
                    }

                    // 2-step first-run onboarding when no duplicates exist yet.
                    ColumnLayout {
                        visible: !page.cleanZeroDuplicateCompletion
                        Layout.fillWidth: true
                        spacing: FluentTheme.space16

                        ColumnLayout {
                            Layout.fillWidth: true
                            spacing: FluentTheme.space4

                            Text {
                                Layout.fillWidth: true
                                text: qsTr("Get started with duplicate cleanup")
                                color: FluentTheme.textPrimary
                                font.family: FluentTheme.strongFontFamily
                                font.pixelSize: FluentTheme.fontSubtitle
                                wrapMode: Text.Wrap
                                Accessible.role: Accessible.Heading
                                Accessible.name: text
                            }

                            Text {
                                Layout.fillWidth: true
                                text: qsTr("Check your scan locations, then run a scan to discover exact duplicate photos and videos.")
                                color: FluentTheme.textSecondary
                                font.family: FluentTheme.fontFamily
                                font.pixelSize: FluentTheme.fontBody
                                wrapMode: Text.Wrap
                            }
                        }

                        GridLayout {
                            Layout.fillWidth: true
                            columns: overviewContent.width >= 720 ? 2 : 1
                            columnSpacing: FluentTheme.space16
                            rowSpacing: FluentTheme.space12

                            // Step 1: Check scan locations
                            Rectangle {
                                Layout.fillWidth: true
                                Layout.fillHeight: true
                                implicitHeight: step1Column.implicitHeight + FluentTheme.space16 * 2
                                radius: FluentTheme.surfaceRadius
                                color: FluentTheme.surfaceSecondary
                                border.width: 1
                                border.color: FluentTheme.stroke

                                ColumnLayout {
                                    id: step1Column
                                    anchors.fill: parent
                                    anchors.margins: FluentTheme.space16
                                    spacing: FluentTheme.space8

                                    StatusBadge {
                                        text: qsTr("Step 1")
                                        tone: "info"
                                    }

                                    Text {
                                        Layout.fillWidth: true
                                        text: qsTr("Check scan locations")
                                        color: FluentTheme.textPrimary
                                        font.family: FluentTheme.strongFontFamily
                                        font.pixelSize: 15
                                        wrapMode: Text.Wrap
                                    }

                                    Text {
                                        Layout.fillWidth: true
                                        Layout.fillHeight: true
                                        text: page.controller.enabledScopes.length > 0
                                              ? qsTr("%1 of %2 configured location(s) enabled for scanning.")
                                                .arg(page.controller.formatCountForUi(
                                                         page.controller.enabledScopes.length))
                                                .arg(page.controller.formatCountForUi(
                                                         page.controller.scopes.length))
                                              : qsTr("No folders or drives are enabled yet. Add a location to begin scanning.")
                                        color: FluentTheme.textSecondary
                                        font.family: FluentTheme.fontFamily
                                        font.pixelSize: FluentTheme.fontCaption
                                        wrapMode: Text.Wrap
                                    }

                                    RowLayout {
                                        Layout.fillWidth: true

                                        FluentButton {
                                            objectName: "overviewOnboardingLocationsButton"
                                            iconGlyph: FluentTheme.glyphHardDrive
                                            text: qsTr("Manage locations")
                                            kind: "standard"
                                            accessibleDescription: qsTr("Choose drives, folders, and skipped folders to scan")
                                            onClicked: page.navigateToLocationsRequested()
                                        }

                                        Item { Layout.fillWidth: true }
                                    }
                                }
                            }

                            // Step 2: Scan for duplicates + Cleanup mode toggle
                            Rectangle {
                                Layout.fillWidth: true
                                Layout.fillHeight: true
                                implicitHeight: step2Column.implicitHeight + FluentTheme.space16 * 2
                                radius: FluentTheme.surfaceRadius
                                color: FluentTheme.surfaceSecondary
                                border.width: 1
                                border.color: FluentTheme.stroke

                                ColumnLayout {
                                    id: step2Column
                                    anchors.fill: parent
                                    anchors.margins: FluentTheme.space16
                                    spacing: FluentTheme.space8

                                    StatusBadge {
                                        text: qsTr("Step 2")
                                        tone: "info"
                                    }

                                    Text {
                                        Layout.fillWidth: true
                                        text: qsTr("Scan for duplicates")
                                        color: FluentTheme.textPrimary
                                        font.family: FluentTheme.strongFontFamily
                                        font.pixelSize: 15
                                        wrapMode: Text.Wrap
                                    }

                                    CheckBox {
                                        id: overviewCleanupModeToggle
                                        objectName: "overviewCleanupModeToggle"
                                        Layout.fillWidth: true
                                        leftPadding: 0
                                        text: qsTr("Prioritize largest files first (Cleanup mode)")
                                        font.family: FluentTheme.fontFamily
                                        font.pixelSize: FluentTheme.fontCaption
                                        enabled: page.scanOptionsEditable
                                        Accessible.role: Accessible.CheckBox
                                        Accessible.checkable: true
                                        Accessible.checked: checked
                                        Accessible.name: qsTr("Prioritize largest files first")
                                        Accessible.description: enabled
                                                                ? qsTr("Check large videos and photos first (Cleanup mode) so big savings appear early.")
                                                                : qsTr("Can't be changed during a scan.")

                                        function requestCleanupMode(requested) {
                                            if (!enabled || !page.controller)
                                                return
                                            page.controller.cleanupModeEnabled = requested
                                            Qt.callLater(function() {
                                                if (!overviewCleanupModeToggle || !page.controller)
                                                    return
                                                overviewCleanupModeToggle.checked = Qt.binding(function() {
                                                    return Boolean(page.controller && page.controller.cleanupModeEnabled)
                                                })
                                            })
                                        }

                                        onToggled: requestCleanupMode(checked)
                                        Keys.onReturnPressed: function(event) {
                                            requestCleanupMode(!checked)
                                            event.accepted = true
                                        }
                                        Keys.onEnterPressed: function(event) {
                                            requestCleanupMode(!checked)
                                            event.accepted = true
                                        }
                                    }

                                    Binding {
                                        target: overviewCleanupModeToggle
                                        property: "checked"
                                        value: Boolean(page.controller && page.controller.cleanupModeEnabled)
                                    }

                                    RowLayout {
                                        Layout.fillWidth: true
                                        Layout.topMargin: FluentTheme.space4

                                        FluentButton {
                                            objectName: "overviewOnboardingStartScanButton"
                                            iconGlyph: FluentTheme.glyphPlay
                                            text: qsTr("Start scan")
                                            kind: "primary"
                                            enabled: page.canStartScan
                                            accessibleDescription: page.controller.enabledScopes.length === 0
                                                                   ? qsTr("Enable at least one scan location first")
                                                                   : qsTr("Scan your enabled locations for duplicates")
                                            onClicked: page.startScanRequested()
                                        }

                                        Item { Layout.fillWidth: true }
                                    }
                                }
                            }
                        }
                    }
                }
            }

            // 1B. Populated Hero Reclaimable Card + QtQuick.Shapes Donut.
            FluentSurface {
                id: overviewHeroCard
                objectName: "overviewHeroCard"
                visible: page.hasDuplicateResults
                Layout.fillWidth: true
                implicitHeight: heroLayout.implicitHeight + FluentTheme.space24 * 2

                RowLayout {
                    id: heroLayout
                    anchors.fill: parent
                    anchors.margins: FluentTheme.space24
                    spacing: FluentTheme.space24

                    ColumnLayout {
                        Layout.fillWidth: true
                        Layout.minimumWidth: 0
                        spacing: FluentTheme.space8

                        Text {
                            Layout.fillWidth: true
                            text: qsTr("TOTAL RECLAIMABLE DUPLICATE SPACE")
                            color: FluentTheme.textSecondary
                            font.family: FluentTheme.strongFontFamily
                            font.pixelSize: 11
                            font.letterSpacing: 0.6
                            elide: Text.ElideRight
                        }

                        Text {
                            id: overviewTotalReclaimableText
                            objectName: "overviewTotalReclaimableText"
                            Layout.fillWidth: true
                            text: page.metricsValid
                                  ? page.controller.formatBytesForUi(page.totalReclaimableBytes)
                                  : qsTr("Calculating…")
                            color: FluentTheme.textPrimary
                            font.family: FluentTheme.strongFontFamily
                            font.pixelSize: 34
                            font.features: FluentTheme.fontFeaturesTabular
                            elide: Text.ElideRight
                            Accessible.role: Accessible.Heading
                            Accessible.name: qsTr("%1 reclaimable duplicate space").arg(text)
                        }

                        Text {
                            id: overviewTotalGroupsSubtitle
                            objectName: "overviewTotalGroupsSubtitle"
                            Layout.fillWidth: true
                            text: page.totalGroupCount === 1
                                  ? qsTr("can be freed across 1 duplicate group")
                                  : qsTr("can be freed across %1 duplicate groups")
                                    .arg(page.controller.formatCountForUi(page.totalGroupCount))
                            color: FluentTheme.textSecondary
                            font.family: FluentTheme.fontFamily
                            font.pixelSize: FluentTheme.fontBody
                            font.features: FluentTheme.fontFeaturesTabular
                            wrapMode: Text.Wrap
                        }

                        RowLayout {
                            Layout.topMargin: FluentTheme.space8
                            spacing: FluentTheme.space8

                            FluentButton {
                                objectName: "overviewStartReviewButton"
                                kind: "primary"
                                text: qsTr("Start review")
                                accessibleDescription: qsTr("Open Review to inspect duplicate groups")
                                onClicked: page.navigateToReviewRequested()
                            }

                            FluentButton {
                                objectName: "overviewReviewBiggestButton"
                                kind: "standard"
                                text: qsTr("Review biggest files")
                                accessibleDescription: qsTr("Open Review sorted by biggest space savings")
                                onClicked: page.openFilteredReview(0, 0, 6)
                            }
                        }
                    }

                    // Right side: QtQuick.Shapes Donut + Videos/Photos legend.
                    RowLayout {
                        visible: overviewContent.width >= 600
                        spacing: FluentTheme.space16
                        Layout.alignment: Qt.AlignVCenter

                        Item {
                            id: overviewMediaDonut
                            objectName: "overviewMediaDonut"
                            Layout.preferredWidth: 148
                            Layout.preferredHeight: 148
                            Accessible.role: Accessible.Graphic
                            Accessible.name: qsTr("Reclaimable space by media type")
                            Accessible.description: page.hasMediaBytes
                                ? qsTr("Videos: %1 (%2%, %3). Photos: %4 (%5%, %6).")
                                  .arg(page.controller.formatBytesForUi(page.videoReclaimableBytes))
                                  .arg(page.videoPercent)
                                  .arg(page.formatGroupCount(page.videoGroupCount))
                                  .arg(page.controller.formatBytesForUi(page.photoReclaimableBytes))
                                  .arg(page.photoPercent)
                                  .arg(page.formatGroupCount(page.photoGroupCount))
                                : qsTr("No reclaimable media breakdown available yet.")

                            // Clean track ring (also serves as the empty/0-byte fallback).
                            Rectangle {
                                anchors.centerIn: parent
                                width: parent.width - 2
                                height: parent.height - 2
                                radius: width / 2
                                color: "transparent"
                                border.width: 16
                                border.color: FluentTheme.chartTrack
                            }

                            Shape {
                                id: videoDonutShape
                                anchors.fill: parent
                                visible: page.hasMediaBytes && page.videoSweepAngle > 0
                                antialiasing: true

                                ShapePath {
                                    strokeWidth: 16
                                    strokeColor: FluentTheme.chartVideos
                                    fillColor: "transparent"
                                    capStyle: ShapePath.FlatCap

                                    PathAngleArc {
                                        centerX: videoDonutShape.width / 2
                                        centerY: videoDonutShape.height / 2
                                        radiusX: (videoDonutShape.width - 18) / 2
                                        radiusY: (videoDonutShape.height - 18) / 2
                                        startAngle: -90
                                        sweepAngle: Math.max(1, page.videoSweepAngle)
                                    }
                                }
                            }

                            Shape {
                                id: photoDonutShape
                                anchors.fill: parent
                                visible: page.hasMediaBytes && page.photoSweepAngle > 0
                                antialiasing: true

                                ShapePath {
                                    strokeWidth: 16
                                    strokeColor: FluentTheme.chartPhotos
                                    fillColor: "transparent"
                                    capStyle: ShapePath.FlatCap

                                    PathAngleArc {
                                        centerX: photoDonutShape.width / 2
                                        centerY: photoDonutShape.height / 2
                                        radiusX: (photoDonutShape.width - 18) / 2
                                        radiusY: (photoDonutShape.height - 18) / 2
                                        startAngle: -90 + page.photoStartOffset
                                        sweepAngle: Math.max(1, page.photoSweepAngle)
                                    }
                                }
                            }

                            Column {
                                anchors.centerIn: parent
                                width: parent.width - 42
                                spacing: 2

                                Text {
                                    width: parent.width
                                    horizontalAlignment: Text.AlignHCenter
                                    text: page.metricsValid
                                          ? page.controller.formatBytesForUi(page.totalReclaimableBytes)
                                          : qsTr("—")
                                    color: FluentTheme.textPrimary
                                    font.family: FluentTheme.strongFontFamily
                                    font.pixelSize: 15
                                    font.features: FluentTheme.fontFeaturesTabular
                                    elide: Text.ElideRight
                                    Accessible.ignored: true
                                }

                                Text {
                                    width: parent.width
                                    horizontalAlignment: Text.AlignHCenter
                                    text: qsTr("Total duplicates")
                                    color: FluentTheme.textSecondary
                                    font.family: FluentTheme.fontFamily
                                    font.pixelSize: 10
                                    elide: Text.ElideRight
                                    Accessible.ignored: true
                                }
                            }
                        }

                        ColumnLayout {
                            Layout.alignment: Qt.AlignVCenter
                            spacing: FluentTheme.space12

                            RowLayout {
                                spacing: FluentTheme.space8

                                Rectangle {
                                    Layout.preferredWidth: 10
                                    Layout.preferredHeight: 10
                                    Layout.alignment: Qt.AlignTop
                                    Layout.topMargin: 4
                                    radius: 5
                                    color: FluentTheme.chartVideos
                                }

                                ColumnLayout {
                                    spacing: 1

                                    Text {
                                        text: page.metricsValid
                                              ? qsTr("Videos · %1 (%2%)")
                                                .arg(page.controller.formatBytesForUi(page.videoReclaimableBytes))
                                                .arg(page.videoPercent)
                                              : qsTr("Videos")
                                        color: FluentTheme.textPrimary
                                        font.family: FluentTheme.strongFontFamily
                                        font.pixelSize: FluentTheme.fontCaption
                                        font.features: FluentTheme.fontFeaturesTabular
                                    }

                                    Text {
                                        text: page.formatGroupCount(page.videoGroupCount)
                                        color: FluentTheme.textSecondary
                                        font.family: FluentTheme.fontFamily
                                        font.pixelSize: 11
                                        font.features: FluentTheme.fontFeaturesTabular
                                    }
                                }
                            }

                            RowLayout {
                                spacing: FluentTheme.space8

                                Rectangle {
                                    Layout.preferredWidth: 10
                                    Layout.preferredHeight: 10
                                    Layout.alignment: Qt.AlignTop
                                    Layout.topMargin: 4
                                    radius: 5
                                    color: FluentTheme.chartPhotos
                                }

                                ColumnLayout {
                                    spacing: 1

                                    Text {
                                        text: page.metricsValid
                                              ? qsTr("Photos · %1 (%2%)")
                                                .arg(page.controller.formatBytesForUi(page.photoReclaimableBytes))
                                                .arg(page.photoPercent)
                                              : qsTr("Photos")
                                        color: FluentTheme.textPrimary
                                        font.family: FluentTheme.strongFontFamily
                                        font.pixelSize: FluentTheme.fontCaption
                                        font.features: FluentTheme.fontFeaturesTabular
                                    }

                                    Text {
                                        text: page.formatGroupCount(page.photoGroupCount)
                                        color: FluentTheme.textSecondary
                                        font.family: FluentTheme.fontFamily
                                        font.pixelSize: 11
                                        font.features: FluentTheme.fontFeaturesTabular
                                    }
                                }
                            }
                        }
                    }
                }
            }

            // 2. Quick cleanup starting points (3 interactive cards).
            ColumnLayout {
                visible: page.hasDuplicateResults
                Layout.fillWidth: true
                spacing: FluentTheme.space12

                Text {
                    Layout.fillWidth: true
                    text: qsTr("Quick cleanup starting points")
                    color: FluentTheme.textPrimary
                    font.family: FluentTheme.strongFontFamily
                    font.pixelSize: 16
                    Accessible.role: Accessible.Heading
                    Accessible.name: text
                }

                GridLayout {
                    Layout.fillWidth: true
                    columns: overviewContent.width >= 760 ? 3 : 1
                    columnSpacing: FluentTheme.space12
                    rowSpacing: FluentTheme.space12

                    QuickStartCard {
                        id: quickStartVideosCard
                        objectName: "quickStartVideosCard"
                        iconGlyph: FluentTheme.glyphVideo
                        iconAccentColor: FluentTheme.chartVideos
                        titleText: qsTr("Video duplicates")
                        statsText: page.formatQuickStartStats(
                            page.videoGroupCount, page.videoReclaimableBytes)
                        statsObjectName: "quickStartVideosStatsText"
                        descriptionText: qsTr("All duplicate videos sorted by biggest space savings")
                        accessibleDescriptionText: qsTr("Open Review filtered to Videos sorted by biggest savings")
                        onClicked: page.openFilteredReview(2, 0, 6)
                    }

                    QuickStartCard {
                        id: quickStartHighCopiesCard
                        objectName: "quickStartHighCopiesCard"
                        iconGlyph: FluentTheme.glyphViewAll
                        iconAccentColor: FluentTheme.quickStartHighCopies
                        titleText: qsTr("Most repeated files (10+ copies)")
                        statsText: page.formatQuickStartStats(
                            page.highCopyGroupCount, page.highCopyReclaimableBytes)
                        statsObjectName: "quickStartHighCopiesStatsText"
                        descriptionText: qsTr("Files duplicated across 10 or more copies")
                        accessibleDescriptionText: qsTr("Open Review filtered to 10 or more copies sorted by most copies")
                        onClicked: page.openFilteredReview(0, 10, 0)
                    }

                    QuickStartCard {
                        id: quickStartPhotosCard
                        objectName: "quickStartPhotosCard"
                        iconGlyph: FluentTheme.glyphPhoto
                        iconAccentColor: FluentTheme.quickStartPhotos
                        titleText: qsTr("Photo duplicates")
                        statsText: page.formatQuickStartStats(
                            page.photoGroupCount, page.photoReclaimableBytes)
                        statsObjectName: "quickStartPhotosStatsText"
                        descriptionText: qsTr("All duplicate photos sorted by biggest space savings")
                        accessibleDescriptionText: qsTr("Open Review filtered to Photos sorted by biggest savings")
                        onClicked: page.openFilteredReview(1, 0, 6)
                    }
                }
            }

            // 3. Configured drives & storage health card (real QStorageInfo + SourceVolumeHealth only).
            FluentSurface {
                id: overviewDrivesCard
                objectName: "overviewDrivesCard"
                Layout.fillWidth: true
                implicitHeight: drivesColumn.implicitHeight + FluentTheme.space16 * 2

                ColumnLayout {
                    id: drivesColumn
                    anchors.fill: parent
                    anchors.margins: FluentTheme.space16
                    spacing: FluentTheme.space12

                    RowLayout {
                        Layout.fillWidth: true
                        spacing: FluentTheme.space12

                        Text {
                            Layout.fillWidth: true
                            text: qsTr("Configured drives & storage health")
                            color: FluentTheme.textPrimary
                            font.family: FluentTheme.strongFontFamily
                            font.pixelSize: 16
                            elide: Text.ElideRight
                            Accessible.role: Accessible.Heading
                            Accessible.name: text
                        }

                        FluentButton {
                            id: overviewManageLocationsButton
                            objectName: "overviewManageLocationsButton"
                            kind: "subtle"
                            text: qsTr("Manage locations")
                            accessibleDescription: qsTr("Open Locations to configure scan drives and skipped folders")
                            onClicked: page.navigateToLocationsRequested()
                        }
                    }

                    ColumnLayout {
                        Layout.fillWidth: true
                        spacing: FluentTheme.space8

                        Repeater {
                            model: page.driveRows

                            delegate: Rectangle {
                                id: driveRow

                                required property var modelData
                                required property int index

                                readonly property var entry: driveRow.modelData.entry
                                readonly property bool hasValidStorage:
                                    driveRow.entry !== null
                                    && driveRow.entry !== undefined
                                    && Boolean(driveRow.entry.valid)
                                    && Number(driveRow.entry.totalBytes || 0) > 0
                                readonly property real freeBytes:
                                    driveRow.hasValidStorage
                                    ? Math.max(0, Number(driveRow.entry.freeBytes || 0)) : 0
                                readonly property real totalBytes:
                                    driveRow.hasValidStorage
                                    ? Math.max(1, Number(driveRow.entry.totalBytes || 1)) : 1
                                readonly property real usedRatio:
                                    driveRow.hasValidStorage
                                    ? Math.max(0, Math.min(
                                                   1,
                                                   (driveRow.totalBytes - driveRow.freeBytes)
                                                   / driveRow.totalBytes))
                                    : 0
                                readonly property int healthState:
                                    driveRow.entry && driveRow.entry.healthState !== undefined
                                    ? Number(driveRow.entry.healthState) : 0
                                readonly property string volumeLabel:
                                    driveRow.entry && driveRow.entry.label
                                    ? String(driveRow.entry.label) : ""
                                readonly property string healthWarning:
                                    driveRow.entry && driveRow.entry.healthWarning
                                    ? String(driveRow.entry.healthWarning) : ""
                                readonly property string healthBadgeText:
                                    driveRow.healthState === 1 ? qsTr("Healthy")
                                    : driveRow.healthState === 2 ? qsTr("Warning")
                                    : driveRow.healthState === 3 ? qsTr("Unhealthy")
                                    : qsTr("Unknown")
                                readonly property string healthBadgeTone:
                                    driveRow.healthState === 1 ? "success"
                                    : driveRow.healthState === 2 ? "warning"
                                    : driveRow.healthState === 3 ? "danger"
                                    : "neutral"
                                readonly property color barFillColor: {
                                    if (driveRow.healthState === 3 || (1.0 - driveRow.usedRatio) < 0.05)
                                        return FluentTheme.danger
                                    if (driveRow.healthState === 2 || (1.0 - driveRow.usedRatio) < 0.12)
                                        return FluentTheme.warning
                                    return FluentTheme.accent
                                }

                                objectName: "overviewDriveRow_" + driveRow.index
                                Layout.fillWidth: true
                                implicitHeight: driveRowLayout.implicitHeight + FluentTheme.space12 * 2
                                radius: FluentTheme.controlRadius
                                color: FluentTheme.surfaceSecondary
                                border.width: 1
                                border.color: driveRow.healthState >= 2
                                              ? FluentTheme.withAlpha(
                                                    driveRow.healthState === 3
                                                    ? FluentTheme.danger : FluentTheme.warning,
                                                    0.45)
                                              : FluentTheme.stroke

                                ToolTip.visible: driveRowHover.hovered && driveRow.healthWarning.length > 0
                                ToolTip.delay: 400
                                ToolTip.text: driveRow.healthWarning

                                HoverHandler { id: driveRowHover }

                                RowLayout {
                                    id: driveRowLayout
                                    anchors.fill: parent
                                    anchors.margins: FluentTheme.space12
                                    spacing: FluentTheme.space12

                                    FluentIcon {
                                        glyph: FluentTheme.glyphHardDrive
                                        color: FluentTheme.textSecondary
                                    }

                                    Text {
                                        Layout.preferredWidth: 168
                                        Layout.minimumWidth: 110
                                        text: driveRow.volumeLabel.length > 0
                                              ? qsTr("%1 (%2)")
                                                .arg(driveRow.volumeLabel)
                                                .arg(driveRow.modelData.displayPath)
                                              : driveRow.modelData.displayPath
                                        color: FluentTheme.textPrimary
                                        font.family: FluentTheme.strongFontFamily
                                        font.pixelSize: FluentTheme.fontBody
                                        elide: Text.ElideMiddle
                                    }

                                    Text {
                                        objectName: "overviewDriveCapacityText_" + driveRow.index
                                        Layout.preferredWidth: 184
                                        Layout.minimumWidth: 120
                                        text: driveRow.hasValidStorage
                                              ? qsTr("%1 free of %2")
                                                .arg(page.controller.formatBytesForUi(driveRow.freeBytes))
                                                .arg(page.controller.formatBytesForUi(driveRow.totalBytes))
                                              : qsTr("Capacity unavailable")
                                        color: FluentTheme.textSecondary
                                        font.family: FluentTheme.fontFamily
                                        font.pixelSize: FluentTheme.fontCaption
                                        font.features: FluentTheme.fontFeaturesTabular
                                        elide: Text.ElideRight
                                    }

                                    Rectangle {
                                        objectName: "overviewDriveCapacityBar_" + driveRow.index
                                        visible: driveRow.hasValidStorage
                                        Layout.fillWidth: true
                                        Layout.minimumWidth: 80
                                        Layout.preferredHeight: 6
                                        radius: 3
                                        color: FluentTheme.stroke

                                        Rectangle {
                                            anchors.left: parent.left
                                            anchors.top: parent.top
                                            anchors.bottom: parent.bottom
                                            width: Math.round(parent.width * driveRow.usedRatio)
                                            radius: 3
                                            color: driveRow.barFillColor
                                        }
                                    }

                                    Item {
                                        visible: !driveRow.hasValidStorage
                                        Layout.fillWidth: true
                                    }

                                    StatusBadge {
                                        objectName: "overviewDriveHealthBadge_" + driveRow.index
                                        text: driveRow.healthBadgeText
                                        tone: driveRow.healthBadgeTone
                                    }
                                }
                            }
                        }

                        EmptyState {
                            Layout.fillWidth: true
                            visible: page.driveRows.length === 0
                            glyph: FluentTheme.glyphHardDrive
                            title: qsTr("No drives configured")
                            description: qsTr("Add folders or drives in Locations to monitor capacity and storage health.")
                            compact: true
                        }
                    }
                }
            }
        }
    }
}
