pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import QtCore

Item {
    id: sidebar

    required property var controller

    signal addScopeRequested()
    signal addExcludedScopeRequested()

    objectName: "scopeSidebar"

    readonly property real splitterHandleSize: 8
    readonly property real compactExcludedHeight: 112
    // A paused manual cache verification owns its durable cursor just like a
    // running one.  Scope changes would invalidate that snapshot, so keep all
    // scope mutations visibly disabled until the run is cancelled.
    readonly property bool manualVerificationBusy:
        sidebar.controller.cacheVerificationState >= 1
        && sidebar.controller.cacheVerificationState <= 5

    Settings {
        id: scopeLayoutSettings
        category: "WorkspaceLayoutV1"
        property real includedRatio: 0.58
    }

    function clampIncludedRatio(value) {
        return Math.max(0.30, Math.min(0.78, value))
    }

    function availableScopeSplitHeight() {
        return Math.max(1, scopeSplit.height - sidebar.splitterHandleSize)
    }

    function applyScopeSplit() {
        if (scopeSplit.height <= 0)
            return
        const available = sidebar.availableScopeSplitHeight()
        const minimumTop = includedSection.SplitView.minimumHeight
        const maximumTop = Math.max(minimumTop,
                                    available - excludedSection.SplitView.minimumHeight)
        const desiredTop = sidebar.controller.excludedScopes.length === 0
                         ? available - sidebar.compactExcludedHeight
                         : available * sidebar.clampIncludedRatio(
                               scopeLayoutSettings.includedRatio)
        includedSection.SplitView.preferredHeight =
            Math.max(minimumTop, Math.min(maximumTop, desiredTop))
    }

    function saveScopeSplit() {
        if (scopeSplit.height <= 0 || sidebar.controller.excludedScopes.length === 0)
            return
        scopeLayoutSettings.includedRatio =
            sidebar.clampIncludedRatio(
                includedSection.height / sidebar.availableScopeSplitHeight())
    }

    function adjustScopeSplit(delta) {
        const available = sidebar.availableScopeSplitHeight()
        const minimumTop = includedSection.SplitView.minimumHeight
        const maximumTop = Math.max(minimumTop,
                                    available - excludedSection.SplitView.minimumHeight)
        const nextHeight =
            Math.max(minimumTop, Math.min(maximumTop, includedSection.height + delta))
        includedSection.SplitView.preferredHeight = nextHeight
        if (sidebar.controller.excludedScopes.length > 0) {
            scopeLayoutSettings.includedRatio =
                sidebar.clampIncludedRatio(nextHeight / available)
        }
    }

    function resetScopeSplit() {
        scopeLayoutSettings.includedRatio = 0.58
        sidebar.applyScopeSplit()
    }

    // Scope edits are blocked while any operation owns the scan configuration.
    readonly property bool scopeEditingAllowed: !sidebar.controller.scanning
                                                && !sidebar.manualVerificationBusy
                                                && sidebar.controller.scanPhase === 0
                                                && !sidebar.controller.scanIndexResetRequired
                                                && !sidebar.controller.scanIndexResetInProgress

    function isDriveRoot(path) {
        return /^[A-Za-z]:[\\/]?$/.test(path)
    }

    // One flat row per configured location, like a navigation pane entry.
    component ScopeRow: Item {
        id: scopeRow

        required property string path
        required property bool scopeEnabled
        required property string glyph
        required property string toggleName
        required property string toggleAccessibleName
        required property string toggleOnDescription
        required property string toggleOffDescription
        required property string removeDescription
        property color enabledTextColor: FluentTheme.textPrimary

        signal toggleRequested(bool requested)
        signal removeRequested()

        height: 40

        HoverHandler {
            id: rowHover
        }

        Rectangle {
            anchors.fill: parent
            radius: FluentTheme.controlRadius
            color: rowHover.hovered ? FluentTheme.surfaceHover : "transparent"
        }

        RowLayout {
            anchors.fill: parent
            anchors.leftMargin: FluentTheme.space8
            anchors.rightMargin: FluentTheme.space4
            spacing: FluentTheme.space8

            FluentIcon {
                glyph: scopeRow.glyph
                color: scopeRow.scopeEnabled ? FluentTheme.textSecondary : FluentTheme.textDisabled
            }

            Text {
                Layout.fillWidth: true
                Layout.minimumWidth: 0
                text: scopeRow.path
                color: scopeRow.scopeEnabled ? scopeRow.enabledTextColor : FluentTheme.textTertiary
                font.family: FluentTheme.fontFamily
                font.pixelSize: FluentTheme.fontBody
                maximumLineCount: 1
                elide: Text.ElideMiddle
                ToolTip.visible: pathHover.hovered && truncated
                ToolTip.text: scopeRow.path

                HoverHandler { id: pathHover }
            }

            // Revealed on hover or keyboard focus so the list reads as a list,
            // but always reachable with Tab.
            FluentButton {
                id: removeButton
                opacity: rowHover.hovered || activeFocus ? 1 : 0
                kind: "subtle"
                iconOnly: true
                iconGlyph: FluentTheme.glyphCancel
                text: qsTr("Remove")
                enabled: sidebar.scopeEditingAllowed
                         && !sidebar.controller.trashOperationInProgress
                accessibleDescription: scopeRow.removeDescription
                onClicked: scopeRow.removeRequested()
            }

            FluentToggle {
                id: toggle
                objectName: scopeRow.toggleName
                enabled: sidebar.scopeEditingAllowed
                         && !sidebar.controller.trashOperationInProgress
                accessibleName: scopeRow.toggleAccessibleName
                accessibleDescription: !enabled
                                       ? qsTr("Not available right now")
                                       : checked ? scopeRow.toggleOnDescription
                                                 : scopeRow.toggleOffDescription
                onUserToggled: function(requested) {
                    scopeRow.toggleRequested(requested)
                    Qt.callLater(function() {
                        toggle.checked = Qt.binding(function() {
                            return scopeRow.scopeEnabled
                        })
                    })
                }
            }

            Binding {
                target: toggle
                property: "checked"
                value: scopeRow.scopeEnabled
            }
        }
    }

    // A section title with its add command, in the navigation-pane style.
    component SectionTitle: RowLayout {
        id: sectionTitle

        required property string title
        required property string addText
        required property string addName
        required property string addDescription

        signal addRequested()

        spacing: FluentTheme.space8

        Text {
            Layout.fillWidth: true
            Layout.leftMargin: FluentTheme.space8
            text: sectionTitle.title
            color: FluentTheme.textPrimary
            font.family: FluentTheme.fontFamily
            font.pixelSize: FluentTheme.fontBody
            font.weight: Font.DemiBold
            elide: Text.ElideRight
            Accessible.role: Accessible.Heading
            Accessible.name: text
        }

        FluentButton {
            objectName: sectionTitle.addName
            kind: "subtle"
            iconOnly: true
            iconGlyph: FluentTheme.glyphAdd
            text: sectionTitle.addText
            enabled: sidebar.scopeEditingAllowed
            accessibleDescription: sectionTitle.addDescription
            onClicked: sectionTitle.addRequested()
        }
    }

    SplitView {
        id: scopeSplit
        objectName: "scopeVerticalSplitView"
        anchors.fill: parent
        anchors.leftMargin: FluentTheme.space8
        anchors.rightMargin: FluentTheme.space4
        anchors.bottomMargin: FluentTheme.space8
        orientation: Qt.Vertical
        handle: Rectangle {
            id: scopeSplitterHandle
            objectName: "scopePaneSplitterHandle"
            implicitHeight: sidebar.splitterHandleSize
            color: "transparent"
            activeFocusOnTab: true
            Accessible.role: Accessible.Splitter
            Accessible.name: qsTr("Resize scan locations and skipped folders")
            Accessible.description: qsTr("Use the Up and Down arrows to resize.")

            HoverHandler {
                cursorShape: Qt.SplitVCursor
            }

            TapHandler {
                acceptedButtons: Qt.LeftButton
                onDoubleTapped: sidebar.resetScopeSplit()
            }

            Keys.onPressed: function(event) {
                const step = event.modifiers & Qt.ShiftModifier ? 40 : 10
                if (event.key === Qt.Key_Up) {
                    sidebar.adjustScopeSplit(-step)
                    event.accepted = true
                } else if (event.key === Qt.Key_Down) {
                    sidebar.adjustScopeSplit(step)
                    event.accepted = true
                } else if (event.key === Qt.Key_Home) {
                    sidebar.resetScopeSplit()
                    event.accepted = true
                }
            }

            Rectangle {
                anchors.verticalCenter: parent.verticalCenter
                x: FluentTheme.space8
                width: parent.width - FluentTheme.space8 * 2
                height: scopeSplitterHandle.activeFocus
                        || scopeSplitterHandle.SplitHandle.pressed ? 2 : 1
                color: scopeSplitterHandle.activeFocus
                       || scopeSplitterHandle.SplitHandle.pressed
                       ? FluentTheme.accent
                       : scopeSplitterHandle.SplitHandle.hovered
                         ? FluentTheme.strokeStrong : FluentTheme.stroke
            }
        }

        onHeightChanged: {
            if (!resizing)
                Qt.callLater(sidebar.applyScopeSplit)
        }
        onResizingChanged: {
            if (!resizing)
                sidebar.saveScopeSplit()
        }

        Connections {
            target: sidebar.controller
            function onExcludedScopesChanged() {
                Qt.callLater(sidebar.applyScopeSplit)
            }
        }

        Item {
            id: includedSection
            objectName: "includedScopesSection"
            SplitView.fillWidth: true
            SplitView.preferredHeight:
                sidebar.availableScopeSplitHeight()
                * sidebar.clampIncludedRatio(scopeLayoutSettings.includedRatio)
            SplitView.minimumHeight: 160

            ColumnLayout {
                anchors.fill: parent
                spacing: FluentTheme.space4

                SectionTitle {
                    Layout.fillWidth: true
                    Layout.preferredHeight: 40
                    title: qsTr("Scan locations")
                    addText: qsTr("Add folder or drive")
                    addName: "addScopeButton"
                    addDescription: qsTr("Add a folder or drive to scan")
                    onAddRequested: sidebar.addScopeRequested()
                }

                ListView {
                    id: includedList
                    objectName: "includedScopesList"
                    Layout.fillWidth: true
                    Layout.fillHeight: true
                    Layout.minimumHeight: 72
                    model: sidebar.controller.scopes
                    spacing: 2
                    clip: true
                    boundsBehavior: Flickable.StopAtBounds
                    reuseItems: true

                    ScrollBar.vertical: FluentScrollBar { policy: ScrollBar.AsNeeded }

                    delegate: ScopeRow {
                        id: includedDelegate
                        required property string modelData
                        required property int index

                        width: includedList.width
                        path: modelData
                        scopeEnabled: sidebar.controller.enabledScopes.indexOf(modelData) >= 0
                        glyph: sidebar.isDriveRoot(modelData)
                               ? FluentTheme.glyphHardDrive : FluentTheme.glyphFolder
                        toggleName: "includedScopeToggle_" + index
                        toggleAccessibleName: qsTr("Scan %1").arg(modelData)
                        toggleOnDescription: qsTr("On. Included in the next scan")
                        toggleOffDescription: qsTr("Off. Not included in the next scan")
                        removeDescription: qsTr("Remove %1 from scan locations").arg(modelData)
                        onToggleRequested: function(requested) {
                            sidebar.controller.setScopeEnabled(includedDelegate.modelData, requested)
                        }
                        onRemoveRequested: sidebar.controller.removeScope(includedDelegate.modelData)
                    }

                    EmptyState {
                        anchors.fill: parent
                        visible: includedList.count === 0
                        glyph: FluentTheme.glyphFolder
                        title: qsTr("No scan locations")
                        description: qsTr("Add a folder or drive to begin.")
                        compact: true
                    }
                }
            }
        }

        Item {
            id: excludedSection
            objectName: "excludedScopesSection"
            SplitView.fillWidth: true
            SplitView.fillHeight: true
            SplitView.minimumHeight:
                sidebar.controller.excludedScopes.length === 0 ? 96 : 148

            ColumnLayout {
                anchors.fill: parent
                spacing: FluentTheme.space4

                SectionTitle {
                    Layout.fillWidth: true
                    Layout.preferredHeight: 40
                    title: qsTr("Skipped folders")
                    addText: qsTr("Add folder to skip")
                    addName: "addExcludedScopeButton"
                    addDescription: qsTr("Add a folder to skip during scans")
                    onAddRequested: sidebar.addExcludedScopeRequested()
                }

                ListView {
                    id: excludedList
                    objectName: "excludedScopesList"
                    Layout.fillWidth: true
                    Layout.fillHeight: true
                    Layout.minimumHeight: 40
                    model: sidebar.controller.excludedScopes
                    spacing: 2
                    clip: true
                    boundsBehavior: Flickable.StopAtBounds
                    reuseItems: true

                    ScrollBar.vertical: FluentScrollBar { policy: ScrollBar.AsNeeded }

                    delegate: ScopeRow {
                        id: excludedDelegate
                        required property string modelData
                        required property int index

                        width: excludedList.width
                        path: modelData
                        scopeEnabled: sidebar.controller.enabledExcludedScopes.indexOf(modelData) >= 0
                        glyph: FluentTheme.glyphBlocked
                        enabledTextColor: FluentTheme.textSecondary
                        toggleName: "excludedScopeToggle_" + index
                        toggleAccessibleName: qsTr("Skip %1").arg(modelData)
                        toggleOnDescription: qsTr("On. This folder is skipped and hidden from results")
                        toggleOffDescription: qsTr("Off. This folder is included again after the next scan")
                        removeDescription: qsTr("Remove %1 from skipped folders").arg(modelData)
                        onToggleRequested: function(requested) {
                            sidebar.controller.setExcludedScopeEnabled(
                                excludedDelegate.modelData, requested)
                        }
                        onRemoveRequested: sidebar.controller.removeExcludedScope(excludedDelegate.modelData)
                    }

                    EmptyState {
                        anchors.fill: parent
                        visible: excludedList.count === 0
                        title: qsTr("No skipped folders")
                        description: qsTr("Add a folder to skip it during scans.")
                        compact: true
                    }
                }
            }
        }
    }
}
