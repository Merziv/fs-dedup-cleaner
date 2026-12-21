pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

Item {
    id: rail

    required property var controller
    required property int activePageIndex
    property bool micaActive: false
    property bool hasScanFailure: false

    signal pageSelected(int index)

    objectName: "navigationRail"
    implicitWidth: FluentTheme.navRailWidth

    readonly property int enabledScopeCount:
        rail.controller && rail.controller.enabledScopes
        ? rail.controller.enabledScopes.length : 0

    readonly property bool healthAttention:
        Boolean(rail.controller)
        && (Number(rail.controller.directoryIssueActiveCount || 0) > 0
            || Number(rail.controller.cacheHealthUnavailableCount || 0) > 0
            || Number(rail.controller.cacheHealthUnresolvedCount || 0) > 0
            || Number(rail.controller.unresolvedTrashHistoryCount || 0) > 0
            || rail.hasScanFailure)

    readonly property bool healthCritical:
        Boolean(rail.controller)
        && (Number(rail.controller.unresolvedTrashHistoryCount || 0) > 0
            || rail.hasScanFailure)

    function focusTabAt(targetIndex) {
        const clamped = Math.max(0, Math.min(3, targetIndex))
        const targets = [navOverviewButton, navReviewButton, navLocationsButton, navHealthButton]
        targets[clamped].forceActiveFocus()
    }

    component NavRailButton: AbstractButton {
        id: navButton

        required property int pageIndex
        required property string glyph
        required property string labelText
        property string accessibleDescriptionText: ""
        property int badgeCount: 0
        property string badgeObjectName: ""
        property bool attentionActive: false
        property bool attentionCritical: false
        property string attentionObjectName: ""

        readonly property bool isCurrent: rail.activePageIndex === navButton.pageIndex

        Layout.fillWidth: true
        Layout.preferredHeight: 54
        Layout.leftMargin: FluentTheme.space4
        Layout.rightMargin: FluentTheme.space4
        hoverEnabled: true
        focusPolicy: Qt.StrongFocus
        checkable: false

        Binding {
            target: navButton
            property: "checked"
            value: navButton.isCurrent
        }

        Accessible.role: Accessible.PageTab
        Accessible.selected: navButton.isCurrent
        Accessible.name: navButton.badgeCount > 0
                         ? qsTr("%1 (%2)").arg(navButton.labelText).arg(navButton.badgeCount)
                         : navButton.attentionActive
                           ? qsTr("%1 (attention needed)").arg(navButton.labelText)
                           : navButton.labelText
        Accessible.description: navButton.accessibleDescriptionText

        ToolTip.visible: hovered && navButton.accessibleDescriptionText.length > 0
        ToolTip.delay: 500
        ToolTip.text: navButton.accessibleDescriptionText

        onClicked: rail.pageSelected(navButton.pageIndex)

        Keys.onUpPressed: function(event) {
            rail.focusTabAt(navButton.pageIndex - 1)
            event.accepted = true
        }
        Keys.onDownPressed: function(event) {
            rail.focusTabAt(navButton.pageIndex + 1)
            event.accepted = true
        }

        background: Rectangle {
            radius: FluentTheme.controlRadius
            color: navButton.down
                   ? FluentTheme.surfacePressed
                   : navButton.isCurrent
                     ? FluentTheme.surfaceHover
                     : navButton.hovered
                       ? FluentTheme.surfaceHover
                       : "transparent"
            border.width: navButton.visualFocus ? 2 : 0
            border.color: FluentTheme.accent

            Rectangle {
                anchors.left: parent.left
                anchors.leftMargin: 1
                anchors.verticalCenter: parent.verticalCenter
                width: 3
                height: 20
                radius: 1.5
                visible: navButton.isCurrent
                color: FluentTheme.accent
            }
        }

        contentItem: Item {
            ColumnLayout {
                anchors.centerIn: parent
                spacing: 3

                Item {
                    Layout.alignment: Qt.AlignHCenter
                    implicitWidth: 24
                    implicitHeight: 20

                    FluentIcon {
                        anchors.centerIn: parent
                        glyph: navButton.glyph
                        size: 16
                        color: navButton.isCurrent
                               ? FluentTheme.accent
                               : FluentTheme.textPrimary
                    }

                    Rectangle {
                        objectName: navButton.badgeObjectName
                        visible: navButton.badgeObjectName.length > 0 && navButton.badgeCount > 0
                        anchors.top: parent.top
                        anchors.topMargin: -4
                        anchors.right: parent.right
                        anchors.rightMargin: -10
                        implicitWidth: Math.max(16, badgeText.implicitWidth + 8)
                        implicitHeight: 16
                        radius: 8
                        color: FluentTheme.accent

                        Text {
                            id: badgeText
                            anchors.centerIn: parent
                            text: rail.controller
                                  ? rail.controller.formatCountForUi(navButton.badgeCount)
                                  : String(navButton.badgeCount)
                            color: FluentTheme.accentText
                            font.family: FluentTheme.strongFontFamily
                            font.pixelSize: 10
                            font.features: FluentTheme.fontFeaturesTabular
                            Accessible.ignored: true
                        }
                    }

                    Rectangle {
                        objectName: navButton.attentionObjectName
                        visible: navButton.attentionObjectName.length > 0 && navButton.attentionActive
                        anchors.top: parent.top
                        anchors.topMargin: -2
                        anchors.right: parent.right
                        anchors.rightMargin: -4
                        width: 8
                        height: 8
                        radius: 4
                        color: navButton.attentionCritical
                               ? FluentTheme.danger
                               : FluentTheme.warning
                    }
                }

                Text {
                    Layout.alignment: Qt.AlignHCenter
                    text: navButton.labelText
                    color: navButton.isCurrent
                           ? FluentTheme.textPrimary
                           : FluentTheme.textSecondary
                    font.family: navButton.isCurrent
                                 ? FluentTheme.strongFontFamily
                                 : FluentTheme.fontFamily
                    font.pixelSize: 10
                    elide: Text.ElideRight
                    Accessible.ignored: true
                }
            }
        }
    }

    Rectangle {
        anchors.fill: parent
        color: rail.micaActive ? FluentTheme.micaChromeTint : FluentTheme.canvas
    }

    ColumnLayout {
        anchors.fill: parent
        anchors.topMargin: FluentTheme.space8
        anchors.bottomMargin: FluentTheme.space8
        spacing: FluentTheme.space4

        NavRailButton {
            id: navOverviewButton
            objectName: "navOverviewButton"
            pageIndex: 0
            glyph: FluentTheme.glyphHome
            labelText: qsTr("Overview")
            accessibleDescriptionText: qsTr("Summary of duplicate space savings and starting points")
        }

        NavRailButton {
            id: navReviewButton
            objectName: "navReviewButton"
            pageIndex: 1
            glyph: FluentTheme.glyphViewAll
            labelText: qsTr("Review")
            accessibleDescriptionText: qsTr("Inspect duplicate groups and select copies to remove")
        }

        NavRailButton {
            id: navLocationsButton
            objectName: "navLocationsButton"
            pageIndex: 2
            glyph: FluentTheme.glyphHardDrive
            labelText: qsTr("Locations")
            badgeCount: rail.enabledScopeCount
            badgeObjectName: "navLocationsCountBadge"
            accessibleDescriptionText: rail.enabledScopeCount === 1
                                       ? qsTr("Manage scan drives and skipped folders (1 enabled)")
                                       : qsTr("Manage scan drives and skipped folders (%1 enabled)")
                                         .arg(rail.enabledScopeCount)
        }

        NavRailButton {
            id: navHealthButton
            objectName: "navHealthButton"
            pageIndex: 3
            glyph: FluentTheme.glyphHealth
            labelText: qsTr("Health")
            attentionActive: rail.healthAttention
            attentionCritical: rail.healthCritical
            attentionObjectName: "navHealthAttentionDot"
            accessibleDescriptionText: rail.healthAttention
                                       ? qsTr("Diagnostics and recovery items need attention")
                                       : qsTr("View scan problems, saved results health, and diagnostics")
        }

        Item {
            Layout.fillHeight: true
        }
    }
}
