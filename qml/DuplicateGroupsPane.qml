pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

Item {
    id: pane

    required property var controller
    required property bool canEditTrashMarks
    required property bool discoveringFiles

    objectName: "duplicateGroupsPane"

    readonly property bool copiesFilterActive: pane.controller.minimumDuplicateCopies > 0
    readonly property bool copiesInputValid: minimumCopiesField.text.length === 0
        || (/^[0-9]+$/.test(minimumCopiesField.text)
            && Number(minimumCopiesField.text) >= 2
            && Number(minimumCopiesField.text) <= 2147483647)
    readonly property bool noMatchingGroups: pane.copiesFilterActive
        && pane.controller.matchingDuplicateGroupTotalCountKnown
        && pane.controller.matchingDuplicateGroupTotalCount === 0

    function clearCopiesFilter() {
        copiesFilterDebounce.stop()
        minimumCopiesField.text = ""
        pane.controller.minimumDuplicateCopies = 0
    }

    function copiesFilterLoadSettled() {
        const phase = pane.controller.duplicateGroupsLoadPhase
        return !pane.controller.duplicateGroupsLoadInProgress
            && (phase === 4 || phase === 5
                || (phase === 0 && pane.controller.matchingDuplicateGroupTotalCountKnown))
    }

    function settleCopiesFilterScroll() {
        if (!groupsList.resetScrollForFilter || !pane.copiesFilterLoadSettled())
            return
        const generation = groupsList.scrollResetGeneration
        Qt.callLater(function() {
            // An unchanged page need not reset the model. Release the pending
            // reset once this filter settles, after queued model restoration.
            // Failed/deferred loads retain usable rows without a new count.
            if (generation === groupsList.scrollResetGeneration
                    && pane.copiesFilterLoadSettled())
                groupsList.resetScrollForFilter = false
        })
    }

    Timer {
        id: copiesFilterDebounce
        interval: 300
        onTriggered: {
            if (pane.copiesInputValid)
                pane.controller.minimumDuplicateCopies = minimumCopiesField.text.length === 0
                    ? 0 : Number(minimumCopiesField.text)
        }
    }

    Connections {
        target: pane.controller
        function onMinimumDuplicateCopiesChanged() {
            copiesFilterDebounce.stop()
            minimumCopiesField.text = pane.copiesFilterActive
                ? String(pane.controller.minimumDuplicateCopies) : ""
            ++groupsList.scrollResetGeneration
            groupsList.shouldRestoreScroll = false
            groupsList.preservedContentY = 0
            groupsList.resetScrollForFilter = true
            groupsList.positionViewAtBeginning()
        }
        function onDuplicateGroupsChanged() { pane.settleCopiesFilterScroll() }
        function onDuplicateGroupsLoadStateChanged() { pane.settleCopiesFilterScroll() }
    }

    function reportVisibleGroups() {
        if (typeof pane.controller.setVisibleDuplicateGroupKeys !== "function")
            return
        let keys = []
        const top = groupsList.contentY
        const bottom = top + groupsList.height
        for (let child of groupsList.contentItem.children) {
            if (child.reconciliationKey !== undefined && child.visible
                    && child.y + child.height > top && child.y < bottom)
                keys.push(child.reconciliationKey)
        }
        pane.controller.setVisibleDuplicateGroupKeys(keys, pane.visible)
    }

    onVisibleChanged: viewportReport.restart()
    Component.onCompleted: viewportReport.restart()

    Timer {
        id: viewportReport
        interval: 150
        onTriggered: pane.reportVisibleGroups()
    }

    // Loading committed groups is intentionally independent from the list model.  The
    // current page remains usable while a terminal refresh, page load, or retry is in
    // flight, so the loading state must never be used to disable group delegates.
    readonly property int duplicateGroupsLoadPhase:
        pane.controller.duplicateGroupsLoadPhase !== undefined
        ? pane.controller.duplicateGroupsLoadPhase : 0
    readonly property bool duplicateGroupsLoadInProgress:
        pane.controller.duplicateGroupsLoadInProgress !== undefined
        && pane.controller.duplicateGroupsLoadInProgress
    readonly property string duplicateGroupsLoadStatus:
        pane.controller.duplicateGroupsLoadStatus !== undefined
        ? pane.controller.duplicateGroupsLoadStatus : ""
    readonly property bool duplicateGroupsLoadFailed:
        pane.duplicateGroupsLoadPhase === 4
    readonly property bool duplicateGroupsLoadDeferred:
        pane.duplicateGroupsLoadPhase === 5

    function duplicateGroupsLoadBannerText() {
        // Saved user cancellation is terminal even while its ordinary,
        // preemptible results reader continues. Keep that work in this pane.
        if (pane.duplicateGroupsLoadInProgress && !pane.controller.scanning
                && pane.controller.scanPhase === 0
                && Number(pane.controller.scanTerminationReason || 0) === 3)
            return qsTr("Updating results")
        if (pane.duplicateGroupsLoadStatus.length > 0)
            return pane.duplicateGroupsLoadStatus
        switch (pane.duplicateGroupsLoadPhase) {
        case 1:
            return qsTr("Loading results…")
        case 2:
            return qsTr("Loading duplicate groups…")
        case 3:
            return qsTr("Refreshing duplicate groups…")
        case 4:
            return qsTr("Duplicate groups could not be loaded.")
        case 5:
            return qsTr("Results will appear after the scan.")
        default:
            return qsTr("Loading duplicate groups…")
        }
    }

    // The row already shows the file name; the second line names its folder.
    function folderOf(path) {
        const separator = Math.max(path.lastIndexOf("/"), path.lastIndexOf("\\"))
        return separator > 0 ? path.substring(0, separator) : path
    }

    function preserveScrollPosition() {
        groupsList.preservedContentY = groupsList.resetScrollForFilter ? 0 : groupsList.contentY
        groupsList.shouldRestoreScroll = true
    }

    function restorePreservedScrollPosition() {
        groupsList.restorePreservedScrollPosition()
    }

    // Column geometry shared by the header row and the group rows.
    readonly property int columnCheckWidth: 28
    readonly property int columnThumbWidth: 52
    readonly property int rowHeight: 64
    readonly property int columnTypeWidth: 20
    readonly property int columnCopiesWidth: 64
    readonly property int columnEachWidth: 88
    readonly property int columnTotalWidth: 96
    readonly property int columnReclaimableWidth: 120
    readonly property int columnDateWidth: 132
    readonly property bool showDateColumn: pane.width >= 1012
    readonly property string reclaimableExplanation:
        qsTr("Space you can free by keeping one copy of each file.")
    readonly property int rowLeftPadding: FluentTheme.space12
    readonly property int rowRightPadding: FluentTheme.space16

    // A clickable column title that maps onto the controller's group sort.
    // The first click sorts descending; a second click on a column that has
    // an ascending order flips it.
    component SortHeaderCell: AbstractButton {
        id: cell

        required property string label
        required property int descendingSort
        property int ascendingSort: -1
        property string explanation: ""

        readonly property bool sortedDescending: pane.controller.groupSort === descendingSort
        readonly property bool sortedAscending: ascendingSort >= 0
                                                && pane.controller.groupSort === ascendingSort

        implicitHeight: 28
        hoverEnabled: true
        focusPolicy: Qt.StrongFocus
        padding: FluentTheme.space4
        Accessible.role: Accessible.ColumnHeader
        Accessible.name: qsTr("Sort by %1").arg(label)
        Accessible.description: [sortedAscending ? qsTr("Sorted ascending")
                                                 : sortedDescending ? qsTr("Sorted descending") : "",
                                 explanation].filter(text => text.length > 0).join(". ")
        ToolTip.visible: hovered && explanation.length > 0
        ToolTip.text: explanation

        onClicked: {
            pane.preserveScrollPosition()
            pane.controller.groupSort = sortedDescending && ascendingSort >= 0
                                        ? ascendingSort : descendingSort
        }

        background: Rectangle {
            radius: FluentTheme.controlRadius
            color: cell.down ? FluentTheme.surfacePressed
                             : cell.hovered ? FluentTheme.surfaceHover : "transparent"
            border.width: cell.visualFocus ? 2 : 0
            border.color: FluentTheme.accent
        }

        contentItem: RowLayout {
            spacing: FluentTheme.space4

            Item {
                Layout.fillWidth: true
            }

            FluentIcon {
                visible: cell.sortedDescending || cell.sortedAscending
                glyph: cell.sortedAscending ? FluentTheme.glyphChevronUpSmall
                                            : FluentTheme.glyphChevronDownSmall
                size: 10
                color: FluentTheme.textSecondary
            }

            Text {
                text: cell.label
                color: cell.sortedDescending || cell.sortedAscending
                       ? FluentTheme.textPrimary : FluentTheme.textSecondary
                font.family: FluentTheme.fontFamily
                font.pixelSize: FluentTheme.fontCaption
                font.weight: cell.sortedDescending || cell.sortedAscending
                             ? Font.DemiBold : Font.Normal
            }
        }
    }

    ColumnLayout {
        anchors.fill: parent
        anchors.leftMargin: FluentTheme.space8
        anchors.rightMargin: FluentTheme.space8
        anchors.topMargin: FluentTheme.space8
        spacing: FluentTheme.space4

        RowLayout {
            Layout.fillWidth: true
            Layout.preferredHeight: 40
            Layout.leftMargin: FluentTheme.space8
            spacing: FluentTheme.space8

            SectionHeader {
                objectName: "duplicateGroupsSectionHeader"
                Layout.fillWidth: true
                inline: true
                title: qsTr("Duplicate groups")
                subtitle: pane.copiesFilterActive
                          ? pane.controller.matchingDuplicateGroupTotalCountKnown
                            ? qsTr("%1 matching groups").arg(pane.controller.formatCountForUi(
                                  pane.controller.matchingDuplicateGroupTotalCount))
                            : qsTr("Filtering groups…")
                          : pane.controller.scanning && pane.controller.duplicateGroupCount > 0
                          ? qsTr("Updating as the scan runs")
                          : pane.controller.partialResultsAvailable
                            ? qsTr("Some files are still being checked")
                            : pane.controller.showingPreviousResults
                              ? qsTr("Saved results")
                          : pane.discoveringFiles && pane.controller.duplicateGroupCount === 0
                            ? qsTr("Finding files")
                            : pane.controller.matchingDuplicateGroupTotalCountKnown
                              && pane.controller.matchingDuplicateGroupTotalCount > 0
                              ? pane.controller.formatCountForUi(
                                    pane.controller.matchingDuplicateGroupTotalCount)
                              : ""
            }

            Text {
                text: qsTr("Cleanup mode")
                color: cleanupModeToggle.enabled ? FluentTheme.textPrimary
                                                 : FluentTheme.textDisabled
                font.family: FluentTheme.fontFamily
                font.pixelSize: FluentTheme.fontBody
                ToolTip.visible: cleanupLabelHover.hovered
                ToolTip.delay: 600
                ToolTip.text: cleanupModeToggle.accessibleDescription

                HoverHandler { id: cleanupLabelHover }
            }

            FluentToggle {
                id: cleanupModeToggle
                objectName: "cleanupModeToggle"
                checked: pane.controller.cleanupModeEnabled
                enabled: !pane.controller.scanning
                         && pane.controller.scanPhase === 0
                         && !pane.controller.scanIndexResetRequired
                         && !pane.controller.scanIndexResetInProgress
                accessibleName: qsTr("Cleanup mode")
                accessibleDescription: enabled
                                       ? qsTr("Show the biggest duplicates first. Results stay the same.")
                                       : qsTr("Can't be changed during a scan.")
                onUserToggled: function(enabled) {
                    pane.controller.cleanupModeEnabled = enabled
                }
            }

            ComboBox {
                id: mediaFilter
                objectName: "mediaFilterCombo"
                Layout.preferredWidth: 164
                Layout.leftMargin: FluentTheme.space8
                model: [qsTr("Photos and videos"), qsTr("Photos only"), qsTr("Videos only")]
                currentIndex: pane.controller.mediaMode
                enabled: !pane.controller.scanning
                         && (pane.controller.scanStartPhase === undefined
                             || pane.controller.scanStartPhase === 0
                             || pane.controller.scanStartPhase === 6)
                         && pane.controller.scanPhase === 0
                         && !pane.controller.scanIndexResetRequired
                         && !pane.controller.scanIndexResetInProgress
                Accessible.name: qsTr("Media filter")
                Accessible.description: qsTr("Choose which results to show.")
                onActivated: pane.controller.mediaMode = currentIndex
            }
        }

        RowLayout {
            objectName: "duplicateGroupsCopiesFilterRow"
            Layout.fillWidth: true
            Layout.leftMargin: FluentTheme.space8
            spacing: FluentTheme.space8

            Text {
                text: qsTr("Copies ≥")
                color: FluentTheme.textPrimary
                font.family: FluentTheme.fontFamily
                font.pixelSize: FluentTheme.fontBody
            }

            TextField {
                id: minimumCopiesField
                objectName: "minimumDuplicateCopiesField"
                Layout.preferredWidth: 132
                placeholderText: qsTr("Any")
                inputMethodHints: Qt.ImhDigitsOnly
                selectByMouse: true
                Accessible.name: qsTr("Minimum number of copies")
                Accessible.description: qsTr("Optional. Enter a number of 2 or more.")
                Component.onCompleted: text = pane.copiesFilterActive
                    ? String(pane.controller.minimumDuplicateCopies) : ""
                onTextEdited: {
                    copiesFilterDebounce.stop()
                    if (pane.copiesInputValid)
                        copiesFilterDebounce.restart()
                }
            }

            FluentButton {
                objectName: "clearMinimumDuplicateCopiesButton"
                kind: "subtle"
                text: qsTr("Clear")
                enabled: minimumCopiesField.text.length > 0 || pane.copiesFilterActive
                Accessible.name: qsTr("Clear minimum copies filter")
                onClicked: pane.clearCopiesFilter()
            }

            Text {
                objectName: "minimumDuplicateCopiesError"
                Layout.fillWidth: true
                visible: !pane.copiesInputValid
                text: qsTr("Enter a number of 2 or more.")
                color: FluentTheme.warning
                font.family: FluentTheme.fontFamily
                font.pixelSize: FluentTheme.fontCaption
                wrapMode: Text.Wrap
                Accessible.name: text
            }
        }

        RowLayout {
            objectName: "duplicateGroupPaginationBar"
            Layout.fillWidth: true
            Layout.leftMargin: FluentTheme.space8
            visible: pane.copiesFilterActive
                     || pane.controller.duplicateGroupsCanLoadPrevious
                     || pane.controller.duplicateGroupsCanLoadMore
                     || pane.controller.duplicateGroupsLoadingMore
            spacing: FluentTheme.space4

            Text {
                objectName: "duplicateGroupPaginationSummary"
                Layout.fillWidth: true
                text: pane.controller.duplicateGroupsLoadingMore
                      ? qsTr("Loading more groups…")
                      : !pane.controller.matchingDuplicateGroupTotalCountKnown
                        ? qsTr("Loading duplicate groups…")
                      : qsTr("%1–%2 of %3 duplicate groups")
                        .arg(pane.controller.formatCountForUi(
                                 pane.controller.duplicateGroupPageStart))
                        .arg(pane.controller.formatCountForUi(
                                 pane.controller.duplicateGroupCount === 0 ? 0
                                 : pane.controller.duplicateGroupPageStart
                                   + pane.controller.duplicateGroupCount - 1))
                        .arg(pane.controller.formatCountForUi(
                                 pane.controller.matchingDuplicateGroupTotalCount))
                color: FluentTheme.textSecondary
                font.family: FluentTheme.fontFamily
                font.pixelSize: FluentTheme.fontCaption
                elide: Text.ElideRight
                Accessible.name: text
            }

            FluentButton {
                objectName: "loadPreviousDuplicateGroupsButton"
                kind: "subtle"
                text: qsTr("Previous groups")
                enabled: pane.controller.duplicateGroupsCanLoadPrevious
                         && !pane.controller.duplicateGroupsLoadingMore
                accessibleDescription: qsTr("Show the previous groups")
                onClicked: pane.controller.loadPreviousDuplicateGroups()
            }

            FluentButton {
                objectName: "loadMoreDuplicateGroupsButton"
                kind: "subtle"
                text: pane.controller.duplicateGroupsLoadingMore
                      ? qsTr("Loading…") : qsTr("Next groups")
                enabled: pane.controller.duplicateGroupsCanLoadMore
                         && !pane.controller.duplicateGroupsLoadingMore
                accessibleDescription: qsTr("Show the next groups")
                onClicked: pane.controller.loadMoreDuplicateGroups()
            }
        }

        Rectangle {
            objectName: "duplicateGroupsLoadBanner"
            Layout.fillWidth: true
            Layout.preferredHeight: duplicateGroupsLoadStateRow.implicitHeight
                                    + FluentTheme.space8 * 2
            visible: pane.duplicateGroupsLoadInProgress
                     || pane.duplicateGroupsLoadFailed
                     || pane.duplicateGroupsLoadDeferred
            radius: FluentTheme.controlRadius
            color: pane.duplicateGroupsLoadFailed ? FluentTheme.warningBackground
                                                  : FluentTheme.surface
            border.width: 1
            border.color: FluentTheme.stroke

            RowLayout {
                id: duplicateGroupsLoadStateRow
                anchors.fill: parent
                anchors.leftMargin: FluentTheme.space12
                anchors.rightMargin: FluentTheme.space8
                spacing: FluentTheme.space12

                BusyIndicator {
                    objectName: "duplicateGroupsLoadBusyIndicator"
                    Layout.preferredWidth: 20
                    Layout.preferredHeight: 20
                    padding: 0
                    visible: pane.duplicateGroupsLoadInProgress
                    running: visible
                    Accessible.name: qsTr("Loading duplicate groups")
                }

                FluentIcon {
                    visible: !pane.duplicateGroupsLoadInProgress
                    glyph: pane.duplicateGroupsLoadFailed ? FluentTheme.glyphWarning
                                                          : FluentTheme.glyphInfo
                    color: pane.duplicateGroupsLoadFailed ? FluentTheme.warning
                                                          : FluentTheme.accent
                }

                Text {
                    objectName: "duplicateGroupsLoadStatusText"
                    Layout.fillWidth: true
                    text: pane.duplicateGroupsLoadBannerText()
                    color: FluentTheme.textPrimary
                    font.family: FluentTheme.fontFamily
                    font.pixelSize: FluentTheme.fontBody
                    elide: Text.ElideRight
                    Accessible.name: qsTr("Duplicate group loading status")
                    Accessible.description: text
                }

                FluentButton {
                    objectName: "loadDeferredDuplicateGroupsButton"
                    visible: pane.duplicateGroupsLoadDeferred
                    text: qsTr("Load results")
                    enabled: visible
                    accessibleDescription: qsTr("Show results found so far while the scan continues")
                    onClicked: {
                        if (pane.controller.retryDuplicateGroupsLoad !== undefined)
                            pane.controller.retryDuplicateGroupsLoad()
                    }
                }

                FluentButton {
                    objectName: "retryDuplicateGroupsLoadButton"
                    visible: pane.duplicateGroupsLoadFailed
                    iconGlyph: FluentTheme.glyphRefresh
                    text: qsTr("Try again")
                    enabled: visible
                    accessibleDescription: qsTr("Try loading the duplicate groups again")
                    onClicked: {
                        if (pane.controller.retryDuplicateGroupsLoad !== undefined)
                            pane.controller.retryDuplicateGroupsLoad()
                    }
                }
            }
        }

        RowLayout {
            objectName: "duplicateGroupsColumnHeader"
            Layout.fillWidth: true
            Layout.leftMargin: pane.rowLeftPadding
            Layout.rightMargin: pane.rowRightPadding
            visible: groupsList.count > 0
            spacing: FluentTheme.space12

            Item {
                Layout.preferredWidth: pane.columnCheckWidth + pane.columnThumbWidth
                                       + FluentTheme.space12
            }

            Text {
                Layout.fillWidth: true
                text: qsTr("Name")
                color: FluentTheme.textSecondary
                font.family: FluentTheme.fontFamily
                font.pixelSize: FluentTheme.fontCaption
            }

            Item {
                Layout.preferredWidth: pane.columnTypeWidth
            }

            SortHeaderCell {
                Layout.preferredWidth: pane.columnCopiesWidth
                label: qsTr("Copies")
                descendingSort: 0
            }

            SortHeaderCell {
                Layout.preferredWidth: pane.columnEachWidth
                label: qsTr("Size")
                descendingSort: 3
            }

            SortHeaderCell {
                Layout.preferredWidth: pane.columnTotalWidth
                label: qsTr("Total")
                descendingSort: 1
                ascendingSort: 2
            }

            SortHeaderCell {
                objectName: "duplicateGroupsReclaimableHeader"
                Layout.preferredWidth: pane.columnReclaimableWidth
                label: qsTr("Can free")
                descendingSort: 6
                ascendingSort: 7
                explanation: pane.reclaimableExplanation
            }

            SortHeaderCell {
                Layout.preferredWidth: pane.columnDateWidth
                visible: pane.showDateColumn
                label: qsTr("Date")
                descendingSort: 5
                ascendingSort: 4
            }
        }

        ListView {
            id: groupsList
            objectName: "duplicateGroupsList"
            Layout.fillWidth: true
            Layout.fillHeight: true
            model: pane.controller.duplicateGroupModel
            property bool shouldRestoreScroll: false
            property real preservedContentY: 0
            property bool resetScrollForFilter: false
            property int scrollResetGeneration: 0

            function restorePreservedScrollPosition() {
                if (!shouldRestoreScroll)
                    return
                const targetY = preservedContentY
                const generation = scrollResetGeneration
                Qt.callLater(function() {
                    if (generation !== groupsList.scrollResetGeneration)
                        return
                    const maxY = Math.max(0, groupsList.contentHeight - groupsList.height)
                    groupsList.contentY = Math.max(0, Math.min(targetY, maxY))
                    groupsList.shouldRestoreScroll = false
                })
            }

            spacing: 2
            clip: true
            boundsBehavior: Flickable.StopAtBounds
            reuseItems: true
            keyNavigationEnabled: true

            onContentYChanged: viewportReport.restart()
            onHeightChanged: viewportReport.restart()
            onCountChanged: viewportReport.restart()
            onModelChanged: {
                restorePreservedScrollPosition()
                viewportReport.restart()
            }

            Connections {
                target: pane.controller.duplicateGroupModel
                function onModelAboutToBeReset() { pane.preserveScrollPosition() }
                function onModelReset() {
                    groupsList.restorePreservedScrollPosition()
                    viewportReport.restart()
                }
            }

            ScrollBar.vertical: FluentScrollBar { policy: ScrollBar.AsNeeded }

            delegate: ItemDelegate {
                id: groupDelegate
                required property var modelData
                readonly property string reconciliationKey: modelData.key
                onReconciliationKeyChanged: viewportReport.restart()
                Component.onCompleted: viewportReport.restart()

                readonly property bool selected:
                    pane.controller.selectedGroupKey === groupDelegate.modelData.key

                objectName: "duplicateGroupDelegate"

                width: groupsList.width
                height: pane.rowHeight
                leftPadding: pane.rowLeftPadding - FluentTheme.space4
                rightPadding: pane.rowRightPadding - FluentTheme.space4
                topPadding: 0
                bottomPadding: 0
                hoverEnabled: true
                focusPolicy: Qt.StrongFocus
                Accessible.name: qsTr("%1 duplicate group, %2 files, %3 total, %4 can be freed")
                                 .arg(modelData.sampleName)
                                 .arg(pane.controller.formatCountForUi(
                                          modelData.occurrences))
                                 .arg(modelData.totalSizeHuman)
                                  .arg(modelData.reclaimableSizeHuman)
                Accessible.description: modelData.samplePath
                onClicked: {
                    pane.preserveScrollPosition()
                    pane.controller.selectGroup(modelData.key)
                }

                background: Rectangle {
                    x: FluentTheme.space4
                    width: parent.width - FluentTheme.space8
                    height: parent.height
                    radius: FluentTheme.controlRadius
                    color: groupDelegate.selected
                           ? FluentTheme.selectionFill
                           : groupDelegate.down ? FluentTheme.surfacePressed
                                                : groupDelegate.hovered ? FluentTheme.surfaceHover
                                                                        : "transparent"
                    border.width: groupDelegate.visualFocus ? 2 : 0
                    border.color: FluentTheme.accent

                    // WinUI list selection indicator.
                    Rectangle {
                        visible: groupDelegate.selected
                        anchors.verticalCenter: parent.verticalCenter
                        width: 3
                        height: 16
                        radius: 1.5
                        color: FluentTheme.accent
                    }
                }

                contentItem: RowLayout {
                    spacing: FluentTheme.space12

                    Item {
                        Layout.preferredWidth: pane.columnCheckWidth
                        Layout.preferredHeight: pane.columnCheckWidth

                        CheckBox {
                            id: groupMarkCheck
                            objectName: "groupMarkCheck"
                            anchors.centerIn: parent
                            padding: 0
                            tristate: true
                            visible: pane.controller.bulkMarkPendingGroupKey
                                     !== groupDelegate.modelData.key
                            enabled: pane.canEditTrashMarks && !pane.controller.bulkMarkInProgress
                            checkState: groupDelegate.modelData.groupMarkState
                            Accessible.name: qsTr("Select extra copies of %1 for removal").arg(groupDelegate.modelData.sampleName)
                            Accessible.description: enabled
                                                    ? qsTr("Selects the extra copies and keeps one")
                                                    : qsTr("Not available while results are updating")
                            nextCheckState: function() {
                                return checkState === Qt.Unchecked ? Qt.Checked : Qt.Unchecked
                            }
                            onClicked: {
                                pane.preserveScrollPosition()
                                pane.controller.setGroupMarkedForTrash(
                                    groupDelegate.modelData.key,
                                    checkState === Qt.Checked)
                            }
                        }

                        BusyIndicator {
                            objectName: "groupMarkBusyIndicator"
                            anchors.centerIn: parent
                            width: 20
                            height: 20
                            padding: 0
                            visible: pane.controller.bulkMarkPendingGroupKey
                                     === groupDelegate.modelData.key
                            running: visible
                            Accessible.name: qsTr("Loading duplicate group details")
                        }
                    }

                    Rectangle {
                        Layout.preferredWidth: pane.columnThumbWidth
                        Layout.preferredHeight: pane.columnThumbWidth
                        radius: FluentTheme.controlRadius
                        color: FluentTheme.surfaceSecondary
                        clip: true

                        ThumbnailPreview {
                            id: groupThumb
                            objectName: "groupThumbnail"
                            anchors.fill: parent
                            thumbnailId: groupDelegate.modelData.sampleThumbnailId
                            thumbnailVersion: groupDelegate.modelData.sampleThumbnailVersion
                            thumbnailGeneration: groupDelegate.modelData.sampleThumbnailGeneration
                            targetWidth: 128
                            targetHeight: 128
                            accessibleName: qsTr("Preview for %1").arg(groupDelegate.modelData.sampleName)
                            mediaLabel: groupDelegate.modelData.mediaLabel
                            compact: true
                        }
                    }

                    ColumnLayout {
                        Layout.fillWidth: true
                        Layout.minimumWidth: 0
                        spacing: 0

                        Text {
                            Layout.fillWidth: true
                            Layout.minimumWidth: 0
                            text: groupDelegate.modelData.sampleName
                            color: FluentTheme.textPrimary
                            font.family: FluentTheme.fontFamily
                            font.pixelSize: FluentTheme.fontBody
                            elide: Text.ElideMiddle
                        }

                        Text {
                            Layout.fillWidth: true
                            Layout.minimumWidth: 0
                            text: pane.folderOf(groupDelegate.modelData.samplePath)
                            color: FluentTheme.textSecondary
                            font.family: FluentTheme.fontFamily
                            font.pixelSize: FluentTheme.fontCaption
                            elide: Text.ElideMiddle
                            ToolTip.visible: pathHover.hovered
                            ToolTip.text: groupDelegate.modelData.samplePath
                            HoverHandler { id: pathHover }
                        }
                    }

                    FluentIcon {
                        Layout.preferredWidth: pane.columnTypeWidth
                        glyph: groupDelegate.modelData.mediaLabel === "Video"
                               ? FluentTheme.glyphVideo : FluentTheme.glyphPhoto
                        color: FluentTheme.textSecondary
                        ToolTip.visible: typeHover.hovered
                        ToolTip.text: groupDelegate.modelData.mediaLabel
                        HoverHandler { id: typeHover }
                    }

                    Text {
                        objectName: "duplicateGroupCopiesText"
                        Layout.preferredWidth: pane.columnCopiesWidth
                        text: pane.controller.formatCountForUi(groupDelegate.modelData.occurrences)
                        color: FluentTheme.textPrimary
                        font.family: FluentTheme.fontFamily
                        font.pixelSize: FluentTheme.fontBody
                        horizontalAlignment: Text.AlignRight
                        rightPadding: FluentTheme.space4
                    }

                    Text {
                        Layout.preferredWidth: pane.columnEachWidth
                        text: groupDelegate.modelData.fileSizeHuman
                        color: FluentTheme.textSecondary
                        font.family: FluentTheme.fontFamily
                        font.pixelSize: FluentTheme.fontBody
                        horizontalAlignment: Text.AlignRight
                        rightPadding: FluentTheme.space4
                        elide: Text.ElideLeft
                    }

                    Text {
                        Layout.preferredWidth: pane.columnTotalWidth
                        text: groupDelegate.modelData.totalSizeHuman
                        color: FluentTheme.textPrimary
                        font.family: FluentTheme.fontFamily
                        font.pixelSize: FluentTheme.fontBody
                        horizontalAlignment: Text.AlignRight
                        rightPadding: FluentTheme.space4
                        elide: Text.ElideLeft
                    }

                    Text {
                        objectName: "duplicateGroupReclaimableText"
                        Layout.preferredWidth: pane.columnReclaimableWidth
                        text: groupDelegate.modelData.reclaimableSizeHuman
                        color: FluentTheme.textPrimary
                        font.family: FluentTheme.fontFamily
                        font.pixelSize: FluentTheme.fontBody
                        horizontalAlignment: Text.AlignRight
                        rightPadding: FluentTheme.space4
                        elide: Text.ElideLeft
                        ToolTip.visible: reclaimableHover.hovered
                        ToolTip.text: pane.reclaimableExplanation
                        HoverHandler { id: reclaimableHover }
                    }

                    Text {
                        Layout.preferredWidth: pane.columnDateWidth
                        visible: pane.showDateColumn
                        text: groupDelegate.modelData.newestHuman
                        color: FluentTheme.textSecondary
                        font.family: FluentTheme.fontFamily
                        font.pixelSize: FluentTheme.fontCaption
                        horizontalAlignment: Text.AlignRight
                        rightPadding: FluentTheme.space4
                        elide: Text.ElideLeft
                        ToolTip.visible: dateHover.hovered
                        ToolTip.text: qsTr("Oldest copy %1\nNewest copy %2")
                                      .arg(groupDelegate.modelData.oldestHuman)
                                      .arg(groupDelegate.modelData.newestHuman)
                        HoverHandler { id: dateHover }
                    }
                }
            }

            EmptyState {
                objectName: "duplicateGroupsEmptyState"
                anchors.fill: parent
                visible: groupsList.count === 0
                     && !pane.controller.databaseInitializing
                     && !pane.duplicateGroupsLoadInProgress
                     && !pane.duplicateGroupsLoadFailed
                     && !pane.duplicateGroupsLoadDeferred
                     && (!pane.copiesFilterActive
                         || pane.controller.matchingDuplicateGroupTotalCountKnown)
                glyph: pane.controller.scanning ? FluentTheme.glyphRefresh : FluentTheme.glyphPhoto
                title: pane.noMatchingGroups ? qsTr("No groups match this filter")
                       : pane.controller.scanning ? qsTr("Scanning for duplicates")
                       : qsTr("No duplicate groups yet")
                description: pane.noMatchingGroups
                             ? qsTr("Lower the minimum copy count or clear the filter.")
                             : pane.controller.scanning
                             ? qsTr("Duplicates appear here as they are found.")
                             : qsTr("Add a folder, then start a scan.")
                actionText: pane.noMatchingGroups ? qsTr("Clear filter") : ""
                onActionTriggered: pane.clearCopiesFilter()
            }
        }
    }
}
