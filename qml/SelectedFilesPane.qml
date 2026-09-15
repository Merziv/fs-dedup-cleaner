pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

Item {
    id: pane

    required property var controller
    required property bool canEditTrashMarks
    required property real availableWidth

    signal confirmTrashRequested()
    signal resolveTrashHistoryRequested()
    signal preserveGroupScrollRequested()

    objectName: "selectedFilesPane"
    clip: true
    readonly property bool effectiveGroupByLocation:
        controller.selectedGroupByLocationEnabled
        && controller.selectedGroupLocationsError.length === 0
    readonly property bool selectedGroupDetailsLoading:
        pane.controller.selectedGroupDetailsLoading !== undefined
        && pane.controller.selectedGroupDetailsLoading
    readonly property int selectedGroupLoadPhase:
        pane.controller.selectedGroupLoadPhase !== undefined
        ? pane.controller.selectedGroupLoadPhase : 0
    readonly property bool selectedGroupLoadInProgress:
        pane.controller.selectedGroupLoadInProgress !== undefined
        && pane.controller.selectedGroupLoadInProgress
    readonly property string selectedGroupLoadStatus:
        pane.controller.selectedGroupLoadStatus !== undefined
        ? pane.controller.selectedGroupLoadStatus : ""
    readonly property string selectedGroupDetailsError:
        pane.controller.selectedGroupDetailsError !== undefined
        ? pane.controller.selectedGroupDetailsError : ""
    readonly property bool selectedGroupDetailsFailed:
        pane.selectedGroupDetailsError.length > 0
        || pane.selectedGroupLoadPhase === 5

    function selectedGroupDetailsStateText() {
        if (pane.selectedGroupLoadStatus.length > 0)
            return pane.selectedGroupLoadStatus
        return pane.selectedGroupDetailsFailed
                ? qsTr("Couldn't load this group: %1")
                  .arg(pane.selectedGroupDetailsError)
                : qsTr("Loading group…")
    }

    function fileCountText(count) {
        return qsTr("%1 %2")
                .arg(pane.controller.formatCountForUi(count))
                .arg(count === 1 ? qsTr("file") : qsTr("files"))
    }

    function locationCountText(count) {
        return qsTr("%1 %2")
                .arg(pane.controller.formatCountForUi(count))
                .arg(count === 1 ? qsTr("location") : qsTr("locations"))
    }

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

    function selectedFilesSubtitle() {
        const total = pane.controller.selectedGroupFileCount
        if (total <= 0)
            return qsTr("0 files")
        if (pane.controller.selectedGroupLocationsLoading)
            return qsTr("%1 · Counting locations…").arg(fileCountText(total))
        if (pane.controller.selectedGroupLocationsError.length > 0) {
            return pane.controller.selectedFilesPartial
                    ? qsTr("Showing %1 of %2")
                      .arg(pane.controller.formatCountForUi(
                               pane.controller.selectedFileCount))
                      .arg(fileCountText(total))
                    : fileCountText(total)
        }

        const locations = locationCountText(pane.controller.selectedGroupLocationCount)
        if (pane.effectiveGroupByLocation)
            return qsTr("%1 in %2").arg(fileCountText(total)).arg(locations)
        if (pane.controller.selectedFilesPartial) {
            return qsTr("Showing %1 of %2 in %3")
                    .arg(pane.controller.formatCountForUi(
                             pane.controller.selectedFileCount))
                    .arg(fileCountText(total))
                    .arg(locations)
        }
        return qsTr("%1 in %2").arg(fileCountText(total)).arg(locations)
    }

    // The file shown in the preview panel.  In the flat list it follows the
    // list's current row; in location sections it is the last activated row.
    property var focusedLocationFile: null
    readonly property var previewFile: pane.effectiveGroupByLocation
                                       ? pane.focusedLocationFile
                                       : selectedFilesList.currentItem
                                         ? (selectedFilesList.currentItem as SelectedFileRow).fileData
                                         : null
    readonly property bool showPreviewPanel: !!pane.previewFile && pane.width >= 760

    Connections {
        target: pane.controller
        function onSelectedGroupChanged() { pane.focusedLocationFile = null }
    }

    // One copy of the selected duplicate.  Copies are identical, so the row
    // leads with where the file lives and what will happen to it.
    component SelectedFileRow: ItemDelegate {
        id: fileRow

        required property var fileData
        property bool current: false

        signal activatedRow()

        readonly property string statusText: fileData.markedForTrash
                                             ? qsTr("Marked for removal")
                                             : fileData.recommendedKeepCandidate
                                               ? qsTr("Suggested keep")
                                               : !fileData.canTrash
                                                 ? fileData.trashEligibilityLabel
                                                 : fileData.isNewestOccurrence
                                                   ? qsTr("Newest copy") : ""
        readonly property color statusColor: fileData.markedForTrash
                                             ? FluentTheme.danger
                                             : fileData.recommendedKeepCandidate
                                               ? FluentTheme.success
                                               : FluentTheme.textSecondary

        height: 56
        leftPadding: FluentTheme.space8
        rightPadding: FluentTheme.space8
        topPadding: 0
        bottomPadding: 0
        hoverEnabled: true
        focusPolicy: Qt.StrongFocus
        Accessible.name: qsTr("File %1, %2").arg(fileData.name).arg(fileData.sizeHuman)
        Accessible.description: fileData.path
        onClicked: fileRow.activatedRow()
        onDoubleClicked: pane.controller.openFile(fileRow.fileData.path)

        background: Rectangle {
            radius: FluentTheme.controlRadius
            color: fileRow.current
                   ? FluentTheme.selectionFill
                   : fileRow.down ? FluentTheme.surfacePressed
                                  : fileRow.hovered ? FluentTheme.surfaceHover : "transparent"
            border.width: fileRow.visualFocus ? 2 : 0
            border.color: FluentTheme.accent

            Rectangle {
                visible: fileRow.current
                anchors.verticalCenter: parent.verticalCenter
                width: 3
                height: 16
                radius: 1.5
                color: FluentTheme.accent
            }
        }

        contentItem: RowLayout {
            spacing: FluentTheme.space12

            CheckBox {
                id: fileMarkCheck
                objectName: "fileMarkCheck"
                padding: 0
                // The label stays the accessible name; the status column
                // shows the outcome, so it is not repeated beside the box.
                text: pane.controller.scanning
                      ? qsTr("Can't change during a scan")
                      : !fileRow.fileData.canTrash
                        ? fileRow.fileData.trashEligibilityLabel
                        : checked ? qsTr("Marked for removal") : qsTr("Mark for removal")
                contentItem: Item {
                    implicitWidth: fileMarkCheck.indicator ? fileMarkCheck.indicator.implicitWidth : 20
                    implicitHeight: fileMarkCheck.indicator ? fileMarkCheck.indicator.implicitHeight : 20
                }
                checked: fileRow.fileData.markedForTrash
                enabled: pane.canEditTrashMarks
                         && fileRow.fileData.exactDuplicateVerified
                         && fileRow.fileData.canTrash
                Accessible.description: enabled
                                        ? qsTr("Mark or unmark this confirmed duplicate for the Recycle Bin")
                                        : fileRow.fileData.trashEligibilityReason
                ToolTip.visible: hovered && !enabled
                ToolTip.delay: 600
                ToolTip.text: text
                onClicked: {
                    pane.preserveGroupScrollRequested()
                    pane.controller.setFileMarkedForTrash(fileRow.fileData.path, checked)
                }
            }

            Rectangle {
                Layout.preferredWidth: 40
                Layout.preferredHeight: 40
                radius: FluentTheme.controlRadius
                color: FluentTheme.surfaceSecondary
                clip: true

                ThumbnailPreview {
                    objectName: "selectedFileThumbnail"
                    anchors.fill: parent
                    thumbnailId: fileRow.fileData.thumbnailId
                    thumbnailVersion: fileRow.fileData.thumbnailVersion
                    thumbnailGeneration: fileRow.fileData.thumbnailGeneration
                    targetWidth: 112
                    targetHeight: 112
                    accessibleName: qsTr("Preview for %1").arg(fileRow.fileData.name)
                    mediaLabel: fileRow.fileData.mediaLabel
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
                    text: fileRow.fileData.name
                    color: FluentTheme.textPrimary
                    font.family: FluentTheme.fontFamily
                    font.pixelSize: FluentTheme.fontBody
                    elide: Text.ElideMiddle
                }

                Text {
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    text: fileRow.fileData.directory
                    color: FluentTheme.textSecondary
                    font.family: FluentTheme.fontFamily
                    font.pixelSize: FluentTheme.fontCaption
                    elide: Text.ElideMiddle
                    ToolTip.visible: directoryHover.hovered
                    ToolTip.text: fileRow.fileData.path
                    HoverHandler { id: directoryHover }
                }
            }

            Text {
                Layout.preferredWidth: 132
                visible: fileRow.width >= 620
                text: fileRow.fileData.modifiedHuman
                color: FluentTheme.textSecondary
                font.family: FluentTheme.fontFamily
                font.pixelSize: FluentTheme.fontCaption
                horizontalAlignment: Text.AlignRight
                elide: Text.ElideLeft
            }

            Text {
                Layout.preferredWidth: 136
                text: fileRow.statusText
                color: fileRow.statusColor
                font.family: FluentTheme.fontFamily
                font.pixelSize: FluentTheme.fontCaption
                font.weight: fileRow.fileData.markedForTrash
                             || fileRow.fileData.recommendedKeepCandidate
                             ? Font.DemiBold : Font.Normal
                horizontalAlignment: Text.AlignRight
                elide: Text.ElideRight
                ToolTip.visible: statusHover.hovered
                ToolTip.delay: 400
                ToolTip.text: qsTr("Oldest rank %1 · %2 confidence")
                              .arg(fileRow.fileData.oldestRank)
                              .arg(fileRow.fileData.oldestConfidence)
                              + (fileRow.fileData.oldestReasonSummary
                                 ? "\n" + fileRow.fileData.oldestReasonSummary : "")
                HoverHandler { id: statusHover }
            }

            FluentButton {
                kind: "subtle"
                iconOnly: true
                iconGlyph: FluentTheme.glyphOpenFile
                text: qsTr("Open file")
                accessibleDescription: qsTr("Open %1").arg(fileRow.fileData.name)
                onClicked: pane.controller.openFile(fileRow.fileData.path)
            }

            FluentButton {
                kind: "subtle"
                iconOnly: true
                iconGlyph: FluentTheme.glyphFolderOpen
                text: qsTr("Show in folder")
                accessibleDescription: qsTr("Open the folder containing %1").arg(fileRow.fileData.name)
                onClicked: pane.controller.openContainingFolder(fileRow.fileData.path)
            }
        }
    }

    ColumnLayout {
        anchors.top: parent.top
        anchors.bottom: parent.bottom
        anchors.left: parent.left
        width: Math.max(0, Math.min(pane.width, pane.availableWidth)
                        - FluentTheme.space8 * 2)
        anchors.leftMargin: FluentTheme.space8
        anchors.topMargin: FluentTheme.space4
        spacing: FluentTheme.space4

        RowLayout {
            Layout.fillWidth: true
            Layout.minimumWidth: 0
            Layout.preferredHeight: 40
            Layout.leftMargin: FluentTheme.space8
            clip: true
            spacing: FluentTheme.space8

            SectionHeader {
                objectName: "selectedFilesSectionHeader"
                Layout.fillWidth: true
                inline: true
                title: qsTr("Files in group")
                subtitle: pane.selectedFilesSubtitle()
            }

            Text {
                text: qsTr("Group by location")
                color: locationToggle.enabled ? FluentTheme.textPrimary : FluentTheme.textDisabled
                font.family: FluentTheme.fontFamily
                font.pixelSize: FluentTheme.fontBody
            }

            FluentToggle {
                id: locationToggle
                objectName: "groupByLocationToggle"
                checked: pane.controller.selectedGroupByLocationEnabled
                enabled: pane.controller.selectedGroupFileCount > 0
                         && !pane.selectedGroupLoadInProgress
                accessibleName: qsTr("Group selected duplicate files by location")
                accessibleDescription: qsTr("Show files grouped by folder")
                onUserToggled: function(value) {
                    pane.controller.setSelectedGroupByLocationEnabled(value)
                }
            }

            ComboBox {
                objectName: "fileSortCombo"
                Layout.preferredWidth: 152
                Layout.leftMargin: FluentTheme.space8
                model: [
                    qsTr("Newest first"),
                    qsTr("Oldest first"),
                    qsTr("Name A–Z"),
                    qsTr("Name Z–A"),
                    qsTr("Largest first")
                ]
                currentIndex: pane.controller.fileSort
                Accessible.name: qsTr("Sort files in selected group")
                onActivated: pane.controller.fileSort = currentIndex
            }
        }

        Rectangle {
            objectName: "selectedGroupDetailsStateBanner"
            Layout.fillWidth: true
            Layout.preferredHeight: selectedGroupDetailsStateRow.implicitHeight
                                    + FluentTheme.space8 * 2
            visible: pane.controller.selectedGroupKey.length > 0
                     && (pane.selectedGroupLoadInProgress
                         || pane.selectedGroupDetailsFailed)
            radius: FluentTheme.controlRadius
            color: pane.selectedGroupDetailsFailed ? FluentTheme.warningBackground
                                                   : FluentTheme.surface
            border.width: 1
            border.color: FluentTheme.stroke

            RowLayout {
                id: selectedGroupDetailsStateRow
                anchors.fill: parent
                anchors.leftMargin: FluentTheme.space12
                anchors.rightMargin: FluentTheme.space8
                spacing: FluentTheme.space12

                BusyIndicator {
                    objectName: "selectedGroupDetailsBusyIndicator"
                    Layout.preferredWidth: 20
                    Layout.preferredHeight: 20
                    padding: 0
                    visible: pane.selectedGroupLoadInProgress
                    running: visible
                    Accessible.name: qsTr("Loading selected duplicate group")
                }

                FluentIcon {
                    visible: !pane.selectedGroupLoadInProgress
                    glyph: FluentTheme.glyphWarning
                    color: FluentTheme.warning
                }

                Text {
                    objectName: "selectedGroupDetailsStatusText"
                    Layout.fillWidth: true
                    text: pane.selectedGroupDetailsStateText()
                    color: FluentTheme.textPrimary
                    font.family: FluentTheme.fontFamily
                    font.pixelSize: FluentTheme.fontBody
                    elide: Text.ElideRight
                    Accessible.name: qsTr("Selected group loading status")
                    Accessible.description: text
                }

                FluentButton {
                    objectName: "retrySelectedGroupDetailsButton"
                    visible: pane.selectedGroupDetailsFailed
                    iconGlyph: FluentTheme.glyphRefresh
                    text: qsTr("Try again")
                    enabled: visible
                    accessibleDescription: qsTr("Try loading this group again")
                    onClicked: {
                        if (pane.controller.retrySelectedGroupDetails !== undefined)
                            pane.controller.retrySelectedGroupDetails()
                    }
                }
            }
        }

        Rectangle {
            objectName: "selectedLocationsErrorBanner"
            Layout.fillWidth: true
            Layout.preferredHeight: locationErrorRow.implicitHeight + FluentTheme.space8 * 2
            visible: pane.controller.selectedGroupLocationsError.length > 0
            radius: FluentTheme.controlRadius
            color: FluentTheme.warningBackground
            border.width: 1
            border.color: FluentTheme.stroke

            RowLayout {
                id: locationErrorRow
                anchors.fill: parent
                anchors.leftMargin: FluentTheme.space12
                anchors.rightMargin: FluentTheme.space8
                spacing: FluentTheme.space12

                FluentIcon {
                    glyph: FluentTheme.glyphWarning
                    color: FluentTheme.warning
                }

                Text {
                    objectName: "selectedLocationsErrorText"
                    Layout.fillWidth: true
                    text: qsTr("Couldn't load folders: %1")
                          .arg(pane.controller.selectedGroupLocationsError)
                    color: FluentTheme.textPrimary
                    font.family: FluentTheme.fontFamily
                    font.pixelSize: FluentTheme.fontBody
                    elide: Text.ElideRight
                    ToolTip.visible: locationErrorHover.hovered
                    ToolTip.text: text
                    HoverHandler { id: locationErrorHover }
                }

                FluentButton {
                    objectName: "retrySelectedGroupLocationsButton"
                    iconGlyph: FluentTheme.glyphRefresh
                    text: qsTr("Try again")
                    accessibleDescription: qsTr("Try loading the folders for this group again")
                    onClicked: pane.controller.retrySelectedGroupLocations()
                }
            }
        }

        RowLayout {
            Layout.fillWidth: true
            Layout.fillHeight: true
            spacing: FluentTheme.space12

            // One preview for the group: every copy has the same content.
            ColumnLayout {
                objectName: "selectedFilePreviewPanel"
                Layout.preferredWidth: 216
                Layout.maximumWidth: 216
                Layout.fillHeight: true
                Layout.leftMargin: FluentTheme.space8
                visible: pane.showPreviewPanel
                spacing: FluentTheme.space8

                Rectangle {
                    Layout.fillWidth: true
                    Layout.preferredHeight: 162
                    radius: FluentTheme.controlRadius
                    color: FluentTheme.surfaceSecondary
                    border.width: 1
                    border.color: FluentTheme.stroke
                    clip: true

                    ThumbnailPreview {
                        objectName: "selectedFilePreview"
                        anchors.fill: parent
                        anchors.margins: 1
                        thumbnailId: pane.previewFile ? pane.previewFile.thumbnailId : ""
                        thumbnailVersion: pane.previewFile ? pane.previewFile.thumbnailVersion : 0
                        thumbnailGeneration: pane.previewFile ? pane.previewFile.thumbnailGeneration : 0
                        targetWidth: 432
                        targetHeight: 324
                        fillMode: Image.PreserveAspectFit
                        accessibleName: pane.previewFile
                                        ? qsTr("Preview for %1").arg(pane.previewFile.name) : ""
                        mediaLabel: pane.previewFile ? pane.previewFile.mediaLabel : ""
                    }
                }

                Repeater {
                    model: pane.previewFile
                           ? [
                               [qsTr("Type"), pane.previewFile.mediaLabel],
                               [qsTr("Dimensions"), pane.previewFile.dimensions],
                               [qsTr("Size"), pane.previewFile.sizeHuman],
                               [qsTr("Modified"), pane.previewFile.modifiedHuman]
                           ]
                           : []

                    delegate: RowLayout {
                        id: metadataRow
                        required property var modelData
                        Layout.fillWidth: true
                        spacing: FluentTheme.space8

                        Text {
                            Layout.preferredWidth: 68
                            text: metadataRow.modelData[0]
                            color: FluentTheme.textSecondary
                            font.family: FluentTheme.fontFamily
                            font.pixelSize: FluentTheme.fontCaption
                        }

                        Text {
                            Layout.fillWidth: true
                            Layout.minimumWidth: 0
                            text: metadataRow.modelData[1]
                            color: FluentTheme.textPrimary
                            font.family: FluentTheme.fontFamily
                            font.pixelSize: FluentTheme.fontCaption
                            elide: Text.ElideRight
                        }
                    }
                }

                Item {
                    Layout.fillHeight: true
                }
            }

            Item {
                Layout.fillWidth: true
                Layout.fillHeight: true

                EmptyState {
                    anchors.fill: parent
                    visible: pane.controller.selectedFileCount === 0
                              && pane.controller.selectedGroupFileCount === 0
                    glyph: FluentTheme.glyphPhoto
                    title: qsTr("Select a duplicate group")
                    description: qsTr("Its copies and cleanup actions appear here.")
                }

                BusyIndicator {
                    objectName: "selectedLocationsBusyIndicator"
                    anchors.centerIn: parent
                    visible: pane.effectiveGroupByLocation
                             && pane.controller.selectedGroupLocationsLoading
                    running: visible
                    Accessible.name: qsTr("Counting duplicate locations")
                }

                ListView {
                    id: selectedFilesList
                    objectName: "selectedFilesView"
                    anchors.fill: parent
                    visible: pane.controller.selectedFileCount > 0
                             && !pane.effectiveGroupByLocation
                    model: pane.effectiveGroupByLocation
                           ? null : pane.controller.selectedFileModel
                    property string positionedGroupKey: ""

                    function resetPositionForSelectedGroup() {
                        if (positionedGroupKey !== pane.controller.selectedGroupKey) {
                            positionedGroupKey = pane.controller.selectedGroupKey
                            currentIndex = 0
                            positionViewAtBeginning()
                        }
                    }

                    spacing: 2
                    clip: true
                    boundsBehavior: Flickable.StopAtBounds
                    cacheBuffer: 240
                    reuseItems: true
                    keyNavigationEnabled: true
                    highlightFollowsCurrentItem: false
                    onModelChanged: resetPositionForSelectedGroup()

                    Connections {
                        target: pane.controller.selectedFileModel
                        function onModelReset() { selectedFilesList.resetPositionForSelectedGroup() }
                    }

                    Connections {
                        target: pane.controller
                        function onSelectedGroupChanged() { selectedFilesList.resetPositionForSelectedGroup() }
                    }

                    ScrollBar.vertical: FluentScrollBar { policy: ScrollBar.AsNeeded }

                    delegate: SelectedFileRow {
                        required property var modelData
                        required property int index
                        width: selectedFilesList.width
                        fileData: modelData
                        current: ListView.isCurrentItem
                        onActivatedRow: selectedFilesList.currentIndex = index
                    }
                }

                ListView {
                    id: selectedLocationsView
                    objectName: "selectedLocationBucketsView"
                    anchors.fill: parent
                    visible: pane.effectiveGroupByLocation
                             && !pane.controller.selectedGroupLocationsLoading
                             && pane.controller.selectedGroupLocationCount > 0
                    model: pane.controller.selectedLocationBucketModel
                    clip: true
                    spacing: 2
                    boundsBehavior: Flickable.StopAtBounds
                    cacheBuffer: 160
                    reuseItems: true
                    keyNavigationEnabled: true
                    ScrollBar.vertical: FluentScrollBar { policy: ScrollBar.AsNeeded }

                    delegate: Item {
                        id: locationSection

                        required property string locationKey
                        required property string displayPath
                        required property double totalCount
                        required property double markedCount
                        required property bool expanded
                        required property bool loading
                        required property string error
                        required property double loadedCount
                        required property bool hasMore
                        required property var filePageModel

                        width: selectedLocationsView.width
                        height: locationHeader.height
                                + (expandedContent.active ? expandedContent.height + FluentTheme.space4 : 0)
                        Accessible.name: qsTr("Location %1, %2")
                                         .arg(displayPath)
                                         .arg(pane.fileCountText(totalCount))
                        Accessible.description: qsTr("%1 marked. %2")
                                                .arg(pane.controller.formatCountForUi(markedCount))
                                                .arg(expanded ? qsTr("Expanded") : qsTr("Collapsed"))

                        function setExpanded(value) {
                            if (value === locationSection.expanded)
                                return
                            pane.controller.setSelectedLocationExpanded(
                                        locationSection.locationKey, value)
                        }

                        ItemDelegate {
                            id: locationHeader
                            objectName: "selectedLocationBucketHeader"
                            anchors.top: parent.top
                            anchors.left: parent.left
                            anchors.right: parent.right
                            height: 40
                            leftPadding: FluentTheme.space8
                            rightPadding: FluentTheme.space12
                            topPadding: 0
                            bottomPadding: 0
                            focusPolicy: Qt.StrongFocus
                            hoverEnabled: true
                            Accessible.name: locationSection.Accessible.name
                            Accessible.description: locationSection.Accessible.description
                            onClicked: locationSection.setExpanded(!locationSection.expanded)
                            Keys.onReturnPressed: function(event) {
                                locationSection.setExpanded(!locationSection.expanded)
                                event.accepted = true
                            }
                            Keys.onEnterPressed: function(event) {
                                locationSection.setExpanded(!locationSection.expanded)
                                event.accepted = true
                            }
                            Keys.onSpacePressed: function(event) {
                                locationSection.setExpanded(!locationSection.expanded)
                                event.accepted = true
                            }
                            Keys.onRightPressed: function(event) {
                                locationSection.setExpanded(true)
                                event.accepted = true
                            }
                            Keys.onLeftPressed: function(event) {
                                locationSection.setExpanded(false)
                                event.accepted = true
                            }

                            background: Rectangle {
                                radius: FluentTheme.controlRadius
                                color: locationHeader.down
                                       ? FluentTheme.surfacePressed
                                       : locationHeader.hovered
                                         ? FluentTheme.surfaceHover
                                         : "transparent"
                                border.width: locationHeader.visualFocus ? 2 : 0
                                border.color: FluentTheme.accent
                            }

                            contentItem: RowLayout {
                                spacing: FluentTheme.space8

                                FluentIcon {
                                    glyph: locationSection.expanded
                                           ? FluentTheme.glyphChevronDownSmall
                                           : FluentTheme.glyphChevronRightSmall
                                    size: 12
                                    color: FluentTheme.textSecondary
                                }

                                FluentIcon {
                                    glyph: FluentTheme.glyphFolder
                                    color: FluentTheme.textSecondary
                                }

                                Text {
                                    Layout.fillWidth: true
                                    Layout.minimumWidth: 0
                                    text: locationSection.displayPath
                                    color: FluentTheme.textPrimary
                                    font.family: FluentTheme.fontFamily
                                    font.pixelSize: FluentTheme.fontBody
                                    elide: Text.ElideMiddle
                                    ToolTip.visible: locationPathHover.hovered
                                    ToolTip.text: locationSection.displayPath
                                    HoverHandler { id: locationPathHover }
                                }

                                BusyIndicator {
                                    visible: locationSection.loading
                                    running: visible
                                    implicitWidth: 20
                                    implicitHeight: 20
                                    padding: 0
                                    Accessible.name: qsTr("Loading more files from %1")
                                                     .arg(locationSection.displayPath)
                                }

                                Text {
                                    visible: locationSection.expanded
                                             && locationSection.hasMore && !locationSection.loading
                                    text: qsTr("%1 of %2 loaded")
                                          .arg(pane.controller.formatCountForUi(
                                                   locationSection.loadedCount))
                                          .arg(pane.controller.formatCountForUi(
                                                   locationSection.totalCount))
                                    color: FluentTheme.textSecondary
                                    font.family: FluentTheme.fontFamily
                                    font.pixelSize: FluentTheme.fontCaption
                                }

                                Text {
                                    text: qsTr("%1 · %2 marked")
                                          .arg(pane.fileCountText(locationSection.totalCount))
                                          .arg(pane.controller.formatCountForUi(
                                                   locationSection.markedCount))
                                    color: FluentTheme.textSecondary
                                    font.family: FluentTheme.fontFamily
                                    font.pixelSize: FluentTheme.fontCaption
                                }
                            }
                        }

                        Loader {
                            id: expandedContent
                            objectName: "selectedLocationExpandedContent"
                            anchors.top: locationHeader.bottom
                            anchors.left: parent.left
                            anchors.right: parent.right
                            anchors.topMargin: 2
                            anchors.leftMargin: FluentTheme.space24
                            active: locationSection.expanded
                            readonly property Item loadedContent: item as Item
                            height: active && loadedContent ? loadedContent.height : 0

                            sourceComponent: Column {
                                id: locationFileColumn
                                width: expandedContent.width
                                spacing: 2
                                height: locationSection.error.length > 0
                                        ? locationErrorText.implicitHeight
                                          + FluentTheme.space8
                                        : locationFileList.implicitHeight
                                          + pagingMarker.implicitHeight

                                Text {
                                    id: locationErrorText
                                    objectName: "selectedLocationPageError"
                                    width: parent.width
                                    visible: locationSection.error.length > 0
                                    text: locationSection.error
                                    color: FluentTheme.warning
                                    font.family: FluentTheme.fontFamily
                                    font.pixelSize: FluentTheme.fontCaption
                                    wrapMode: Text.Wrap
                                }

                                Column {
                                    id: locationFileList
                                    objectName: "selectedLocationFileGrid"
                                    width: parent.width
                                    visible: locationSection.error.length === 0
                                    spacing: 2

                                    Repeater {
                                        model: locationSection.filePageModel

                                        delegate: SelectedFileRow {
                                            required property var modelData
                                            width: locationFileList.width
                                            fileData: modelData
                                            current: pane.focusedLocationFile !== null
                                                     && pane.focusedLocationFile.path === modelData.path
                                            onActivatedRow: pane.focusedLocationFile = modelData
                                        }
                                    }
                                }

                                Item {
                                    id: pagingMarker
                                    objectName: "selectedLocationPagingMarker"
                                    width: parent.width
                                    implicitHeight: locationSection.hasMore ? 36 : 0
                                    visible: locationSection.hasMore

                                    function requestIfApproachingViewport() {
                                        if (!visible || locationSection.loading
                                                || !locationSection.expanded)
                                            return
                                        const mapped = mapToItem(selectedLocationsView, 0, 0)
                                        if (mapped.y <= selectedLocationsView.height + 240
                                                && mapped.y + height >= -240) {
                                            pane.controller.loadNextSelectedLocationPage(
                                                        locationSection.locationKey)
                                        }
                                    }

                                    Text {
                                        anchors.centerIn: parent
                                        text: locationSection.loading
                                              ? qsTr("Loading more files…")
                                              : qsTr("More files load automatically")
                                        color: FluentTheme.textSecondary
                                        font.family: FluentTheme.fontFamily
                                        font.pixelSize: FluentTheme.fontCaption
                                    }

                                    onVisibleChanged: Qt.callLater(requestIfApproachingViewport)
                                    Component.onCompleted: Qt.callLater(requestIfApproachingViewport)

                                    Connections {
                                        target: selectedLocationsView
                                        function onContentYChanged() {
                                            pagingMarker.requestIfApproachingViewport()
                                        }
                                        function onHeightChanged() {
                                            pagingMarker.requestIfApproachingViewport()
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }

        // Own full-width line so the "X of Y" count wraps instead of eliding.
        Text {
            id: trashProgressLabel
            property double startedAtMs: Date.now()
            property int elapsedSeconds: 0
            objectName: "trashProgressLabel"
            Layout.fillWidth: true
            Layout.leftMargin: FluentTheme.space8
            visible: pane.controller.trashOperationInProgress
            text: pane.controller.trashMoveStage
                  + (pane.controller.trashMoveTotal > 0
                     ? qsTr(" · %1 of %2")
                       .arg(pane.controller.formatCountForUi(
                                pane.controller.trashMoveProcessed))
                       .arg(pane.controller.formatCountForUi(
                                pane.controller.trashMoveTotal))
                     : "")
                  + qsTr(" · %1").arg(pane.elapsedText(trashProgressLabel.elapsedSeconds))
            color: FluentTheme.textSecondary
            font.family: FluentTheme.fontFamily
            font.pixelSize: FluentTheme.fontCaption
            wrapMode: Text.Wrap

            Timer {
                interval: 1000
                repeat: true
                running: pane.controller.trashOperationInProgress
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
            Layout.leftMargin: FluentTheme.space8
            visible: pane.controller.trashOperationInProgress
            spacing: FluentTheme.space12

            ProgressBar {
                objectName: "trashProgressBar"
                Layout.fillWidth: true
                from: 0
                to: 1
                value: pane.controller.trashMoveProgress
                // An empty determinate bar looks stalled until the first file is done.
                indeterminate: pane.controller.trashMoveTotal <= 0
                               || pane.controller.trashMoveProcessed <= 0
                Accessible.name: qsTr("Recycle operation progress")
                Accessible.description: pane.controller.trashMoveStage
            }

            FluentButton {
                text: pane.controller.trashMoveCancellationRequested
                      ? qsTr("Cancelling…") : qsTr("Cancel")
                enabled: pane.controller.trashOperationInProgress
                         && !pane.controller.trashMoveCancellationRequested
                accessibleDescription: qsTr("Cancel the current Recycle Bin operation")
                onClicked: pane.controller.cancelMoveMarkedToTrash()
            }
        }

        // Cleanup commands for the selected group.  The one filled button is
        // the destructive action, and only once something is marked.
        Rectangle {
            Layout.fillWidth: true
            Layout.preferredHeight: 1
            color: FluentTheme.stroke
        }

        // A zero minimum keeps a narrow pane from widening the whole column
        // (and the file list with it); the commands clip at the edge instead.
        RowLayout {
            id: actionBar
            Layout.fillWidth: true
            Layout.minimumWidth: 0
            Layout.preferredHeight: 48
            clip: true
            Layout.leftMargin: FluentTheme.space8
            Layout.rightMargin: FluentTheme.space8
            spacing: FluentTheme.space8

            readonly property bool noticeVisible: pane.controller.scanning
                                                  || pane.controller.trashActionBlockReason.length > 0
                                                  || pane.controller.partialResultsAvailable
                                                  || pane.controller.showingPreviousResults

            FluentIcon {
                visible: actionBar.noticeVisible && pane.width >= 820
                glyph: pane.controller.scanning ? FluentTheme.glyphLock : FluentTheme.glyphWarning
                color: pane.controller.scanning ? FluentTheme.textSecondary : FluentTheme.warning
            }

            Text {
                objectName: "selectedFilesSafetyText"
                Layout.fillWidth: true
                Layout.minimumWidth: 0
                visible: pane.width >= 820
                text: pane.controller.scanning
                      ? qsTr("You can mark files after the scan finishes.")
                      : pane.controller.trashActionBlockReason.length > 0
                        ? pane.controller.trashActionBlockReason
                      : pane.controller.partialResultsAvailable
                        ? qsTr("Some files are still being checked. Confirmed duplicates can be removed.")
                        : pane.controller.showingPreviousResults
                          ? qsTr("Showing results from your last scan.")
                      : ""
                color: pane.controller.scanning ? FluentTheme.textSecondary : FluentTheme.textPrimary
                font.family: FluentTheme.fontFamily
                font.pixelSize: FluentTheme.fontCaption
                elide: Text.ElideRight
                ToolTip.visible: safetyHover.hovered && truncated
                ToolTip.text: text
                HoverHandler { id: safetyHover }
            }

            Item {
                Layout.fillWidth: true
                visible: pane.width < 820
            }

            Text {
                objectName: "markedForTrashSummary"
                Accessible.name: qsTr("Files marked for removal")
                Accessible.description: qsTr("%1 files marked for removal, %2 in total")
                                       .arg(pane.controller.formatCountForUi(
                                                pane.controller.markedForTrashCount))
                                       .arg(pane.controller.formatBytesForUi(
                                                pane.controller.markedForTrashBytes))
                text: qsTr("%1 marked").arg(
                          pane.controller.formatCountForUi(
                              pane.controller.markedForTrashCount))
                      + qsTr(" · %1").arg(
                          pane.controller.formatBytesForUi(
                              pane.controller.markedForTrashBytes))
                color: pane.controller.markedForTrashCount > 0
                       ? FluentTheme.textPrimary : FluentTheme.textSecondary
                font.family: FluentTheme.fontFamily
                font.pixelSize: FluentTheme.fontCaption
                font.weight: pane.controller.markedForTrashCount > 0 ? Font.DemiBold : Font.Normal
                elide: Text.ElideRight
            }

            FluentButton {
                objectName: "markRecommendedButton"
                text: qsTr("Keep best, mark others")
                enabled: pane.controller.selectedFileCount > 0
                         && pane.canEditTrashMarks
                         && !pane.controller.groupVerificationInProgress
                accessibleDescription: qsTr("Keep the original (usually the oldest) and mark the other copies for removal")
                onClicked: {
                    pane.preserveGroupScrollRequested()
                    pane.controller.autoMarkTrashCandidatesForSelectedGroup()
                }
            }

            FluentButton {
                objectName: "cancelGroupVerificationButton"
                text: qsTr("Stop checking")
                // Keep the toolbar stable so a second Keep best click cannot hit Cancel.
                enabled: pane.controller.groupVerificationInProgress
                accessibleDescription: pane.controller.groupVerificationStatus
                onClicked: pane.controller.cancelGroupVerification()
            }

            FluentButton {
                objectName: "clearMarksButton"
                kind: "subtle"
                text: qsTr("Unmark group")
                enabled: pane.controller.selectedFileCount > 0 && pane.canEditTrashMarks
                accessibleDescription: qsTr("Unmark all files in this group")
                onClicked: {
                    pane.preserveGroupScrollRequested()
                    pane.controller.clearMarkedForTrashInSelection()
                }
            }

            FluentButton {
                objectName: "resolveTrashHistoryButton"
                visible: pane.controller.unresolvedTrashHistoryCount > 0
                text: pane.controller.trashHistoryAcknowledgementInProgress
                      ? qsTr("Checking…")
                      : qsTr("Fix cleanup problem…")
                enabled: pane.controller.canAcknowledgeUnresolvedTrashHistory
                accessibleDescription: qsTr("A previous cleanup didn't finish. Review it before removing more files.")
                onClicked: pane.resolveTrashHistoryRequested()
            }

            FluentButton {
                objectName: "trashButton"
                iconGlyph: FluentTheme.glyphDeleteItem
                text: pane.controller.trashOperationInProgress
                      ? qsTr("Recycling…")
                      : qsTr("Move to Recycle Bin")
                kind: enabled ? "danger" : "standard"
                enabled: pane.controller.canMoveMarkedToTrash
                         && !pane.controller.scanning
                         && !pane.controller.trashOperationInProgress
                accessibleDescription: enabled
                                       ? qsTr("Review and move marked files to the Recycle Bin")
                                       : qsTr("Mark confirmed duplicates first")
                ToolTip.visible: hovered
                ToolTip.delay: 600
                ToolTip.text: qsTr("Only confirmed duplicates can be removed. Files go to the Recycle Bin.")
                onClicked: pane.confirmTrashRequested()
            }
        }
    }
}
