pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Effects
import QtQuick.Layouts

Popup {
    id: overlay

    required property var controller
    property bool canEditTrashMarks: Boolean(controller.canEditTrashMarks)
    property bool anyModalDialogOpen: false

    signal navigateGroupRequested(int delta)
    signal preserveGroupScrollRequested()

    objectName: "quickLookOverlay"
    parent: Overlay.overlay
    modal: true
    dim: true
    focus: true
    padding: 0
    closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside

    width: parent ? Math.min(1040, Math.max(520, parent.width - 96)) : 920
    height: parent ? Math.min(720, Math.max(420, parent.height - 96)) : 640
    x: parent ? Math.round((parent.width - width) / 2) : 0
    y: parent ? Math.round((parent.height - height) / 2) : 0

    property var currentGroup: null
    property var previewFile: null
    property int currentGroupIndex: -1
    property int groupCount: 0

    readonly property bool isVideo: Boolean(
        (overlay.previewFile && overlay.previewFile.mediaLabel === "Video")
        || (overlay.currentGroup && overlay.currentGroup.mediaLabel === "Video"))
    readonly property string displayName: overlay.previewFile && overlay.previewFile.name
                                          ? String(overlay.previewFile.name)
                                          : overlay.currentGroup && overlay.currentGroup.sampleName
                                            ? String(overlay.currentGroup.sampleName)
                                            : qsTr("Preview")
    readonly property string displayPath: overlay.previewFile && overlay.previewFile.path
                                          ? String(overlay.previewFile.path)
                                          : overlay.currentGroup && overlay.currentGroup.samplePath
                                            ? String(overlay.currentGroup.samplePath)
                                            : ""
    readonly property string displayThumbId: overlay.previewFile && overlay.previewFile.thumbnailId
                                             ? String(overlay.previewFile.thumbnailId)
                                             : overlay.currentGroup && overlay.currentGroup.sampleThumbnailId
                                               ? String(overlay.currentGroup.sampleThumbnailId)
                                               : ""
    readonly property var displayThumbVersion: overlay.previewFile && overlay.previewFile.thumbnailId
                                               ? overlay.previewFile.thumbnailVersion
                                               : overlay.currentGroup
                                                 ? overlay.currentGroup.sampleThumbnailVersion
                                                 : 0
    readonly property var displayThumbGeneration: overlay.previewFile && overlay.previewFile.thumbnailId
                                                  ? overlay.previewFile.thumbnailGeneration
                                                  : overlay.currentGroup
                                                    ? overlay.currentGroup.sampleThumbnailGeneration
                                                    : 0
    readonly property string displayMediaLabel: overlay.previewFile && overlay.previewFile.mediaLabel
                                                ? String(overlay.previewFile.mediaLabel)
                                                : overlay.currentGroup && overlay.currentGroup.mediaLabel
                                                  ? String(overlay.currentGroup.mediaLabel)
                                                  : qsTr("Media")

    function syncSelectionData() {
        const groups = overlay.controller.duplicateGroups
        const key = overlay.controller.selectedGroupKey
        let foundGroup = null
        let foundIdx = -1
        const count = groups ? groups.length : 0
        for (let i = 0; i < count; ++i) {
            if (groups[i].key === key) {
                foundGroup = groups[i]
                foundIdx = i
                break
            }
        }
        overlay.currentGroup = foundGroup
        overlay.currentGroupIndex = foundIdx
        overlay.groupCount = count

        const files = overlay.controller.selectedFiles
        overlay.previewFile = (files && files.length > 0) ? files[0] : null
    }

    function openForCurrentGroup() {
        overlay.syncSelectionData()
        if (overlay.controller.selectedGroupKey.length === 0
                && overlay.controller.selectedFileCount === 0)
            return
        if (!overlay.visible)
            overlay.open()
    }

    onVisibleChanged: {
        if (overlay.visible)
            overlay.syncSelectionData()
    }
    onOpened: overlayContent.forceActiveFocus()

    Connections {
        target: overlay.controller
        enabled: overlay.visible
        function onSelectedGroupChanged() { overlay.syncSelectionData() }
        function onSelectedFilesChanged() { overlay.syncSelectionData() }
        function onDuplicateGroupsChanged() { overlay.syncSelectionData() }
    }

    Overlay.modal: Rectangle {
        color: FluentTheme.withAlpha(FluentTheme.mediaBadgeBg, 0.72)
    }

    background: Item {
        RectangularShadow {
            anchors.fill: overlaySurface
            offset: Qt.vector2d(0, 8)
            radius: overlaySurface.radius
            blur: 28
            spread: 0
            color: FluentTheme.withAlpha(FluentTheme.mediaBadgeBg,
                                         FluentTheme.darkMode ? 0.56 : 0.24)
        }

        Rectangle {
            id: overlaySurface
            anchors.fill: parent
            radius: 12
            color: FluentTheme.surface
            border.width: 1
            border.color: FluentTheme.strokeStrong
        }
    }

    contentItem: ColumnLayout {
        id: overlayContent
        anchors.fill: parent
        anchors.margins: FluentTheme.space16
        spacing: FluentTheme.space12
        focus: true

        Keys.onPressed: function(event) {
            if (overlay.anyModalDialogOpen)
                return
            if (event.key === Qt.Key_Down) {
                overlay.navigateGroupRequested(1)
                event.accepted = true
            } else if (event.key === Qt.Key_Up) {
                overlay.navigateGroupRequested(-1)
                event.accepted = true
            } else if (event.key === Qt.Key_K && event.modifiers === Qt.NoModifier) {
                if (overlay.canEditTrashMarks
                        && !overlay.controller.groupVerificationInProgress
                        && overlay.controller.selectedFileCount > 0) {
                    overlay.preserveGroupScrollRequested()
                    overlay.controller.autoMarkTrashCandidatesForSelectedGroup()
                    event.accepted = true
                }
            } else if (event.key === Qt.Key_Space && event.modifiers === Qt.NoModifier) {
                const focused = overlayContent.Window.activeFocusItem
                if (!(focused instanceof AbstractButton)) {
                    overlay.close()
                    event.accepted = true
                }
            }
        }

        // Header bar.
        RowLayout {
            Layout.fillWidth: true
            spacing: FluentTheme.space12

            ColumnLayout {
                Layout.fillWidth: true
                Layout.minimumWidth: 0
                spacing: 2

                Text {
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    text: overlay.displayName
                    color: FluentTheme.textPrimary
                    font.family: FluentTheme.strongFontFamily
                    font.pixelSize: FluentTheme.fontSubtitle
                    elide: Text.ElideMiddle
                }

                Text {
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    text: {
                        const parts = []
                        if (overlay.currentGroup) {
                            parts.push(qsTr("%1 copies").arg(
                                           overlay.controller.formatCountForUi(
                                               overlay.currentGroup.occurrences)))
                            parts.push(String(overlay.currentGroup.fileSizeHuman || ""))
                            parts.push(qsTr("%1 can be freed").arg(
                                           overlay.currentGroup.reclaimableSizeHuman))
                        } else if (overlay.previewFile) {
                            parts.push(String(overlay.previewFile.sizeHuman || ""))
                        }
                        if (overlay.currentGroupIndex >= 0 && overlay.groupCount > 0) {
                            parts.push(qsTr("%1 of %2")
                                       .arg(overlay.controller.formatCountForUi(
                                                overlay.currentGroupIndex + 1))
                                       .arg(overlay.controller.formatCountForUi(
                                                overlay.groupCount)))
                        }
                        return parts.filter(function(p) { return p.length > 0 }).join(" · ")
                    }
                    color: FluentTheme.textSecondary
                    font.family: FluentTheme.fontFamily
                    font.pixelSize: FluentTheme.fontCaption
                    font.features: FluentTheme.fontFeaturesTabular
                    elide: Text.ElideRight
                }
            }

            FluentButton {
                kind: "subtle"
                iconGlyph: FluentTheme.glyphOpenFile
                text: qsTr("Open file")
                enabled: overlay.displayPath.length > 0
                accessibleDescription: qsTr("Open %1").arg(overlay.displayName)
                onClicked: overlay.controller.openFile(overlay.displayPath)
            }

            FluentButton {
                kind: "subtle"
                iconOnly: true
                iconGlyph: FluentTheme.glyphFolderOpen
                text: qsTr("Show in folder")
                enabled: overlay.displayPath.length > 0
                accessibleDescription: qsTr("Open the folder containing %1").arg(overlay.displayName)
                onClicked: overlay.controller.openContainingFolder(overlay.displayPath)
            }

            FluentButton {
                objectName: "quickLookCloseButton"
                kind: "subtle"
                iconOnly: true
                iconGlyph: FluentTheme.glyphChromeClose
                text: qsTr("Close")
                accessibleDescription: qsTr("Close Quick Look (Esc)")
                onClicked: overlay.close()
            }
        }

        // Safe high-resolution thumbnail hero canvas.
        Rectangle {
            Layout.fillWidth: true
            Layout.fillHeight: true
            radius: FluentTheme.surfaceRadius
            color: FluentTheme.surfaceSecondary
            border.width: 1
            border.color: FluentTheme.stroke
            clip: true

            ThumbnailPreview {
                objectName: "quickLookPreview"
                anchors.fill: parent
                anchors.margins: 1
                thumbnailId: overlay.displayThumbId
                thumbnailVersion: overlay.displayThumbVersion
                thumbnailGeneration: overlay.displayThumbGeneration
                targetWidth: 1280
                targetHeight: 960
                fillMode: Image.PreserveAspectFit
                accessibleName: qsTr("Large preview for %1").arg(overlay.displayName)
                mediaLabel: overlay.displayMediaLabel
            }

            AbstractButton {
                id: quickLookPlayVideoButton
                objectName: "quickLookPlayVideoButton"
                anchors.centerIn: parent
                visible: overlay.isVideo && overlay.displayPath.length > 0
                enabled: visible
                implicitWidth: qlPlayRow.implicitWidth + FluentTheme.space24 * 2
                implicitHeight: 48
                hoverEnabled: true
                focusPolicy: Qt.StrongFocus
                Accessible.role: Accessible.Button
                Accessible.name: qsTr("Play video")
                Accessible.description: qsTr("Open %1 in your default media player").arg(overlay.displayName)
                onClicked: {
                    if (overlay.displayPath.length > 0)
                        overlay.controller.openFile(overlay.displayPath)
                }

                background: Rectangle {
                    radius: 24
                    color: quickLookPlayVideoButton.down
                           ? FluentTheme.withAlpha(FluentTheme.mediaBadgeBg, 0.94)
                           : quickLookPlayVideoButton.hovered
                             ? FluentTheme.withAlpha(FluentTheme.mediaBadgeBg, 0.88)
                             : FluentTheme.mediaBadgeBg
                    border.width: quickLookPlayVideoButton.visualFocus ? 2 : 1
                    border.color: quickLookPlayVideoButton.visualFocus
                                  ? FluentTheme.accent : FluentTheme.strokeStrong
                }

                contentItem: Row {
                    id: qlPlayRow
                    anchors.centerIn: parent
                    spacing: FluentTheme.space8

                    FluentIcon {
                        anchors.verticalCenter: parent.verticalCenter
                        glyph: FluentTheme.glyphPlay
                        size: 16
                        color: FluentTheme.mediaBadgeText
                        visible: quickLookPlayVideoButton.visible
                        Accessible.ignored: !visible
                    }

                    Text {
                        anchors.verticalCenter: parent.verticalCenter
                        text: qsTr("Play video")
                        color: FluentTheme.mediaBadgeText
                        font.family: FluentTheme.strongFontFamily
                        font.pixelSize: FluentTheme.fontBody
                    }
                }
            }
        }

        // Navigation + triage footer.
        RowLayout {
            Layout.fillWidth: true
            spacing: FluentTheme.space8

            FluentButton {
                objectName: "quickLookPrevButton"
                iconGlyph: FluentTheme.glyphChevronUpSmall
                text: qsTr("Previous")
                enabled: overlay.currentGroupIndex > 0
                accessibleDescription: qsTr("Show previous duplicate group (Up arrow)")
                onClicked: overlay.navigateGroupRequested(-1)
            }

            FluentButton {
                objectName: "quickLookNextButton"
                iconGlyph: FluentTheme.glyphChevronDownSmall
                text: qsTr("Next")
                enabled: overlay.currentGroupIndex >= 0
                         && overlay.currentGroupIndex + 1 < overlay.groupCount
                accessibleDescription: qsTr("Show next duplicate group (Down arrow)")
                onClicked: overlay.navigateGroupRequested(1)
            }

            Item {
                Layout.fillWidth: true
            }

            Text {
                visible: overlay.width >= 640
                text: qsTr("↑/↓ groups · K keep best · Esc close")
                color: FluentTheme.textTertiary
                font.family: FluentTheme.fontFamily
                font.pixelSize: FluentTheme.fontCaption
            }

            Item {
                Layout.fillWidth: true
                visible: overlay.width >= 640
            }

            FluentButton {
                objectName: "quickLookKeepBestButton"
                kind: "primary"
                text: qsTr("Keep best, mark others")
                enabled: overlay.canEditTrashMarks
                         && !overlay.controller.groupVerificationInProgress
                         && overlay.controller.selectedFileCount > 0
                accessibleDescription: qsTr("Keep the original and mark the other copies for removal (K)")
                onClicked: {
                    overlay.preserveGroupScrollRequested()
                    overlay.controller.autoMarkTrashCandidatesForSelectedGroup()
                }
            }
        }
    }
}
