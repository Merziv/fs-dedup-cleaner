pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

Item {
    id: page

    required property var controller
    property real bottomClearance: 0

    property bool skippedFoldersExpanded: false

    signal addScopeRequested()
    signal addExcludedScopeRequested()

    objectName: "locationsPage"

    // A paused manual cache verification owns its durable cursor just like a
    // running one. Scope changes would invalidate that snapshot, so keep all
    // scope mutations visibly disabled until the run is cancelled.
    readonly property bool manualVerificationBusy:
        Number(page.controller.cacheVerificationState || 0) >= 1
        && Number(page.controller.cacheVerificationState || 0) <= 5

    // Scope edits are blocked while any operation owns the scan configuration.
    readonly property bool scopeEditingAllowed:
        !page.controller.scanning
        && !page.manualVerificationBusy
        && Number(page.controller.scanPhase || 0) === 0
        && !page.controller.scanIndexResetRequired
        && !page.controller.scanIndexResetInProgress

    function isDriveRoot(path) {
        return /^[A-Za-z]:[\\/]?$/.test(String(path || ""))
    }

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

    function storageEntryForPath(path) {
        const map = page.controller && page.controller.scopeStorageInfo
                ? page.controller.scopeStorageInfo : null
        if (!map)
            return null
        const key = page.normalizedRootKey(path)
        if (key.length > 0 && map[key] !== undefined && map[key] !== null)
            return map[key]
        return null
    }

    component LocationRow: Rectangle {
        id: locationRow

        required property string path
        required property bool scopeEnabled
        property bool scopeQuarantined: false
        required property string glyph
        required property string warningName
        required property string toggleName
        required property string toggleAccessibleName
        required property string toggleOnDescription
        required property string toggleOffDescription
        required property string removeName
        required property string removeDescription
        property bool showCapacity: false
        property string capacityBarName: ""
        property string capacityTextName: ""
        property var storageEntry: null
        property color enabledTextColor: FluentTheme.textPrimary

        signal toggleRequested(bool requested)
        signal removeRequested()

        readonly property bool hasValidStorage:
            locationRow.showCapacity
            && locationRow.storageEntry !== null
            && locationRow.storageEntry !== undefined
            && Boolean(locationRow.storageEntry.valid)
            && Number(locationRow.storageEntry.totalBytes || 0) > 0
        readonly property real freeBytes:
            locationRow.hasValidStorage ? Math.max(0, Number(locationRow.storageEntry.freeBytes || 0)) : 0
        readonly property real totalBytes:
            locationRow.hasValidStorage ? Math.max(1, Number(locationRow.storageEntry.totalBytes || 1)) : 1
        readonly property real usedRatio:
            locationRow.hasValidStorage
            ? Math.max(0, Math.min(1, (locationRow.totalBytes - locationRow.freeBytes) / locationRow.totalBytes))
            : 0
        readonly property int healthState:
            locationRow.storageEntry && locationRow.storageEntry.healthState !== undefined
            ? Number(locationRow.storageEntry.healthState) : 0
        readonly property string volumeLabel:
            locationRow.storageEntry && locationRow.storageEntry.label
            ? String(locationRow.storageEntry.label) : ""
        readonly property string healthWarning:
            locationRow.storageEntry && locationRow.storageEntry.healthWarning
            ? String(locationRow.storageEntry.healthWarning) : ""
        readonly property color capacityFillColor: {
            if (locationRow.healthState === 3 || (1.0 - locationRow.usedRatio) < 0.05)
                return FluentTheme.danger
            if (locationRow.healthState === 2 || (1.0 - locationRow.usedRatio) < 0.12)
                return FluentTheme.warning
            return FluentTheme.accent
        }

        implicitHeight: rowLayout.implicitHeight + FluentTheme.space12 * 2
        radius: FluentTheme.controlRadius
        color: rowHover.hovered ? FluentTheme.surfaceHover : FluentTheme.surfaceSecondary
        border.width: 1
        border.color: locationRow.scopeQuarantined
                      ? FluentTheme.withAlpha(FluentTheme.warning, 0.55)
                      : FluentTheme.stroke

        HoverHandler {
            id: rowHover
        }

        RowLayout {
            id: rowLayout
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.verticalCenter: parent.verticalCenter
            anchors.leftMargin: FluentTheme.space12
            anchors.rightMargin: FluentTheme.space8
            spacing: FluentTheme.space12

            CheckBox {
                id: scopeCheckBox
                objectName: locationRow.toggleName
                padding: 0
                implicitWidth: indicator ? indicator.implicitWidth : 20
                implicitHeight: indicator ? indicator.implicitHeight : 20
                contentItem: Item {
                    implicitWidth: scopeCheckBox.indicator ? scopeCheckBox.indicator.implicitWidth : 20
                    implicitHeight: scopeCheckBox.indicator ? scopeCheckBox.indicator.implicitHeight : 20
                }
                enabled: page.scopeEditingAllowed
                         && !page.controller.trashOperationInProgress
                Accessible.role: Accessible.CheckBox
                Accessible.checkable: true
                Accessible.checked: checked
                Accessible.name: locationRow.toggleAccessibleName
                Accessible.description: !enabled
                                        ? qsTr("Not available right now")
                                        : checked ? locationRow.toggleOnDescription
                                                  : locationRow.toggleOffDescription
                ToolTip.visible: hovered && !enabled
                ToolTip.delay: 400
                ToolTip.text: qsTr("Can't be changed while a scan or verification is running.")

                function requestToggle(nextChecked) {
                    if (!enabled)
                        return
                    locationRow.toggleRequested(nextChecked)
                    Qt.callLater(function() {
                        scopeCheckBox.checked = Qt.binding(function() {
                            return locationRow.scopeEnabled
                        })
                    })
                }

                onToggled: requestToggle(checked)
                Keys.onReturnPressed: function(event) {
                    requestToggle(!checked)
                    event.accepted = true
                }
                Keys.onEnterPressed: function(event) {
                    requestToggle(!checked)
                    event.accepted = true
                }
            }

            Binding {
                target: scopeCheckBox
                property: "checked"
                value: locationRow.scopeEnabled
            }

            FluentIcon {
                glyph: locationRow.glyph
                color: locationRow.scopeEnabled ? FluentTheme.textSecondary : FluentTheme.textDisabled
            }

            ColumnLayout {
                objectName: locationRow.toggleName + "_labelColumn"
                Layout.fillWidth: true
                Layout.minimumWidth: 0
                spacing: FluentTheme.space4

                TapHandler {
                    enabled: scopeCheckBox.enabled
                    onTapped: scopeCheckBox.requestToggle(!scopeCheckBox.checked)
                }

                RowLayout {
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    spacing: FluentTheme.space8

                    Text {
                        Layout.fillWidth: true
                        Layout.minimumWidth: 0
                        text: locationRow.volumeLabel.length > 0 && page.isDriveRoot(locationRow.path)
                              ? qsTr("%1 (%2)").arg(locationRow.volumeLabel).arg(locationRow.path)
                              : locationRow.path
                        color: locationRow.scopeEnabled
                               ? locationRow.enabledTextColor : FluentTheme.textTertiary
                        font.family: locationRow.scopeEnabled
                                     ? FluentTheme.strongFontFamily : FluentTheme.fontFamily
                        font.pixelSize: FluentTheme.fontBody
                        maximumLineCount: 1
                        elide: Text.ElideMiddle
                        ToolTip.visible: pathHover.hovered && (truncated || locationRow.scopeQuarantined)
                        ToolTip.text: locationRow.scopeQuarantined
                                      ? qsTr("%1 — couldn't be authorized (missing or inaccessible). Remove or turn it off to re-enable moving files.")
                                        .arg(locationRow.path)
                                      : locationRow.path

                        HoverHandler { id: pathHover }
                    }

                    Text {
                        objectName: locationRow.capacityTextName
                        visible: locationRow.hasValidStorage
                        text: locationRow.hasValidStorage
                              ? qsTr("%1 free of %2")
                                .arg(page.controller.formatBytesForUi(locationRow.freeBytes))
                                .arg(page.controller.formatBytesForUi(locationRow.totalBytes))
                              : ""
                        color: locationRow.healthWarning.length > 0
                               ? FluentTheme.warning : FluentTheme.textSecondary
                        font.family: FluentTheme.fontFamily
                        font.pixelSize: FluentTheme.fontCaption
                        font.features: FluentTheme.fontFeaturesTabular
                        ToolTip.visible: capacityHover.hovered && locationRow.healthWarning.length > 0
                        ToolTip.text: locationRow.healthWarning

                        HoverHandler { id: capacityHover }
                    }
                }

                Rectangle {
                    objectName: locationRow.capacityBarName
                    visible: locationRow.hasValidStorage
                    Layout.fillWidth: true
                    Layout.preferredHeight: 4
                    radius: 2
                    color: FluentTheme.stroke

                    Rectangle {
                        anchors.left: parent.left
                        anchors.top: parent.top
                        anchors.bottom: parent.bottom
                        width: Math.round(parent.width * locationRow.usedRatio)
                        radius: 2
                        color: locationRow.capacityFillColor
                    }
                }
            }

            FluentIcon {
                id: warningIcon
                objectName: locationRow.warningName
                visible: locationRow.scopeQuarantined
                glyph: FluentTheme.glyphWarning
                color: FluentTheme.warning
                Accessible.ignored: !visible
                Accessible.role: Accessible.StaticText
                Accessible.name: qsTr("%1 needs attention").arg(locationRow.path)
                Accessible.description: qsTr("This folder couldn't be authorized (missing or inaccessible). Remove or turn it off to re-enable moving files.")
                ToolTip.visible: warningHover.hovered
                ToolTip.text: Accessible.description

                HoverHandler { id: warningHover }
            }

            FluentButton {
                id: removeButton
                objectName: locationRow.removeName
                kind: "subtle"
                iconOnly: true
                iconGlyph: FluentTheme.glyphCancel
                text: qsTr("Remove")
                enabled: page.scopeEditingAllowed
                         && !page.controller.trashOperationInProgress
                accessibleDescription: locationRow.removeDescription
                onClicked: locationRow.removeRequested()
            }
        }
    }

    Flickable {
        id: locationsFlickable
        objectName: "locationsFlickable"
        anchors.fill: parent
        clip: true
        contentWidth: width
        contentHeight: locationsContent.implicitHeight + FluentTheme.space24 * 2
        bottomMargin: page.bottomClearance
        boundsBehavior: Flickable.StopAtBounds

        ScrollBar.vertical: FluentScrollBar { policy: ScrollBar.AsNeeded }

        ColumnLayout {
            id: locationsContent
            x: Math.max(FluentTheme.space24, Math.round((locationsFlickable.width - width) / 2))
            y: FluentTheme.space24
            width: Math.min(960, Math.max(320, locationsFlickable.width - FluentTheme.space24 * 2))
            spacing: FluentTheme.space16

            // Section 1: Scan locations
            FluentSurface {
                id: includedSection
                objectName: "includedScopesSection"
                Layout.fillWidth: true
                implicitHeight: includedColumn.implicitHeight + FluentTheme.space16 * 2

                ColumnLayout {
                    id: includedColumn
                    anchors.fill: parent
                    anchors.margins: FluentTheme.space16
                    spacing: FluentTheme.space12

                    RowLayout {
                        Layout.fillWidth: true
                        spacing: FluentTheme.space12

                        SectionHeader {
                            Layout.fillWidth: true
                            title: qsTr("Scan locations")
                            subtitle: qsTr("Choose drives and folders to include in duplicate scans.")
                        }

                        FluentButton {
                            objectName: "addScopeButton"
                            kind: "primary"
                            iconGlyph: FluentTheme.glyphAdd
                            text: qsTr("Add folder or drive")
                            enabled: page.scopeEditingAllowed
                            accessibleDescription: qsTr("Add a folder or drive to scan")
                            onClicked: page.addScopeRequested()
                        }
                    }

                    ColumnLayout {
                        id: includedScopesList
                        objectName: "includedScopesList"
                        Layout.fillWidth: true
                        spacing: FluentTheme.space8

                        Repeater {
                            model: page.controller.scopes

                            delegate: LocationRow {
                                id: includedDelegate
                                required property string modelData
                                required property int index

                                Layout.fillWidth: true
                                objectName: "includedScopeRow_" + includedDelegate.index
                                path: includedDelegate.modelData
                                scopeEnabled: page.controller.enabledScopes.indexOf(includedDelegate.modelData) >= 0
                                scopeQuarantined: page.controller.quarantinedScopes.indexOf(includedDelegate.modelData) >= 0
                                glyph: page.isDriveRoot(includedDelegate.modelData)
                                       ? FluentTheme.glyphHardDrive : FluentTheme.glyphFolder
                                warningName: "includedScopeWarning_" + includedDelegate.index
                                toggleName: "includedScopeToggle_" + includedDelegate.index
                                toggleAccessibleName: qsTr("Scan %1").arg(includedDelegate.modelData)
                                toggleOnDescription: qsTr("On. Included in the next scan")
                                toggleOffDescription: qsTr("Off. Not included in the next scan")
                                removeName: "removeIncludedScopeButton_" + includedDelegate.index
                                removeDescription: qsTr("Remove %1 from scan locations").arg(includedDelegate.modelData)
                                showCapacity: true
                                capacityBarName: "includedScopeCapacityBar_" + includedDelegate.index
                                capacityTextName: "includedScopeCapacityText_" + includedDelegate.index
                                storageEntry: page.storageEntryForPath(includedDelegate.modelData)
                                onToggleRequested: function(requested) {
                                    page.controller.setScopeEnabled(includedDelegate.modelData, requested)
                                }
                                onRemoveRequested: page.controller.removeScope(includedDelegate.modelData)
                            }
                        }

                        EmptyState {
                            Layout.fillWidth: true
                            visible: page.controller.scopes.length === 0
                            glyph: FluentTheme.glyphFolder
                            title: qsTr("No scan locations")
                            description: qsTr("Add a folder or drive to begin scanning for duplicates.")
                            compact: true
                        }
                    }
                }
            }

            // Section 2: Scan priority card (Cleanup mode)
            FluentSurface {
                id: prioritizeLargestFilesCard
                objectName: "prioritizeLargestFilesCard"
                Layout.fillWidth: true
                implicitHeight: priorityRow.implicitHeight + FluentTheme.space16 * 2

                RowLayout {
                    id: priorityRow
                    anchors.fill: parent
                    anchors.margins: FluentTheme.space16
                    spacing: FluentTheme.space12

                    CheckBox {
                        id: locationsCleanupModeToggle
                        objectName: "locationsCleanupModeToggle"
                        padding: 0
                        implicitWidth: indicator ? indicator.implicitWidth : 20
                        implicitHeight: indicator ? indicator.implicitHeight : 20
                        contentItem: Item {
                            implicitWidth: locationsCleanupModeToggle.indicator
                                           ? locationsCleanupModeToggle.indicator.implicitWidth : 20
                            implicitHeight: locationsCleanupModeToggle.indicator
                                            ? locationsCleanupModeToggle.indicator.implicitHeight : 20
                        }
                        enabled: page.scopeEditingAllowed
                        Accessible.role: Accessible.CheckBox
                        Accessible.checkable: true
                        Accessible.checked: checked
                        Accessible.name: qsTr("Prioritize largest files first")
                        Accessible.description: enabled
                                                ? qsTr("Check the largest files first so big space savings appear early. Results stay the same.")
                                                : qsTr("Can't be changed during a scan.")
                        ToolTip.visible: hovered && !enabled
                        ToolTip.delay: 400
                        ToolTip.text: qsTr("Can't be changed during a scan.")

                        function requestCleanupMode(requested) {
                            if (!enabled)
                                return
                            page.controller.cleanupModeEnabled = requested
                            Qt.callLater(function() {
                                locationsCleanupModeToggle.checked = Qt.binding(function() {
                                    return Boolean(page.controller.cleanupModeEnabled)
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
                        target: locationsCleanupModeToggle
                        property: "checked"
                        value: Boolean(page.controller.cleanupModeEnabled)
                    }

                    ColumnLayout {
                        objectName: "locationsCleanupModeLabelColumn"
                        Layout.fillWidth: true
                        Layout.minimumWidth: 0
                        spacing: 2

                        TapHandler {
                            enabled: locationsCleanupModeToggle.enabled
                            onTapped: locationsCleanupModeToggle.requestCleanupMode(
                                          !locationsCleanupModeToggle.checked)
                        }

                        Text {
                            Layout.fillWidth: true
                            text: qsTr("Prioritize largest files first")
                            color: locationsCleanupModeToggle.enabled
                                   ? FluentTheme.textPrimary : FluentTheme.textDisabled
                            font.family: FluentTheme.strongFontFamily
                            font.pixelSize: FluentTheme.fontBody
                            wrapMode: Text.Wrap
                        }

                        Text {
                            Layout.fillWidth: true
                            text: qsTr("Scan large videos and photos first (Cleanup mode) so the biggest space savings appear sooner. Final duplicate results stay the same.")
                            color: FluentTheme.textSecondary
                            font.family: FluentTheme.fontFamily
                            font.pixelSize: FluentTheme.fontCaption
                            wrapMode: Text.Wrap
                        }
                    }
                }
            }

            // Section 3: Collapsible Skipped folders
            FluentSurface {
                id: excludedSection
                objectName: "excludedScopesSection"
                Layout.fillWidth: true
                implicitHeight: excludedColumn.implicitHeight + FluentTheme.space16 * 2

                ColumnLayout {
                    id: excludedColumn
                    anchors.fill: parent
                    anchors.margins: FluentTheme.space16
                    spacing: FluentTheme.space12

                    RowLayout {
                        Layout.fillWidth: true
                        spacing: FluentTheme.space8

                        AbstractButton {
                            id: skippedFoldersToggleButton
                            objectName: "skippedFoldersToggleButton"
                            Layout.fillWidth: true
                            implicitHeight: skippedHeaderRow.implicitHeight + FluentTheme.space8
                            hoverEnabled: true
                            focusPolicy: Qt.StrongFocus
                            Accessible.role: Accessible.Button
                            Accessible.name: qsTr("Skipped folders (%1)")
                                             .arg(page.controller.formatCountForUi(
                                                      page.controller.excludedScopes.length))
                            Accessible.description: page.skippedFoldersExpanded
                                                    ? qsTr("Collapse skipped folders list")
                                                    : qsTr("Expand skipped folders list")
                            onClicked: page.skippedFoldersExpanded = !page.skippedFoldersExpanded

                            background: Rectangle {
                                radius: FluentTheme.controlRadius
                                color: skippedFoldersToggleButton.down
                                       ? FluentTheme.surfacePressed
                                       : skippedFoldersToggleButton.hovered
                                         ? FluentTheme.surfaceHover : "transparent"
                                border.width: skippedFoldersToggleButton.visualFocus ? 2 : 0
                                border.color: FluentTheme.accent
                            }

                            contentItem: RowLayout {
                                id: skippedHeaderRow
                                spacing: FluentTheme.space8

                                FluentIcon {
                                    glyph: page.skippedFoldersExpanded
                                           ? FluentTheme.glyphChevronDownSmall
                                           : FluentTheme.glyphChevronRightSmall
                                    size: 12
                                    color: FluentTheme.textSecondary
                                }

                                Text {
                                    text: qsTr("Skipped folders")
                                    color: FluentTheme.textPrimary
                                    font.family: FluentTheme.strongFontFamily
                                    font.pixelSize: 16
                                    verticalAlignment: Text.AlignVCenter
                                }

                                StatusBadge {
                                    id: skippedFoldersCountBadge
                                    objectName: "skippedFoldersCountBadge"
                                    text: page.controller.formatCountForUi(
                                              page.controller.excludedScopes.length)
                                    tone: "neutral"
                                }

                                Item { Layout.fillWidth: true }
                            }
                        }

                        FluentButton {
                            objectName: "addExcludedScopeButton"
                            kind: "standard"
                            iconGlyph: FluentTheme.glyphAdd
                            text: qsTr("Add folder to skip")
                            enabled: page.scopeEditingAllowed
                            accessibleDescription: qsTr("Add a folder to skip during scans")
                            onClicked: page.addExcludedScopeRequested()
                        }
                    }

                    ColumnLayout {
                        id: skippedFoldersContent
                        objectName: "skippedFoldersContent"
                        Layout.fillWidth: true
                        visible: page.skippedFoldersExpanded
                        spacing: FluentTheme.space8

                        ColumnLayout {
                            id: excludedScopesList
                            objectName: "excludedScopesList"
                            Layout.fillWidth: true
                            spacing: FluentTheme.space8

                            Repeater {
                                model: page.controller.excludedScopes

                                delegate: LocationRow {
                                    id: excludedDelegate
                                    required property string modelData
                                    required property int index

                                    Layout.fillWidth: true
                                    objectName: "excludedScopeRow_" + excludedDelegate.index
                                    path: excludedDelegate.modelData
                                    scopeEnabled: page.controller.enabledExcludedScopes.indexOf(excludedDelegate.modelData) >= 0
                                    scopeQuarantined: page.controller.quarantinedScopes.indexOf(excludedDelegate.modelData) >= 0
                                    glyph: FluentTheme.glyphBlocked
                                    warningName: "excludedScopeWarning_" + excludedDelegate.index
                                    enabledTextColor: FluentTheme.textSecondary
                                    toggleName: "excludedScopeToggle_" + excludedDelegate.index
                                    toggleAccessibleName: qsTr("Skip %1").arg(excludedDelegate.modelData)
                                    toggleOnDescription: qsTr("On. This folder is skipped and hidden from results")
                                    toggleOffDescription: qsTr("Off. This folder is included again after the next scan")
                                    removeName: "removeExcludedScopeButton_" + excludedDelegate.index
                                    removeDescription: qsTr("Remove %1 from skipped folders").arg(excludedDelegate.modelData)
                                    onToggleRequested: function(requested) {
                                        page.controller.setExcludedScopeEnabled(
                                            excludedDelegate.modelData, requested)
                                    }
                                    onRemoveRequested: page.controller.removeExcludedScope(excludedDelegate.modelData)
                                }
                            }

                            EmptyState {
                                Layout.fillWidth: true
                                visible: page.controller.excludedScopes.length === 0
                                title: qsTr("No skipped folders")
                                description: qsTr("Add a folder to skip it during scans.")
                                compact: true
                            }
                        }
                    }
                }
            }
        }
    }
}
