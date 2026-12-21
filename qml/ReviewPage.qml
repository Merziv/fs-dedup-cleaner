pragma ComponentBehavior: Bound

import QtCore
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

Item {
    id: page

    required property var controller
    required property bool canEditTrashMarks
    required property bool discoveringFiles
    property real stagingDockClearance: FluentTheme.space16
    property real inspectorBottomClearance: 0
    property bool anyModalDialogOpen: false
    property bool quickLookOpen: false

    signal quickLookToggleRequested()

    default property alias inspectorData: inspectorContent.data

    objectName: "reviewPage"

    Settings {
        id: reviewLayoutSettings
        category: "WorkspaceLayoutV1"
        property string reviewViewMode: "grid"
        property real reviewSplitRatio: 0.62
    }

    readonly property string viewMode:
        reviewLayoutSettings.reviewViewMode === "list" ? "list" : "grid"
    readonly property real workspaceHandleSize: 8
    readonly property bool copiesFilterActive: page.controller.minimumDuplicateCopies > 0
    readonly property bool searchFilterActive:
        page.controller.groupSearchQuery !== undefined
        && String(page.controller.groupSearchQuery).trim().length > 0
    readonly property bool mediaFilterActive: page.controller.mediaMode !== 0
    readonly property bool libraryHasDuplicateGroups:
        page.controller.overviewMetrics !== undefined
        && Boolean(page.controller.overviewMetrics.valid)
        && Number(page.controller.overviewMetrics.totalGroupCount || 0) > 0
    readonly property bool copiesInputValid: minimumCopiesField.text.length === 0
        || (/^[0-9]+$/.test(minimumCopiesField.text)
            && Number(minimumCopiesField.text) >= 2
            && Number(minimumCopiesField.text) <= 2147483647)
    readonly property bool noMatchingGroups:
        page.controller.matchingDuplicateGroupTotalCountKnown
        && page.controller.matchingDuplicateGroupTotalCount === 0
        && (page.copiesFilterActive
            || page.searchFilterActive
            || (page.mediaFilterActive && page.libraryHasDuplicateGroups))
    readonly property bool canClearMatchingFilter:
        page.copiesFilterActive
        || page.searchFilterActive
        || (page.mediaFilterActive && page.mediaFilterEnabled)
    readonly property bool anyFilterActive:
        minimumCopiesField.text.length > 0
        || page.copiesFilterActive
        || page.searchFilterActive
        || page.controller.mediaMode !== 0
    readonly property bool mediaFilterEnabled:
        !page.controller.scanning
        && (page.controller.scanStartPhase === undefined
            || page.controller.scanStartPhase === 0
            || page.controller.scanStartPhase === 6)
        && page.controller.scanPhase === 0
        && !page.controller.scanIndexResetRequired
        && !page.controller.scanIndexResetInProgress
    readonly property var sortOptions: [
        { label: qsTr("Biggest savings"), value: 6 },
        { label: qsTr("Most copies"), value: 0 },
        { label: qsTr("Largest file"), value: 3 },
        { label: qsTr("Total size"), value: 1 },
        { label: qsTr("Newest"), value: 5 },
        { label: qsTr("Oldest"), value: 4 }
    ]

    function sortComboIndexForMode(mode) {
        for (let i = 0; i < page.sortOptions.length; ++i) {
            if (page.sortOptions[i].value === mode)
                return i
        }
        return -1
    }

    function sortDisplayTextForMode(mode) {
        const idx = page.sortComboIndexForMode(mode)
        if (idx >= 0)
            return page.sortOptions[idx].label
        if (mode === 7)
            return qsTr("Smallest savings")
        if (mode === 2)
            return qsTr("Smallest total")
        return qsTr("Sort")
    }

    function clampSplitRatio(value) {
        return Math.max(0.38, Math.min(0.76, value))
    }

    function availableSplitWidth() {
        return Math.max(1, reviewSplit.width - page.workspaceHandleSize)
    }

    function applySplitRatio() {
        if (reviewSplit.width <= 0)
            return
        const available = page.availableSplitWidth()
        const minimumLeft = masterPane.SplitView.minimumWidth
        const maximumLeft = Math.max(minimumLeft,
                                     available - inspectorContainer.SplitView.minimumWidth)
        masterPane.SplitView.preferredWidth =
            Math.max(minimumLeft,
                     Math.min(maximumLeft,
                              available * page.clampSplitRatio(
                                  reviewLayoutSettings.reviewSplitRatio)))
    }

    function saveSplitRatio() {
        if (reviewSplit.width <= 0)
            return
        reviewLayoutSettings.reviewSplitRatio =
            page.clampSplitRatio(masterPane.width / page.availableSplitWidth())
        reviewLayoutSettings.sync()
    }

    function adjustSplit(delta) {
        const available = page.availableSplitWidth()
        const minimumLeft = masterPane.SplitView.minimumWidth
        const maximumLeft = Math.max(minimumLeft,
                                     available - inspectorContainer.SplitView.minimumWidth)
        const nextWidth =
            Math.max(minimumLeft, Math.min(maximumLeft, masterPane.width + delta))
        masterPane.SplitView.preferredWidth = nextWidth
        reviewLayoutSettings.reviewSplitRatio =
            page.clampSplitRatio(nextWidth / available)
        reviewLayoutSettings.sync()
    }

    function resetSplit() {
        reviewLayoutSettings.reviewSplitRatio = 0.62
        reviewLayoutSettings.sync()
        page.applySplitRatio()
    }

    function setViewMode(mode) {
        const normalized = mode === "list" ? "list" : "grid"
        if (reviewLayoutSettings.reviewViewMode !== normalized) {
            reviewLayoutSettings.reviewViewMode = normalized
            reviewLayoutSettings.sync()
        }
        viewportReport.restart()
    }

    function isDescendantOf(item: Item, ancestor: Item): bool {
        if (!item || !ancestor)
            return false
        let current = item
        while (current) {
            if (current === ancestor)
                return true
            current = current.parent
        }
        return false
    }

    readonly property Item activeFocusControl: page.Window.activeFocusItem
    readonly property bool textInputFocused:
        Boolean(page.activeFocusControl)
        && (page.activeFocusControl instanceof TextInput
            || page.activeFocusControl instanceof TextEdit)
    readonly property bool overlayPopupFocused:
        page.isDescendantOf(page.activeFocusControl, page.Overlay.overlay)
    readonly property bool inspectorFocused:
        page.isDescendantOf(page.activeFocusControl, inspectorContainer)
    readonly property bool reviewShortcutsAllowed:
        page.visible
        && !page.anyModalDialogOpen
        && !page.textInputFocused
        && !page.overlayPopupFocused
    readonly property bool quickLookSpaceShortcutAllowed: {
        if (!page.reviewShortcutsAllowed || page.quickLookOpen)
            return false
        const item = page.activeFocusControl
        if (!item)
            return true
        if (item instanceof ComboBox)
            return false
        if (item instanceof AbstractButton
                && item.objectName !== "duplicateGroupGridCard"
                && item.objectName !== "duplicateGroupDelegate")
            return false
        return true
    }
    readonly property bool keepBestShortcutAllowed:
        page.reviewShortcutsAllowed
        && !page.quickLookOpen
        && page.canEditTrashMarks
        && !page.controller.groupVerificationInProgress
        && page.controller.selectedFileCount > 0
    readonly property bool groupArrowShortcutsAllowed:
        page.reviewShortcutsAllowed
        && !page.quickLookOpen
        && !page.inspectorFocused
        && !(page.activeFocusControl instanceof ComboBox)
        && !(page.activeFocusControl instanceof Slider)
        && !(page.activeFocusControl instanceof SpinBox)

    function canHandleReviewShortcut() {
        return page.reviewShortcutsAllowed
    }

    function selectAdjacentGroup(delta) {
        const groups = page.controller.duplicateGroups
        if (!groups || groups.length === 0)
            return false
        const currentKey = page.controller.selectedGroupKey
        let idx = -1
        for (let i = 0; i < groups.length; ++i) {
            if (groups[i].key === currentKey) {
                idx = i
                break
            }
        }
        if (idx < 0)
            idx = delta > 0 ? -1 : groups.length
        const nextIdx = Math.max(0, Math.min(groups.length - 1, idx + delta))
        if (nextIdx < 0 || nextIdx >= groups.length || groups[nextIdx].key === currentKey)
            return false
        page.preserveScrollPosition()
        page.controller.selectGroup(groups[nextIdx].key)
        const view = page.viewMode === "list" ? groupsList : groupsGrid
        if (view) {
            view.currentIndex = nextIdx
            view.positionViewAtIndex(nextIdx,
                                     view === groupsList ? ListView.Contain : GridView.Contain)
        }
        return true
    }

    function clearCopiesFilter() {
        copiesFilterDebounce.stop()
        minimumCopiesField.text = ""
        page.controller.minimumDuplicateCopies = 0
    }

    function clearAllFilters() {
        page.clearCopiesFilter()
        if (page.controller.groupSearchQuery !== undefined
                && String(page.controller.groupSearchQuery).length > 0)
            page.controller.groupSearchQuery = ""
        if (page.mediaFilterEnabled && page.controller.mediaMode !== 0)
            page.controller.mediaMode = 0
    }

    function copiesFilterLoadSettled() {
        const phase = page.controller.duplicateGroupsLoadPhase
        return !page.controller.duplicateGroupsLoadInProgress
            && (phase === 4 || phase === 5
                || (phase === 0 && page.controller.matchingDuplicateGroupTotalCountKnown))
    }

    function settleCopiesFilterScroll() {
        const pending = page.viewMode === "list"
                        ? groupsList.resetScrollForFilter
                        : groupsGrid.resetScrollForFilter
        if (!pending || !page.copiesFilterLoadSettled())
            return
        const generation = page.viewMode === "list"
                           ? groupsList.scrollResetGeneration
                           : groupsGrid.scrollResetGeneration
        Qt.callLater(function() {
            if (generation === groupsList.scrollResetGeneration
                    && page.copiesFilterLoadSettled())
                groupsList.resetScrollForFilter = false
            if (generation === groupsGrid.scrollResetGeneration
                    && page.copiesFilterLoadSettled())
                groupsGrid.resetScrollForFilter = false
        })
    }

    function folderOf(path) {
        const separator = Math.max(path.lastIndexOf("/"), path.lastIndexOf("\\"))
        return separator > 0 ? path.substring(0, separator) : path
    }

    function preserveScrollPosition() {
        groupsList.preservedContentY = groupsList.resetScrollForFilter ? 0 : groupsList.contentY
        groupsList.shouldRestoreScroll = true
        groupsGrid.preservedContentY = groupsGrid.resetScrollForFilter ? 0 : groupsGrid.contentY
        groupsGrid.shouldRestoreScroll = true
    }

    function restorePreservedScrollPosition() {
        groupsList.restorePreservedScrollPosition()
        groupsGrid.restorePreservedScrollPosition()
    }

    function reportVisibleGroups() {
        if (typeof page.controller.setVisibleDuplicateGroupKeys !== "function")
            return
        const view = page.viewMode === "list" ? groupsList : groupsGrid
        let keys = []
        if (view && view.contentItem) {
            const top = view.contentY
            const bottom = top + view.height
            for (let i = 0; i < view.contentItem.children.length; ++i) {
                const child = view.contentItem.children[i]
                if (child.reconciliationKey !== undefined && child.visible
                        && child.y + child.height > top && child.y < bottom)
                    keys.push(child.reconciliationKey)
            }
        }
        page.controller.setVisibleDuplicateGroupKeys(keys, page.visible)
    }

    Shortcut {
        sequence: "Space"
        context: Qt.WindowShortcut
        enabled: page.quickLookSpaceShortcutAllowed
        onActivated: {
            if (page.quickLookSpaceShortcutAllowed)
                page.quickLookToggleRequested()
        }
    }

    Shortcut {
        sequence: "K"
        context: Qt.WindowShortcut
        enabled: page.keepBestShortcutAllowed
        onActivated: {
            if (page.keepBestShortcutAllowed) {
                page.preserveScrollPosition()
                page.controller.autoMarkTrashCandidatesForSelectedGroup()
            }
        }
    }

    Shortcut {
        sequence: "Up"
        context: Qt.WindowShortcut
        enabled: page.groupArrowShortcutsAllowed
        onActivated: {
            if (page.groupArrowShortcutsAllowed)
                page.selectAdjacentGroup(-1)
        }
    }

    Shortcut {
        sequence: "Down"
        context: Qt.WindowShortcut
        enabled: page.groupArrowShortcutsAllowed
        onActivated: {
            if (page.groupArrowShortcutsAllowed)
                page.selectAdjacentGroup(1)
        }
    }

    Timer {
        id: copiesFilterDebounce
        interval: 300
        onTriggered: {
            if (page.copiesInputValid)
                page.controller.minimumDuplicateCopies = minimumCopiesField.text.length === 0
                    ? 0 : Number(minimumCopiesField.text)
        }
    }

    Timer {
        id: viewportReport
        interval: 150
        onTriggered: page.reportVisibleGroups()
    }

    function resetListAndGridScrollForFilter() {
        const nextGen = Math.max(groupsList.scrollResetGeneration,
                                 groupsGrid.scrollResetGeneration) + 1
        groupsList.scrollResetGeneration = nextGen
        groupsList.shouldRestoreScroll = false
        groupsList.preservedContentY = 0
        groupsList.resetScrollForFilter = true
        groupsList.positionViewAtBeginning()
        groupsGrid.scrollResetGeneration = nextGen
        groupsGrid.shouldRestoreScroll = false
        groupsGrid.preservedContentY = 0
        groupsGrid.resetScrollForFilter = true
        groupsGrid.positionViewAtBeginning()
    }

    Connections {
        target: page.controller
        function onMinimumDuplicateCopiesChanged() {
            copiesFilterDebounce.stop()
            minimumCopiesField.text = page.copiesFilterActive
                ? String(page.controller.minimumDuplicateCopies) : ""
            page.resetListAndGridScrollForFilter()
        }
        function onGroupSearchQueryChanged() {
            page.resetListAndGridScrollForFilter()
        }
        function onMediaModeChanged() {
            page.resetListAndGridScrollForFilter()
        }
        function onGroupSortChanged() {
            groupSortCombo.currentIndex = page.sortComboIndexForMode(page.controller.groupSort)
        }
        function onDuplicateGroupsChanged() { page.settleCopiesFilterScroll() }
        function onDuplicateGroupsLoadStateChanged() { page.settleCopiesFilterScroll() }
    }

    Connections {
        target: page.controller.duplicateGroupModel
        function onModelAboutToBeReset() { page.preserveScrollPosition() }
        function onModelReset() {
            page.restorePreservedScrollPosition()
            viewportReport.restart()
        }
    }

    onVisibleChanged: viewportReport.restart()
    Component.onCompleted: viewportReport.restart()

    readonly property int duplicateGroupsLoadPhase:
        page.controller.duplicateGroupsLoadPhase !== undefined
        ? page.controller.duplicateGroupsLoadPhase : 0
    readonly property bool duplicateGroupsLoadInProgress:
        page.controller.duplicateGroupsLoadInProgress !== undefined
        && page.controller.duplicateGroupsLoadInProgress
    readonly property string duplicateGroupsLoadStatus:
        page.controller.duplicateGroupsLoadStatus !== undefined
        ? page.controller.duplicateGroupsLoadStatus : ""
    readonly property bool duplicateGroupsLoadFailed:
        page.duplicateGroupsLoadPhase === 4
    readonly property bool duplicateGroupsLoadDeferred:
        page.duplicateGroupsLoadPhase === 5

    function duplicateGroupsLoadBannerText() {
        if (page.duplicateGroupsLoadInProgress && !page.controller.scanning
                && page.controller.scanPhase === 0
                && Number(page.controller.scanTerminationReason || 0) === 3)
            return qsTr("Updating results")
        if (page.duplicateGroupsLoadStatus.length > 0)
            return page.duplicateGroupsLoadStatus
        switch (page.duplicateGroupsLoadPhase) {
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

    component SegmentedButton: AbstractButton {
        id: segBtn

        property bool active: false
        property bool showGridGlyph: false
        property string glyph: ""
        property string accessibleDescriptionText: ""

        implicitHeight: 28
        leftPadding: FluentTheme.space8
        rightPadding: FluentTheme.space8
        hoverEnabled: true
        focusPolicy: Qt.StrongFocus
        checkable: false

        Binding {
            target: segBtn
            property: "checked"
            value: segBtn.active
        }

        Accessible.role: Accessible.Button
        Accessible.checked: segBtn.active
        Accessible.name: segBtn.text
        Accessible.description: segBtn.accessibleDescriptionText

        background: Rectangle {
            radius: FluentTheme.controlRadius
            color: segBtn.down
                   ? FluentTheme.surfacePressed
                   : segBtn.active
                     ? FluentTheme.surface
                     : segBtn.hovered
                       ? FluentTheme.surfaceHover
                       : "transparent"
            border.width: segBtn.visualFocus ? 2 : (segBtn.active ? 1 : 0)
            border.color: segBtn.visualFocus ? FluentTheme.accent : FluentTheme.strokeStrong
        }

        contentItem: Row {
            spacing: 4
            anchors.centerIn: parent

            FluentIcon {
                anchors.verticalCenter: parent.verticalCenter
                visible: segBtn.glyph.length > 0 && !segBtn.showGridGlyph
                glyph: segBtn.glyph
                size: 12
                color: segBtn.enabled
                       ? (segBtn.active ? FluentTheme.accent : FluentTheme.textSecondary)
                       : FluentTheme.textDisabled
            }

            Grid {
                anchors.verticalCenter: parent.verticalCenter
                visible: segBtn.showGridGlyph
                columns: 2
                spacing: 2

                Repeater {
                    model: 4
                    Rectangle {
                        width: 4
                        height: 4
                        radius: 1
                        color: segBtn.enabled
                               ? (segBtn.active ? FluentTheme.accent : FluentTheme.textSecondary)
                               : FluentTheme.textDisabled
                    }
                }
            }

            Text {
                anchors.verticalCenter: parent.verticalCenter
                text: segBtn.text
                color: segBtn.enabled
                       ? (segBtn.active ? FluentTheme.textPrimary : FluentTheme.textSecondary)
                       : FluentTheme.textDisabled
                font.family: segBtn.active ? FluentTheme.strongFontFamily : FluentTheme.fontFamily
                font.pixelSize: FluentTheme.fontCaption
            }
        }
    }

    SplitView {
        id: reviewSplit
        objectName: "reviewHorizontalSplitView"
        anchors.fill: parent
        orientation: Qt.Horizontal

        handle: Rectangle {
            id: resultsSplitterHandle
            objectName: "resultsPaneSplitterHandle"
            implicitWidth: page.workspaceHandleSize
            color: "transparent"
            activeFocusOnTab: true
            Accessible.role: Accessible.Splitter
            Accessible.name: qsTr("Resize duplicate groups and selected files")
            Accessible.description: qsTr("Use Left and Right arrows to resize. Hold Shift for larger steps. Press Home or double-click to reset.")

            HoverHandler {
                cursorShape: Qt.SplitHCursor
            }

            TapHandler {
                acceptedButtons: Qt.LeftButton
                onDoubleTapped: page.resetSplit()
            }

            Keys.onPressed: function(event) {
                const step = event.modifiers & Qt.ShiftModifier ? 40 : 10
                if (event.key === Qt.Key_Left) {
                    page.adjustSplit(-step)
                    event.accepted = true
                } else if (event.key === Qt.Key_Right) {
                    page.adjustSplit(step)
                    event.accepted = true
                } else if (event.key === Qt.Key_Home) {
                    page.resetSplit()
                    event.accepted = true
                }
            }

            Rectangle {
                anchors.horizontalCenter: parent.horizontalCenter
                width: resultsSplitterHandle.activeFocus
                       || resultsSplitterHandle.SplitHandle.pressed ? 2 : 1
                height: parent.height
                color: resultsSplitterHandle.activeFocus
                       || resultsSplitterHandle.SplitHandle.pressed
                       ? FluentTheme.accent
                       : resultsSplitterHandle.SplitHandle.hovered
                         ? FluentTheme.strokeStrong : FluentTheme.stroke
            }
        }

        onWidthChanged: {
            if (!resizing)
                Qt.callLater(page.applySplitRatio)
        }
        onResizingChanged: {
            if (!resizing)
                page.saveSplitRatio()
        }

        // Left master pane (List | Grid switcher + single-row filter/sort/pagination bar).
        Item {
            id: masterPane
            objectName: "reviewMasterPane"
            SplitView.fillHeight: true
            SplitView.preferredWidth:
                page.availableSplitWidth()
                * page.clampSplitRatio(reviewLayoutSettings.reviewSplitRatio)
            SplitView.minimumWidth: 420
            clip: true

            ColumnLayout {
                anchors.fill: parent
                anchors.leftMargin: FluentTheme.space8
                anchors.rightMargin: FluentTheme.space8
                anchors.topMargin: FluentTheme.space8
                spacing: FluentTheme.space4

                // Compact master header with title, subtitle, and List | Grid switch.
                RowLayout {
                    Layout.fillWidth: true
                    Layout.preferredHeight: 36
                    Layout.leftMargin: FluentTheme.space8
                    Layout.rightMargin: FluentTheme.space4
                    spacing: FluentTheme.space8

                    SectionHeader {
                        objectName: "duplicateGroupsSectionHeader"
                        Layout.fillWidth: true
                        inline: true
                        title: qsTr("Review duplicates")
                        subtitle: (page.copiesFilterActive || page.searchFilterActive)
                                  ? page.controller.matchingDuplicateGroupTotalCountKnown
                                    ? qsTr("%1 matching groups").arg(page.controller.formatCountForUi(
                                          page.controller.matchingDuplicateGroupTotalCount))
                                    : qsTr("Filtering groups…")
                                  : page.controller.scanning && page.controller.duplicateGroupCount > 0
                                  ? qsTr("Updating as the scan runs")
                                  : page.controller.partialResultsAvailable
                                    ? qsTr("Some files are still being checked")
                                    : page.controller.showingPreviousResults
                                      ? qsTr("Saved results")
                                  : page.discoveringFiles && page.controller.duplicateGroupCount === 0
                                    ? qsTr("Finding files")
                                    : page.controller.matchingDuplicateGroupTotalCountKnown
                                      && page.controller.matchingDuplicateGroupTotalCount > 0
                                      ? page.controller.formatCountForUi(
                                            page.controller.matchingDuplicateGroupTotalCount)
                                      : ""
                    }

                    Rectangle {
                        id: reviewViewModeToggle
                        objectName: "reviewViewModeToggle"
                        readonly property string currentMode: page.viewMode
                        implicitWidth: viewModeRow.implicitWidth + 4
                        implicitHeight: 32
                        radius: FluentTheme.controlRadius
                        color: FluentTheme.surfaceSecondary
                        border.width: 1
                        border.color: FluentTheme.stroke
                        Accessible.role: Accessible.ToolBar
                        Accessible.name: qsTr("View mode")

                        Row {
                            id: viewModeRow
                            anchors.centerIn: parent
                            spacing: 2

                            SegmentedButton {
                                id: viewModeListButton
                                objectName: "viewModeListButton"
                                active: page.viewMode === "list"
                                glyph: FluentTheme.glyphViewAll
                                text: qsTr("List")
                                accessibleDescriptionText: qsTr("Show duplicate groups in a compact list")
                                onClicked: page.setViewMode("list")
                            }

                            SegmentedButton {
                                id: viewModeGridButton
                                objectName: "viewModeGridButton"
                                active: page.viewMode === "grid"
                                showGridGlyph: true
                                text: qsTr("Grid")
                                accessibleDescriptionText: qsTr("Show duplicate groups as a media gallery grid")
                                onClicked: page.setViewMode("grid")
                            }
                        }
                    }
                }

                // Single inline filter / sort / pagination row on wide panes; wraps cleanly when narrow.
                Flow {
                    id: reviewFilterBar
                    objectName: "reviewFilterBar"
                    Layout.fillWidth: true
                    Layout.leftMargin: FluentTheme.space8
                    Layout.rightMargin: FluentTheme.space4
                    spacing: FluentTheme.space8

                    Rectangle {
                        id: mediaFilterSegmented
                        objectName: "mediaFilterSegmented"
                        readonly property bool filterEnabled: page.mediaFilterEnabled
                        width: mediaFilterRow.implicitWidth + 4
                        height: 32
                        radius: FluentTheme.controlRadius
                        color: FluentTheme.surfaceSecondary
                        border.width: 1
                        border.color: FluentTheme.stroke
                        Accessible.role: Accessible.ToolBar
                        Accessible.name: qsTr("Media filter")

                        Row {
                            id: mediaFilterRow
                            anchors.centerIn: parent
                            spacing: 2

                            SegmentedButton {
                                objectName: "mediaFilterAllButton"
                                active: page.controller.mediaMode === 0
                                enabled: page.mediaFilterEnabled
                                text: qsTr("All")
                                accessibleDescriptionText: qsTr("Show photos and videos")
                                onClicked: page.controller.mediaMode = 0
                            }

                            SegmentedButton {
                                objectName: "mediaFilterPhotosButton"
                                active: page.controller.mediaMode === 1
                                enabled: page.mediaFilterEnabled
                                text: qsTr("Photos")
                                accessibleDescriptionText: qsTr("Show photos only")
                                onClicked: page.controller.mediaMode = 1
                            }

                            SegmentedButton {
                                objectName: "mediaFilterVideosButton"
                                active: page.controller.mediaMode === 2
                                enabled: page.mediaFilterEnabled
                                text: qsTr("Videos")
                                accessibleDescriptionText: qsTr("Show videos only")
                                onClicked: page.controller.mediaMode = 2
                            }
                        }
                    }

                    ComboBox {
                        id: groupSortCombo
                        objectName: "groupSortCombo"
                        width: masterPane.width >= 760 ? 148 : 132
                        height: 32
                        model: page.sortOptions
                        textRole: "label"
                        valueRole: "value"
                        displayText: page.sortDisplayTextForMode(page.controller.groupSort)
                        font.family: FluentTheme.fontFamily
                        font.pixelSize: FluentTheme.fontCaption
                        Accessible.name: qsTr("Sort duplicate groups")
                        Accessible.description: qsTr("Choose the order of duplicate groups")
                        Component.onCompleted: currentIndex = page.sortComboIndexForMode(
                                                   page.controller.groupSort)
                        onActivated: function(index) {
                            const selected = page.sortOptions[index]
                            if (selected !== undefined) {
                                page.preserveScrollPosition()
                                page.controller.groupSort = selected.value
                            }
                            currentIndex = page.sortComboIndexForMode(page.controller.groupSort)
                        }
                    }

                    Row {
                        id: copiesFilterRow
                        height: 32
                        spacing: FluentTheme.space4

                        Text {
                            anchors.verticalCenter: parent.verticalCenter
                            text: qsTr("Copies ≥")
                            color: FluentTheme.textSecondary
                            font.family: FluentTheme.fontFamily
                            font.pixelSize: FluentTheme.fontCaption
                        }

                        TextField {
                            id: minimumCopiesField
                            objectName: "minimumDuplicateCopiesField"
                            anchors.verticalCenter: parent.verticalCenter
                            width: 52
                            implicitHeight: 32
                            placeholderText: qsTr("Any")
                            font.family: FluentTheme.fontFamily
                            font.pixelSize: FluentTheme.fontCaption
                            font.features: FluentTheme.fontFeaturesTabular
                            inputMethodHints: Qt.ImhDigitsOnly
                            selectByMouse: true
                            Accessible.name: qsTr("Minimum number of copies")
                            Accessible.description: qsTr("Optional. Enter a number of 2 or more.")
                            Component.onCompleted: text = page.copiesFilterActive
                                ? String(page.controller.minimumDuplicateCopies) : ""
                            onTextEdited: {
                                copiesFilterDebounce.stop()
                                if (page.copiesInputValid)
                                    copiesFilterDebounce.restart()
                            }
                        }

                        FluentButton {
                            objectName: "clearMinimumDuplicateCopiesButton"
                            anchors.verticalCenter: parent.verticalCenter
                            kind: "subtle"
                            text: qsTr("Clear")
                            implicitHeight: 30
                            visible: page.anyFilterActive
                            enabled: page.anyFilterActive
                            Accessible.name: qsTr("Clear filters")
                            onClicked: page.clearAllFilters()
                        }
                    }

                    Row {
                        id: paginationBar
                        objectName: "duplicateGroupPaginationBar"
                        height: 32
                        visible: page.copiesFilterActive
                                 || page.searchFilterActive
                                 || page.controller.duplicateGroupsCanLoadPrevious
                                 || page.controller.duplicateGroupsCanLoadMore
                                 || page.controller.duplicateGroupsLoadingMore
                        spacing: FluentTheme.space4

                        Text {
                            objectName: "duplicateGroupPaginationSummary"
                            anchors.verticalCenter: parent.verticalCenter
                            width: Math.min(
                                implicitWidth,
                                Math.max(0, Math.min(masterPane.width >= 760 ? 260 : 112,
                                                     reviewFilterBar.width - 72)))
                            text: {
                                if (page.controller.duplicateGroupsLoadingMore)
                                    return qsTr("Loading more…")
                                if (!page.controller.matchingDuplicateGroupTotalCountKnown)
                                    return qsTr("Loading…")
                                const rangeStart = page.controller.formatCountForUi(
                                    page.controller.duplicateGroupPageStart)
                                const rangeEnd = page.controller.formatCountForUi(
                                    page.controller.duplicateGroupCount === 0
                                    ? 0
                                    : page.controller.duplicateGroupPageStart
                                      + page.controller.duplicateGroupCount - 1)
                                const total = page.controller.formatCountForUi(
                                    page.controller.matchingDuplicateGroupTotalCount)
                                return masterPane.width >= 760
                                       ? qsTr("%1–%2 of %3 duplicate groups")
                                         .arg(rangeStart).arg(rangeEnd).arg(total)
                                       : qsTr("%1–%2 of %3")
                                         .arg(rangeStart).arg(rangeEnd).arg(total)
                            }
                            color: FluentTheme.textSecondary
                            font.family: FluentTheme.fontFamily
                            font.pixelSize: FluentTheme.fontCaption
                            font.features: FluentTheme.fontFeaturesTabular
                            elide: Text.ElideRight
                            Accessible.name: text
                        }

                        FluentButton {
                            objectName: "loadPreviousDuplicateGroupsButton"
                            anchors.verticalCenter: parent.verticalCenter
                            kind: "subtle"
                            iconOnly: true
                            implicitWidth: 28
                            implicitHeight: 28
                            text: qsTr("Previous groups")
                            enabled: page.controller.duplicateGroupsCanLoadPrevious
                                     && !page.controller.duplicateGroupsLoadingMore
                            accessibleDescription: qsTr("Show the previous groups")
                            onClicked: page.controller.loadPreviousDuplicateGroups()

                            FluentIcon {
                                anchors.centerIn: parent
                                glyph: FluentTheme.glyphChevronRightSmall
                                size: 11
                                rotation: 180
                                color: parent.enabled
                                       ? FluentTheme.textPrimary : FluentTheme.textDisabled
                            }
                        }

                        FluentButton {
                            objectName: "loadMoreDuplicateGroupsButton"
                            anchors.verticalCenter: parent.verticalCenter
                            kind: "subtle"
                            iconOnly: true
                            implicitWidth: 28
                            implicitHeight: 28
                            text: page.controller.duplicateGroupsLoadingMore
                                  ? qsTr("Loading…") : qsTr("Next groups")
                            enabled: page.controller.duplicateGroupsCanLoadMore
                                     && !page.controller.duplicateGroupsLoadingMore
                            accessibleDescription: qsTr("Show the next groups")
                            onClicked: page.controller.loadMoreDuplicateGroups()

                            FluentIcon {
                                anchors.centerIn: parent
                                glyph: FluentTheme.glyphChevronRightSmall
                                size: 11
                                color: parent.enabled
                                       ? FluentTheme.textPrimary : FluentTheme.textDisabled
                            }
                        }
                    }
                }

                Text {
                    objectName: "minimumDuplicateCopiesError"
                    Layout.fillWidth: true
                    Layout.leftMargin: FluentTheme.space8
                    visible: !page.copiesInputValid
                    text: qsTr("Enter a number of 2 or more.")
                    color: FluentTheme.warning
                    font.family: FluentTheme.fontFamily
                    font.pixelSize: FluentTheme.fontCaption
                    wrapMode: Text.Wrap
                    Accessible.name: text
                }

                Rectangle {
                    objectName: "duplicateGroupsLoadBanner"
                    Layout.fillWidth: true
                    Layout.preferredHeight: duplicateGroupsLoadStateRow.implicitHeight
                                            + FluentTheme.space8 * 2
                    visible: page.duplicateGroupsLoadInProgress
                             || page.duplicateGroupsLoadFailed
                             || page.duplicateGroupsLoadDeferred
                    radius: FluentTheme.controlRadius
                    color: page.duplicateGroupsLoadFailed ? FluentTheme.warningBackground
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
                            visible: page.duplicateGroupsLoadInProgress
                            running: visible
                            Accessible.name: qsTr("Loading duplicate groups")
                        }

                        FluentIcon {
                            visible: !page.duplicateGroupsLoadInProgress
                            glyph: page.duplicateGroupsLoadFailed ? FluentTheme.glyphWarning
                                                                  : FluentTheme.glyphInfo
                            color: page.duplicateGroupsLoadFailed ? FluentTheme.warning
                                                                  : FluentTheme.accent
                            Accessible.ignored: !visible
                            Accessible.name: page.duplicateGroupsLoadFailed
                                             ? qsTr("Error") : qsTr("Info")
                        }

                        Text {
                            objectName: "duplicateGroupsLoadStatusText"
                            Layout.fillWidth: true
                            text: page.duplicateGroupsLoadBannerText()
                            color: FluentTheme.textPrimary
                            font.family: FluentTheme.fontFamily
                            font.pixelSize: FluentTheme.fontBody
                            elide: Text.ElideRight
                            Accessible.name: qsTr("Duplicate group loading status")
                            Accessible.description: text
                        }

                        FluentButton {
                            objectName: "loadDeferredDuplicateGroupsButton"
                            visible: page.duplicateGroupsLoadDeferred
                            text: qsTr("Load results")
                            enabled: visible
                            accessibleDescription: qsTr("Show results found so far while the scan continues")
                            onClicked: {
                                if (page.controller.retryDuplicateGroupsLoad !== undefined)
                                    page.controller.retryDuplicateGroupsLoad()
                            }
                        }

                        FluentButton {
                            objectName: "retryDuplicateGroupsLoadButton"
                            visible: page.duplicateGroupsLoadFailed
                            iconGlyph: FluentTheme.glyphRefresh
                            text: qsTr("Try again")
                            enabled: visible
                            accessibleDescription: qsTr("Try loading the duplicate groups again")
                            onClicked: {
                                if (page.controller.retryDuplicateGroupsLoad !== undefined)
                                    page.controller.retryDuplicateGroupsLoad()
                            }
                        }
                    }
                }

                Item {
                    Layout.fillWidth: true
                    Layout.fillHeight: true
                    clip: true

                    // List view mode (60 px rows, reuseItems: true, 44x44 thumbnail + video badge).
                    ListView {
                        id: groupsList
                        objectName: "groupsListView"
                        anchors.fill: parent
                        visible: page.viewMode === "list"
                        model: page.viewMode === "list"
                               ? page.controller.duplicateGroupModel : null
                        bottomMargin: page.stagingDockClearance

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
                                const maxY = Math.max(0, groupsList.contentHeight
                                                      + groupsList.bottomMargin
                                                      - groupsList.height)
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
                        onWidthChanged: viewportReport.restart()
                        onCountChanged: viewportReport.restart()
                        onModelChanged: {
                            restorePreservedScrollPosition()
                            viewportReport.restart()
                        }

                        ScrollBar.vertical: FluentScrollBar { policy: ScrollBar.AsNeeded }

                        delegate: ItemDelegate {
                            id: groupDelegate
                            required property var modelData
                            readonly property string reconciliationKey: modelData.key
                            onReconciliationKeyChanged: viewportReport.restart()
                            Component.onCompleted: viewportReport.restart()
                            ListView.onReused: {
                                listGroupMarkCheck.checkState = Qt.binding(function() {
                                    return groupDelegate.modelData.groupMarkState
                                })
                                viewportReport.restart()
                            }

                            readonly property bool selected:
                                page.controller.selectedGroupKey === groupDelegate.modelData.key
                            readonly property bool isVideo:
                                groupDelegate.modelData.mediaLabel === "Video"

                            objectName: "duplicateGroupDelegate"
                            width: groupsList.width
                            height: 60
                            leftPadding: FluentTheme.space8
                            rightPadding: FluentTheme.space12
                            topPadding: 0
                            bottomPadding: 0
                            hoverEnabled: true
                            focusPolicy: Qt.StrongFocus
                            Accessible.name: qsTr("%1 duplicate group, %2 files, %3 total, %4 can be freed")
                                             .arg(modelData.sampleName)
                                             .arg(page.controller.formatCountForUi(
                                                      modelData.occurrences))
                                             .arg(modelData.totalSizeHuman)
                                             .arg(modelData.reclaimableSizeHuman)
                            Accessible.description: modelData.samplePath
                            onClicked: {
                                page.preserveScrollPosition()
                                page.controller.selectGroup(modelData.key)
                            }

                            background: Rectangle {
                                x: FluentTheme.space4
                                width: parent.width - FluentTheme.space8
                                height: parent.height
                                radius: FluentTheme.controlRadius
                                color: groupDelegate.selected
                                       ? FluentTheme.selectionFill
                                       : groupDelegate.down ? FluentTheme.surfacePressed
                                                            : groupDelegate.hovered
                                                              ? FluentTheme.surfaceHover
                                                              : "transparent"
                                border.width: groupDelegate.visualFocus ? 2 : 0
                                border.color: FluentTheme.accent

                                Rectangle {
                                    visible: groupDelegate.selected
                                    anchors.verticalCenter: parent.verticalCenter
                                    width: 3
                                    height: 18
                                    radius: 1.5
                                    color: FluentTheme.accent
                                }
                            }

                            contentItem: RowLayout {
                                spacing: FluentTheme.space12

                                Item {
                                    Layout.preferredWidth: 28
                                    Layout.preferredHeight: 28

                                    CheckBox {
                                        id: listGroupMarkCheck
                                        objectName: "groupMarkCheck"
                                        anchors.centerIn: parent
                                        padding: 0
                                        tristate: true
                                        visible: page.controller.bulkMarkPendingGroupKey
                                                 !== groupDelegate.modelData.key
                                        enabled: page.canEditTrashMarks
                                                 && !page.controller.bulkMarkInProgress
                                        checkState: groupDelegate.modelData.groupMarkState
                                        Accessible.name: qsTr("Select extra copies of %1 for removal")
                                                         .arg(groupDelegate.modelData.sampleName)
                                        Accessible.description: enabled
                                                                ? qsTr("Selects the extra copies and keeps one")
                                                                : qsTr("Not available while results are updating")
                                        nextCheckState: function() {
                                            return groupDelegate.modelData.groupMarkState
                                        }
                                        onClicked: {
                                            const targetMarked =
                                                groupDelegate.modelData.groupMarkState === Qt.Unchecked
                                            checkState = Qt.binding(function() {
                                                return groupDelegate.modelData.groupMarkState
                                            })
                                            page.preserveScrollPosition()
                                            page.controller.setGroupMarkedForTrash(
                                                groupDelegate.modelData.key,
                                                targetMarked)
                                        }
                                    }

                                    BusyIndicator {
                                        objectName: "groupMarkBusyIndicator"
                                        anchors.centerIn: parent
                                        width: 20
                                        height: 20
                                        padding: 0
                                        visible: page.controller.bulkMarkPendingGroupKey
                                                 === groupDelegate.modelData.key
                                        running: visible
                                        Accessible.name: qsTr("Loading duplicate group details")
                                    }
                                }

                                Rectangle {
                                    Layout.preferredWidth: 44
                                    Layout.preferredHeight: 44
                                    radius: FluentTheme.controlRadius
                                    color: FluentTheme.surfaceSecondary
                                    clip: true

                                    ThumbnailPreview {
                                        objectName: "groupThumbnail"
                                        anchors.fill: parent
                                        thumbnailId: groupDelegate.modelData.sampleThumbnailId
                                        thumbnailVersion: groupDelegate.modelData.sampleThumbnailVersion
                                        thumbnailGeneration: groupDelegate.modelData.sampleThumbnailGeneration
                                        targetWidth: 128
                                        targetHeight: 128
                                        accessibleName: qsTr("Preview for %1")
                                                        .arg(groupDelegate.modelData.sampleName)
                                        mediaLabel: groupDelegate.modelData.mediaLabel
                                        compact: true
                                    }

                                    Rectangle {
                                        objectName: "groupVideoBadge"
                                        anchors.right: parent.right
                                        anchors.bottom: parent.bottom
                                        anchors.margins: 2
                                        width: 16
                                        height: 16
                                        radius: 4
                                        color: FluentTheme.mediaBadgeBg
                                        visible: groupDelegate.isVideo

                                        FluentIcon {
                                            anchors.centerIn: parent
                                            glyph: FluentTheme.glyphVideo
                                            size: 10
                                            color: FluentTheme.mediaBadgeText
                                            visible: parent.visible
                                            Accessible.ignored: !visible
                                            Accessible.name: qsTr("Video")
                                        }
                                    }
                                }

                                ColumnLayout {
                                    Layout.fillWidth: true
                                    Layout.minimumWidth: 0
                                    spacing: 1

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
                                        text: page.folderOf(groupDelegate.modelData.samplePath)
                                        color: FluentTheme.textSecondary
                                        font.family: FluentTheme.fontFamily
                                        font.pixelSize: FluentTheme.fontCaption
                                        elide: Text.ElideMiddle
                                        ToolTip.visible: listPathHover.hovered
                                        ToolTip.text: groupDelegate.modelData.samplePath
                                        HoverHandler { id: listPathHover }
                                    }
                                }

                                Text {
                                    objectName: "duplicateGroupCopiesText"
                                    Layout.preferredWidth: 72
                                    text: qsTr("%1 copies").arg(
                                              page.controller.formatCountForUi(
                                                  groupDelegate.modelData.occurrences))
                                    color: FluentTheme.textSecondary
                                    font.family: FluentTheme.fontFamily
                                    font.pixelSize: FluentTheme.fontCaption
                                    font.features: FluentTheme.fontFeaturesTabular
                                    horizontalAlignment: Text.AlignRight
                                    elide: Text.ElideRight
                                }

                                Text {
                                    objectName: "duplicateGroupReclaimableText"
                                    Layout.preferredWidth: 88
                                    text: groupDelegate.modelData.reclaimableSizeHuman
                                    color: FluentTheme.accent
                                    font.family: FluentTheme.fontFamily
                                    font.pixelSize: FluentTheme.fontBody
                                    font.weight: Font.DemiBold
                                    font.features: FluentTheme.fontFeaturesTabular
                                    horizontalAlignment: Text.AlignRight
                                    elide: Text.ElideLeft
                                    ToolTip.visible: listReclaimHover.hovered
                                    ToolTip.text: qsTr("Space you can free by keeping one copy of this file.")
                                    HoverHandler { id: listReclaimHover }
                                }
                            }
                        }
                    }

                    // Responsive 2/3/4-column gallery grid mode.
                    GridView {
                        id: groupsGrid
                        objectName: "groupsGridView"
                        anchors.fill: parent
                        visible: page.viewMode === "grid"
                        model: page.viewMode === "grid"
                               ? page.controller.duplicateGroupModel : null
                        bottomMargin: page.stagingDockClearance

                        readonly property int gridColumns:
                            width >= 880 ? 4 : (width >= 600 ? 3 : 2)
                        readonly property real cardGap: FluentTheme.space8
                        readonly property real thumbAspectHeight:
                            Math.round((Math.max(160, cellWidth - cardGap)) * 10 / 16)

                        cellWidth: Math.floor(Math.max(180, width - FluentTheme.space8) / gridColumns)
                        cellHeight: Math.max(168, thumbAspectHeight + 54 + cardGap)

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
                                if (generation !== groupsGrid.scrollResetGeneration)
                                    return
                                const maxY = Math.max(0, groupsGrid.contentHeight
                                                      + groupsGrid.bottomMargin
                                                      - groupsGrid.height)
                                groupsGrid.contentY = Math.max(0, Math.min(targetY, maxY))
                                groupsGrid.shouldRestoreScroll = false
                            })
                        }

                        clip: true
                        boundsBehavior: Flickable.StopAtBounds
                        keyNavigationEnabled: true

                        onContentYChanged: viewportReport.restart()
                        onHeightChanged: viewportReport.restart()
                        onWidthChanged: viewportReport.restart()
                        onCountChanged: viewportReport.restart()
                        onModelChanged: {
                            restorePreservedScrollPosition()
                            viewportReport.restart()
                        }

                        ScrollBar.vertical: FluentScrollBar { policy: ScrollBar.AsNeeded }

                        delegate: ItemDelegate {
                            id: gridCard
                            required property var modelData
                            readonly property string reconciliationKey: modelData.key
                            onReconciliationKeyChanged: viewportReport.restart()
                            Component.onCompleted: viewportReport.restart()

                            readonly property bool selected:
                                page.controller.selectedGroupKey === gridCard.modelData.key
                            readonly property bool isVideo:
                                gridCard.modelData.mediaLabel === "Video"
                            readonly property bool isMarkedOrPartial:
                                Number(gridCard.modelData.groupMarkState) !== Qt.Unchecked

                            objectName: "duplicateGroupGridCard"
                            width: groupsGrid.cellWidth
                            height: groupsGrid.cellHeight
                            padding: groupsGrid.cardGap / 2
                            hoverEnabled: true
                            focusPolicy: Qt.StrongFocus
                            Accessible.name: qsTr("%1 duplicate group, %2 files, %3 total, %4 can be freed")
                                             .arg(modelData.sampleName)
                                             .arg(page.controller.formatCountForUi(
                                                      modelData.occurrences))
                                             .arg(modelData.totalSizeHuman)
                                             .arg(modelData.reclaimableSizeHuman)
                            Accessible.description: modelData.samplePath
                            onClicked: {
                                page.preserveScrollPosition()
                                page.controller.selectGroup(modelData.key)
                            }

                            background: Item {}

                            contentItem: Rectangle {
                                radius: FluentTheme.surfaceRadius
                                color: gridCard.selected
                                       ? FluentTheme.selectionFill
                                       : gridCard.hovered
                                         ? FluentTheme.surfaceHover
                                         : FluentTheme.surface
                                border.width: gridCard.selected || gridCard.visualFocus ? 2 : 1
                                border.color: gridCard.selected || gridCard.visualFocus
                                              ? FluentTheme.accent
                                              : gridCard.hovered
                                                ? FluentTheme.strokeStrong
                                                : FluentTheme.stroke
                                clip: true

                                ColumnLayout {
                                    anchors.fill: parent
                                    anchors.margins: 1
                                    spacing: 0

                                    // 16:10 media thumbnail container.
                                    Item {
                                        Layout.fillWidth: true
                                        Layout.fillHeight: true
                                        clip: true

                                        ThumbnailPreview {
                                            objectName: "groupThumbnail"
                                            anchors.fill: parent
                                            thumbnailId: gridCard.modelData.sampleThumbnailId
                                            thumbnailVersion: gridCard.modelData.sampleThumbnailVersion
                                            thumbnailGeneration: gridCard.modelData.sampleThumbnailGeneration
                                            targetWidth: 320
                                            targetHeight: 200
                                            accessibleName: qsTr("Preview for %1")
                                                            .arg(gridCard.modelData.sampleName)
                                            mediaLabel: gridCard.modelData.mediaLabel
                                            compact: true
                                        }

                                        // Top-left frosted copy count badge ("76×").
                                        Rectangle {
                                            anchors.left: parent.left
                                            anchors.top: parent.top
                                            anchors.margins: FluentTheme.space8
                                            implicitWidth: copyBadgeText.implicitWidth + 10
                                            implicitHeight: 20
                                            radius: 10
                                            color: FluentTheme.mediaBadgeBg

                                            Text {
                                                id: copyBadgeText
                                                anchors.centerIn: parent
                                                text: qsTr("%1×").arg(
                                                          page.controller.formatCountForUi(
                                                              gridCard.modelData.occurrences))
                                                color: FluentTheme.mediaBadgeText
                                                font.family: FluentTheme.strongFontFamily
                                                font.pixelSize: 11
                                                font.features: FluentTheme.fontFeaturesTabular
                                            }
                                        }

                                        // Top-right group mark checkbox (hover/checked/selected/focus).
                                        Item {
                                            anchors.right: parent.right
                                            anchors.top: parent.top
                                            anchors.margins: FluentTheme.space4
                                            width: 28
                                            height: 28

                                            Rectangle {
                                                anchors.fill: parent
                                                radius: 6
                                                color: FluentTheme.mediaBadgeBg
                                                visible: gridGroupMarkCheck.visible
                                                         || gridMarkBusy.visible
                                                opacity: 0.65
                                            }

                                            CheckBox {
                                                id: gridGroupMarkCheck
                                                objectName: "groupMarkCheck"
                                                anchors.centerIn: parent
                                                padding: 0
                                                tristate: true
                                                visible: page.controller.bulkMarkPendingGroupKey
                                                         !== gridCard.modelData.key
                                                         && (gridCard.hovered
                                                             || gridCard.selected
                                                             || gridCard.isMarkedOrPartial
                                                             || gridCard.visualFocus
                                                             || activeFocus)
                                                enabled: page.canEditTrashMarks
                                                         && !page.controller.bulkMarkInProgress
                                                checkState: gridCard.modelData.groupMarkState
                                                Accessible.name: qsTr("Select extra copies of %1 for removal")
                                                                 .arg(gridCard.modelData.sampleName)
                                                Accessible.description: enabled
                                                                        ? qsTr("Selects the extra copies and keeps one")
                                                                        : qsTr("Not available while results are updating")
                                                nextCheckState: function() {
                                                    return gridCard.modelData.groupMarkState
                                                }
                                                onClicked: {
                                                    const targetMarked =
                                                        gridCard.modelData.groupMarkState === Qt.Unchecked
                                                    checkState = Qt.binding(function() {
                                                        return gridCard.modelData.groupMarkState
                                                    })
                                                    page.preserveScrollPosition()
                                                    page.controller.setGroupMarkedForTrash(
                                                        gridCard.modelData.key,
                                                        targetMarked)
                                                }
                                            }

                                            BusyIndicator {
                                                id: gridMarkBusy
                                                objectName: "groupMarkBusyIndicator"
                                                anchors.centerIn: parent
                                                width: 20
                                                height: 20
                                                padding: 0
                                                visible: page.controller.bulkMarkPendingGroupKey
                                                         === gridCard.modelData.key
                                                running: visible
                                                Accessible.name: qsTr("Loading duplicate group details")
                                            }
                                        }

                                        // Bottom-right crisp video icon badge ONLY (no duration strings).
                                        Rectangle {
                                            objectName: "groupVideoBadge"
                                            anchors.right: parent.right
                                            anchors.bottom: parent.bottom
                                            anchors.margins: FluentTheme.space8
                                            width: 22
                                            height: 20
                                            radius: 6
                                            color: FluentTheme.mediaBadgeBg
                                            visible: gridCard.isVideo

                                            FluentIcon {
                                                anchors.centerIn: parent
                                                glyph: FluentTheme.glyphVideo
                                                size: 11
                                                color: FluentTheme.mediaBadgeText
                                                visible: parent.visible
                                                Accessible.ignored: !visible
                                                Accessible.name: qsTr("Video")
                                            }
                                        }
                                    }

                                    // Crisp 2-line card footer.
                                    ColumnLayout {
                                        Layout.fillWidth: true
                                        Layout.preferredHeight: 50
                                        Layout.leftMargin: FluentTheme.space8
                                        Layout.rightMargin: FluentTheme.space8
                                        Layout.topMargin: FluentTheme.space4
                                        Layout.bottomMargin: FluentTheme.space4
                                        spacing: 2

                                        Text {
                                            Layout.fillWidth: true
                                            Layout.minimumWidth: 0
                                            text: gridCard.modelData.sampleName
                                            color: FluentTheme.textPrimary
                                            font.family: FluentTheme.fontFamily
                                            font.pixelSize: FluentTheme.fontCaption
                                            font.weight: Font.Medium
                                            elide: Text.ElideMiddle
                                            ToolTip.visible: cardNameHover.hovered
                                            ToolTip.text: gridCard.modelData.samplePath
                                            HoverHandler { id: cardNameHover }
                                        }

                                        RowLayout {
                                            Layout.fillWidth: true
                                            spacing: FluentTheme.space4

                                            Text {
                                                objectName: "duplicateGroupReclaimableText"
                                                text: gridCard.modelData.reclaimableSizeHuman
                                                color: FluentTheme.accent
                                                font.family: FluentTheme.fontFamily
                                                font.pixelSize: FluentTheme.fontCaption
                                                font.weight: Font.DemiBold
                                                font.features: FluentTheme.fontFeaturesTabular
                                                ToolTip.visible: cardReclaimHover.hovered
                                                ToolTip.text: qsTr("Space you can free by keeping one copy of this file.")
                                                HoverHandler { id: cardReclaimHover }
                                            }

                                            Item { Layout.fillWidth: true }

                                            Text {
                                                Layout.minimumWidth: 0
                                                text: gridCard.modelData.fileSizeHuman
                                                color: FluentTheme.textSecondary
                                                font.family: FluentTheme.fontFamily
                                                font.pixelSize: 11
                                                font.features: FluentTheme.fontFeaturesTabular
                                                elide: Text.ElideLeft
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }

                    EmptyState {
                        objectName: "duplicateGroupsEmptyState"
                        anchors.fill: parent
                        visible: (page.viewMode === "list"
                                  ? groupsList.count : groupsGrid.count) === 0
                                 && !page.controller.databaseInitializing
                                 && !page.duplicateGroupsLoadInProgress
                                 && !page.duplicateGroupsLoadFailed
                                 && !page.duplicateGroupsLoadDeferred
                                 && (!(page.copiesFilterActive || page.searchFilterActive
                                       || (page.mediaFilterActive && page.libraryHasDuplicateGroups))
                                     || page.controller.matchingDuplicateGroupTotalCountKnown)
                        glyph: page.controller.scanning
                               ? FluentTheme.glyphRefresh : FluentTheme.glyphPhoto
                        title: page.noMatchingGroups ? qsTr("No groups match this filter")
                               : page.controller.scanning ? qsTr("Scanning for duplicates")
                               : qsTr("No duplicate groups yet")
                        description: page.noMatchingGroups
                                     ? (page.searchFilterActive
                                        ? qsTr("Try a different search term or clear your filters.")
                                        : page.copiesFilterActive
                                          ? qsTr("Lower the minimum copy count or clear your filters.")
                                          : page.controller.mediaMode === 1
                                            ? qsTr("No duplicate photos found in this library. Switch to All media or clear the filter.")
                                            : qsTr("No duplicate videos found in this library. Switch to All media or clear the filter."))
                                     : page.controller.scanning
                                     ? qsTr("Duplicates appear here as they are found.")
                                     : qsTr("Add a folder, then start a scan.")
                        actionText: page.noMatchingGroups && page.canClearMatchingFilter
                                    ? qsTr("Clear filter") : ""
                        onActionTriggered: page.clearAllFilters()
                    }
                }
            }
        }

        // Right inspector slot (hosts GroupInspectorPane).
        Item {
            id: inspectorContainer
            objectName: "reviewInspectorSlot"
            SplitView.fillWidth: true
            SplitView.fillHeight: true
            SplitView.minimumWidth: 320
            clip: true

            Item {
                id: inspectorContent
                anchors.fill: parent
                anchors.bottomMargin: page.inspectorBottomClearance
            }
        }
    }
}
