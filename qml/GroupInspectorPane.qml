pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

Item {
    id: pane

    required property var controller
    required property bool canEditTrashMarks
    property real availableWidth: width

    signal preserveGroupScrollRequested()
    signal quickLookRequested()

    objectName: "groupInspectorPane"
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

    // Single hero preview for the group: every copy shares identical content.
    property var focusedLocationFile: null
    property var firstSelectedFile: null

    function syncFirstSelectedFile() {
        const files = pane.controller.selectedFiles
        pane.firstSelectedFile = (files && files.length > 0) ? files[0] : null
    }

    readonly property SelectedFileRow currentFlatRow:
        selectedFilesList.currentItem as SelectedFileRow
    readonly property var previewFile: pane.effectiveGroupByLocation
                                       ? (pane.focusedLocationFile
                                          ? pane.focusedLocationFile : pane.firstSelectedFile)
                                       : (pane.currentFlatRow
                                          ? pane.currentFlatRow.fileData
                                          : pane.firstSelectedFile)
    readonly property bool isVideo: Boolean(pane.previewFile && pane.previewFile.mediaLabel === "Video")

    Component.onCompleted: pane.syncFirstSelectedFile()

    Connections {
        target: pane.controller
        function onSelectedGroupChanged() {
            pane.focusedLocationFile = null
            pane.syncFirstSelectedFile()
        }
        function onSelectedFilesChanged() {
            pane.syncFirstSelectedFile()
        }
        function onFileSortChanged() {
            fileSortCombo.currentIndex = pane.controller.fileSort
        }
    }

    // Text-only copy row with semantic KEEP/REMOVE pills and zero duplicate thumbnails.
    component SelectedFileRow: ItemDelegate {
        id: fileRow

        required property var fileData
        property bool current: false

        signal activatedRow()

        readonly property bool isMarked: Boolean(fileData.markedForTrash)
        readonly property bool isKeep: Boolean(fileData.recommendedKeepCandidate) && !isMarked
        readonly property bool isIneligible: !isMarked && !isKeep && !Boolean(fileData.canTrash)
        readonly property string keepReasonLine: {
            const confidence = String(fileData.oldestConfidence || "").trim()
            if (confidence.length > 0)
                return qsTr("Oldest · %1 confidence").arg(confidence)
            return qsTr("Oldest")
        }
        readonly property string statusTooltip:
            qsTr("Oldest rank %1 · %2 confidence")
                .arg(fileData.oldestRank)
                .arg(fileData.oldestConfidence)
            + (fileData.oldestReasonSummary
               ? "\n" + fileData.oldestReasonSummary : "")

        implicitHeight: Math.max(52, rowContent.implicitHeight + topPadding + bottomPadding)
        height: implicitHeight
        leftPadding: FluentTheme.space8
        rightPadding: FluentTheme.space8
        topPadding: FluentTheme.space8
        bottomPadding: FluentTheme.space8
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
                height: 18
                radius: 1.5
                color: FluentTheme.accent
            }
        }

        contentItem: RowLayout {
            id: rowContent
            spacing: FluentTheme.space8

            CheckBox {
                id: fileMarkCheck
                objectName: "fileMarkCheck"
                Layout.alignment: Qt.AlignTop
                Layout.topMargin: 2
                padding: 0
                // Keep full accessible/tooltip text while hiding the redundant visual label.
                text: pane.controller.scanning
                      ? qsTr("Can't change during a scan")
                      : !fileRow.fileData.canTrash
                        ? fileRow.fileData.trashEligibilityLabel
                        : checked ? qsTr("Marked for removal") : qsTr("Mark for removal")
                contentItem: Item {
                    implicitWidth: fileMarkCheck.indicator ? fileMarkCheck.indicator.implicitWidth : 20
                    implicitHeight: fileMarkCheck.indicator ? fileMarkCheck.indicator.implicitHeight : 20
                }
                enabled: pane.canEditTrashMarks
                         && Boolean(fileRow.fileData.exactDuplicateVerified)
                         && Boolean(fileRow.fileData.canTrash)
                Accessible.description: enabled
                                        ? qsTr("Mark or unmark this confirmed duplicate for the Recycle Bin")
                                        : fileRow.fileData.trashEligibilityReason
                ToolTip.visible: hovered && !enabled
                ToolTip.delay: 600
                ToolTip.text: text
                nextCheckState: function() {
                    return Boolean(fileRow.fileData.markedForTrash)
                           ? Qt.Checked : Qt.Unchecked
                }
                onClicked: {
                    const targetMarked = !Boolean(fileRow.fileData.markedForTrash)
                    pane.preserveGroupScrollRequested()
                    pane.controller.setFileMarkedForTrash(fileRow.fileData.path, targetMarked)
                }
            }

            Binding {
                target: fileMarkCheck
                property: "checked"
                value: Boolean(fileRow.fileData.markedForTrash)
            }

            ColumnLayout {
                Layout.fillWidth: true
                Layout.minimumWidth: 0
                spacing: 2

                RowLayout {
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    spacing: FluentTheme.space8

                    Text {
                        Layout.fillWidth: true
                        Layout.minimumWidth: 0
                        text: fileRow.fileData.name
                        color: FluentTheme.textPrimary
                        font.family: FluentTheme.fontFamily
                        font.pixelSize: FluentTheme.fontBody
                        font.weight: fileRow.isKeep ? Font.Medium : Font.Normal
                        elide: Text.ElideMiddle
                    }

                    Rectangle {
                        objectName: "removePill"
                        visible: fileRow.isMarked
                        implicitWidth: removePillLabel.implicitWidth + 12
                        implicitHeight: 20
                        radius: 10
                        color: FluentTheme.removePillBg
                        Accessible.role: Accessible.StaticText
                        Accessible.name: qsTr("Marked for removal")

                        Text {
                            id: removePillLabel
                            anchors.centerIn: parent
                            text: qsTr("REMOVE")
                            color: FluentTheme.removePillText
                            font.family: FluentTheme.strongFontFamily
                            font.pixelSize: 10
                            font.letterSpacing: 0.4
                        }
                    }

                    Rectangle {
                        objectName: "keepPill"
                        visible: fileRow.isKeep
                        implicitWidth: keepPillLabel.implicitWidth + 12
                        implicitHeight: 20
                        radius: 10
                        color: FluentTheme.keepPillBg
                        Accessible.role: Accessible.StaticText
                        Accessible.name: qsTr("Suggested keep. %1").arg(fileRow.keepReasonLine)
                        ToolTip.visible: keepHover.hovered
                        ToolTip.delay: 400
                        ToolTip.text: fileRow.statusTooltip
                        HoverHandler { id: keepHover }

                        Text {
                            id: keepPillLabel
                            anchors.centerIn: parent
                            text: qsTr("KEEP")
                            color: FluentTheme.keepPillText
                            font.family: FluentTheme.strongFontFamily
                            font.pixelSize: 10
                            font.letterSpacing: 0.4
                        }
                    }

                    Rectangle {
                        visible: fileRow.isIneligible
                        implicitWidth: ineligibleLabel.implicitWidth + 12
                        implicitHeight: 20
                        radius: 10
                        color: FluentTheme.surfaceSecondary

                        Text {
                            id: ineligibleLabel
                            anchors.centerIn: parent
                            text: fileRow.fileData.trashEligibilityLabel
                            color: FluentTheme.textSecondary
                            font.family: FluentTheme.fontFamily
                            font.pixelSize: 10
                        }
                    }
                }

                RowLayout {
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    spacing: FluentTheme.space8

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

                    Text {
                        visible: fileRow.width >= 480
                        text: fileRow.fileData.modifiedHuman
                        color: FluentTheme.textTertiary
                        font.family: FluentTheme.fontFamily
                        font.pixelSize: 11
                        font.features: FluentTheme.fontFeaturesTabular
                        elide: Text.ElideLeft
                    }
                }

                Text {
                    objectName: "keepReasonText"
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    visible: fileRow.isKeep
                    text: fileRow.keepReasonLine
                    color: FluentTheme.keepPillText
                    font.family: FluentTheme.fontFamily
                    font.pixelSize: FluentTheme.fontCaption
                    elide: Text.ElideRight
                    ToolTip.visible: keepReasonHover.hovered
                    ToolTip.delay: 400
                    ToolTip.text: fileRow.statusTooltip
                    HoverHandler { id: keepReasonHover }
                }

                Text {
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    visible: !fileRow.isKeep && !fileRow.isMarked
                             && Boolean(fileRow.fileData.isNewestOccurrence)
                    text: qsTr("Newest copy")
                    color: FluentTheme.textTertiary
                    font.family: FluentTheme.fontFamily
                    font.pixelSize: 11
                    elide: Text.ElideRight
                }
            }

            Row {
                Layout.alignment: Qt.AlignTop
                spacing: 2

                FluentButton {
                    kind: "subtle"
                    iconOnly: true
                    implicitWidth: 28
                    implicitHeight: 28
                    iconGlyph: FluentTheme.glyphOpenFile
                    text: qsTr("Open file")
                    accessibleDescription: qsTr("Open %1").arg(fileRow.fileData.name)
                    onClicked: pane.controller.openFile(fileRow.fileData.path)
                }

                FluentButton {
                    kind: "subtle"
                    iconOnly: true
                    implicitWidth: 28
                    implicitHeight: 28
                    iconGlyph: FluentTheme.glyphFolderOpen
                    text: qsTr("Show in folder")
                    accessibleDescription: qsTr("Open the folder containing %1").arg(fileRow.fileData.name)
                    onClicked: pane.controller.openContainingFolder(fileRow.fileData.path)
                }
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
        anchors.topMargin: FluentTheme.space8
        spacing: FluentTheme.space8

        // Compact inspector header that wraps cleanly at narrow split widths.
        Flow {
            Layout.fillWidth: true
            Layout.minimumWidth: 0
            Layout.leftMargin: FluentTheme.space4
            Layout.rightMargin: FluentTheme.space4
            spacing: FluentTheme.space8

            SectionHeader {
                objectName: "selectedFilesSectionHeader"
                width: Math.max(160, Math.min(pane.width - FluentTheme.space24, 240))
                inline: true
                title: qsTr("Files in group")
                subtitle: pane.selectedFilesSubtitle()
            }

            Row {
                height: 32
                spacing: FluentTheme.space4

                Text {
                    anchors.verticalCenter: parent.verticalCenter
                    text: qsTr("By folder")
                    color: locationToggle.enabled ? FluentTheme.textPrimary : FluentTheme.textDisabled
                    font.family: FluentTheme.fontFamily
                    font.pixelSize: FluentTheme.fontCaption
                }

                FluentToggle {
                    id: locationToggle
                    objectName: "groupByLocationToggle"
                    anchors.verticalCenter: parent.verticalCenter
                    enabled: pane.controller.selectedGroupFileCount > 0
                             && !pane.selectedGroupLoadInProgress
                    accessibleName: qsTr("Group selected duplicate files by location")
                    accessibleDescription: qsTr("Show files grouped by folder")
                    onUserToggled: function(value) {
                        pane.controller.setSelectedGroupByLocationEnabled(value)
                        Qt.callLater(function() {
                            if (locationToggle && pane.controller)
                                locationToggle.checked = Boolean(
                                    pane.controller.selectedGroupByLocationEnabled)
                        })
                    }
                }

                Binding {
                    target: locationToggle
                    property: "checked"
                    value: Boolean(pane.controller.selectedGroupByLocationEnabled)
                }
            }

            ComboBox {
                id: fileSortCombo
                objectName: "fileSortCombo"
                width: 140
                height: 32
                model: [
                    qsTr("Newest first"),
                    qsTr("Oldest first"),
                    qsTr("Name A–Z"),
                    qsTr("Name Z–A"),
                    qsTr("Largest first")
                ]
                font.family: FluentTheme.fontFamily
                font.pixelSize: FluentTheme.fontCaption
                Accessible.name: qsTr("Sort files in selected group")
                Component.onCompleted: currentIndex = pane.controller.fileSort
                onActivated: function(index) {
                    pane.controller.fileSort = index
                    currentIndex = pane.controller.fileSort
                }
            }
        }

        // Large safe hero preview (shared across every identical copy in the group).
        ColumnLayout {
            id: previewPanel
            objectName: "selectedFilePreviewPanel"
            Layout.fillWidth: true
            visible: !!pane.previewFile
            spacing: FluentTheme.space4

            Rectangle {
                Layout.fillWidth: true
                Layout.preferredHeight: Math.max(120, Math.min(240, Math.round(pane.height * 0.34)))
                radius: FluentTheme.surfaceRadius
                color: FluentTheme.surfaceSecondary
                border.width: 1
                border.color: FluentTheme.stroke
                clip: true

                ThumbnailPreview {
                    objectName: "selectedFilePreview"
                    anchors.fill: parent
                    anchors.margins: 1
                    thumbnailId: pane.previewFile ? String(pane.previewFile.thumbnailId || "") : ""
                    thumbnailVersion: pane.previewFile ? pane.previewFile.thumbnailVersion : 0
                    thumbnailGeneration: pane.previewFile ? pane.previewFile.thumbnailGeneration : 0
                    targetWidth: 640
                    targetHeight: 480
                    fillMode: Image.PreserveAspectFit
                    accessibleName: pane.previewFile
                                    ? qsTr("Preview for %1").arg(pane.previewFile.name) : ""
                    mediaLabel: pane.previewFile ? String(pane.previewFile.mediaLabel || "") : ""
                }

                TapHandler {
                    enabled: !!pane.previewFile
                    onDoubleTapped: pane.quickLookRequested()
                }

                // Translucent external Play overlay for video groups (no in-process MediaPlayer).
                AbstractButton {
                    id: inspectorPlayVideoButton
                    objectName: "inspectorPlayVideoButton"
                    anchors.centerIn: parent
                    visible: pane.isVideo && !!pane.previewFile
                    enabled: visible
                    implicitWidth: playOverlayRow.implicitWidth + FluentTheme.space16 * 2
                    implicitHeight: 40
                    hoverEnabled: true
                    focusPolicy: Qt.StrongFocus
                    Accessible.role: Accessible.Button
                    Accessible.name: qsTr("Play video")
                    Accessible.description: pane.previewFile
                                            ? qsTr("Open %1 in your default media player").arg(pane.previewFile.name)
                                            : qsTr("Open video in your default media player")
                    ToolTip.visible: hovered
                    ToolTip.delay: 400
                    ToolTip.text: qsTr("Open in default media player")
                    onClicked: {
                        if (pane.previewFile)
                            pane.controller.openFile(pane.previewFile.path)
                    }

                    background: Rectangle {
                        radius: 20
                        color: inspectorPlayVideoButton.down
                               ? FluentTheme.withAlpha(FluentTheme.mediaBadgeBg, 0.94)
                               : inspectorPlayVideoButton.hovered
                                 ? FluentTheme.withAlpha(FluentTheme.mediaBadgeBg, 0.88)
                                 : FluentTheme.mediaBadgeBg
                        border.width: inspectorPlayVideoButton.visualFocus ? 2 : 1
                        border.color: inspectorPlayVideoButton.visualFocus
                                      ? FluentTheme.accent : FluentTheme.strokeStrong
                    }

                    contentItem: Row {
                        id: playOverlayRow
                        anchors.centerIn: parent
                        spacing: FluentTheme.space8

                        FluentIcon {
                            anchors.verticalCenter: parent.verticalCenter
                            glyph: FluentTheme.glyphPlay
                            size: 14
                            color: FluentTheme.mediaBadgeText
                            visible: inspectorPlayVideoButton.visible
                            Accessible.ignored: !visible
                        }

                        Text {
                            anchors.verticalCenter: parent.verticalCenter
                            text: qsTr("Play")
                            color: FluentTheme.mediaBadgeText
                            font.family: FluentTheme.strongFontFamily
                            font.pixelSize: FluentTheme.fontBody
                        }
                    }
                }

                // Quick Look trigger chip (top-right).
                AbstractButton {
                    id: quickLookButton
                    objectName: "quickLookButton"
                    anchors.right: parent.right
                    anchors.top: parent.top
                    anchors.margins: FluentTheme.space8
                    visible: !!pane.previewFile
                    enabled: visible
                    implicitWidth: quickLookRow.implicitWidth + FluentTheme.space12 * 2
                    implicitHeight: 28
                    hoverEnabled: true
                    focusPolicy: Qt.StrongFocus
                    Accessible.role: Accessible.Button
                    Accessible.name: qsTr("Quick Look")
                    Accessible.description: qsTr("Open large preview (Space)")
                    ToolTip.visible: hovered
                    ToolTip.delay: 400
                    ToolTip.text: qsTr("Quick Look (Space)")
                    onClicked: pane.quickLookRequested()

                    background: Rectangle {
                        radius: 14
                        color: quickLookButton.down
                               ? FluentTheme.withAlpha(FluentTheme.mediaBadgeBg, 0.94)
                               : quickLookButton.hovered
                                 ? FluentTheme.withAlpha(FluentTheme.mediaBadgeBg, 0.88)
                                 : FluentTheme.mediaBadgeBg
                        border.width: quickLookButton.visualFocus ? 2 : 1
                        border.color: quickLookButton.visualFocus
                                      ? FluentTheme.accent : FluentTheme.strokeStrong
                    }

                    contentItem: Row {
                        id: quickLookRow
                        anchors.centerIn: parent
                        spacing: FluentTheme.space4

                        FluentIcon {
                            anchors.verticalCenter: parent.verticalCenter
                            glyph: FluentTheme.glyphSearch
                            size: 11
                            color: FluentTheme.mediaBadgeText
                            visible: quickLookButton.visible
                            Accessible.ignored: !visible
                        }

                        Text {
                            anchors.verticalCenter: parent.verticalCenter
                            text: qsTr("Quick Look")
                            color: FluentTheme.mediaBadgeText
                            font.family: FluentTheme.strongFontFamily
                            font.pixelSize: 11
                        }
                    }
                }
            }

            // Compact metadata strip directly under the hero preview.
            Flow {
                Layout.fillWidth: true
                Layout.leftMargin: FluentTheme.space4
                Layout.rightMargin: FluentTheme.space4
                spacing: FluentTheme.space8

                Repeater {
                    model: pane.previewFile
                           ? [
                               String(pane.previewFile.mediaLabel || ""),
                               String(pane.previewFile.dimensions || ""),
                               String(pane.previewFile.sizeHuman || ""),
                               String(pane.previewFile.modifiedHuman || "")
                           ].filter(function(entry) { return entry.length > 0 })
                           : []

                    delegate: Text {
                        required property string modelData
                        text: modelData
                        color: FluentTheme.textSecondary
                        font.family: FluentTheme.fontFamily
                        font.pixelSize: FluentTheme.fontCaption
                        font.features: FluentTheme.fontFeaturesTabular
                    }
                }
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
                    Accessible.ignored: !visible
                    Accessible.name: qsTr("Error")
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
                    visible: pane.controller.selectedGroupLocationsError.length > 0
                    glyph: FluentTheme.glyphWarning
                    color: FluentTheme.warning
                    Accessible.ignored: !visible
                    Accessible.name: qsTr("Error")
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

        // Scrollable copy rows (flat list or lazy location-grouped buckets).
        Item {
            Layout.fillWidth: true
            Layout.fillHeight: true
            Layout.minimumHeight: 80
            clip: true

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
                                font.features: FluentTheme.fontFeaturesTabular
                            }

                            Text {
                                text: qsTr("%1 · %2 marked")
                                      .arg(pane.fileCountText(locationSection.totalCount))
                                      .arg(pane.controller.formatCountForUi(
                                               locationSection.markedCount))
                                color: FluentTheme.textSecondary
                                font.family: FluentTheme.fontFamily
                                font.pixelSize: FluentTheme.fontCaption
                                font.features: FluentTheme.fontFeaturesTabular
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

        // Cleanup commands for the selected group (global trash staging lives in StagingDock).
        Rectangle {
            Layout.fillWidth: true
            Layout.preferredHeight: 1
            color: FluentTheme.stroke
        }

        ColumnLayout {
            id: actionBar
            Layout.fillWidth: true
            Layout.minimumWidth: 0
            Layout.bottomMargin: FluentTheme.space8
            spacing: FluentTheme.space4

            readonly property bool noticeVisible: pane.controller.scanning
                                                  || pane.controller.trashActionBlockReason.length > 0
                                                  || pane.controller.partialResultsAvailable
                                                  || pane.controller.showingPreviousResults

            RowLayout {
                Layout.fillWidth: true
                visible: actionBar.noticeVisible
                spacing: FluentTheme.space8

                FluentIcon {
                    visible: actionBar.noticeVisible
                    glyph: pane.controller.scanning ? FluentTheme.glyphLock : FluentTheme.glyphWarning
                    size: 13
                    color: pane.controller.scanning ? FluentTheme.textSecondary : FluentTheme.warning
                    Accessible.ignored: !visible
                    Accessible.name: pane.controller.scanning ? qsTr("Locked") : qsTr("Notice")
                }

                Text {
                    objectName: "selectedFilesSafetyText"
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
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
                    wrapMode: Text.Wrap
                    elide: Text.ElideRight
                    ToolTip.visible: safetyHover.hovered && truncated
                    ToolTip.text: text
                    HoverHandler { id: safetyHover }
                }
            }

            Flow {
                Layout.fillWidth: true
                spacing: FluentTheme.space8

                FluentButton {
                    objectName: "markRecommendedButton"
                    text: qsTr("Keep best, mark others")
                    kind: "primary"
                    enabled: pane.controller.selectedFileCount > 0
                             && pane.canEditTrashMarks
                             && !pane.controller.groupVerificationInProgress
                    accessibleDescription: qsTr("Keep the original (usually the oldest) and mark the other copies for removal (K)")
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
            }
        }
    }
}
