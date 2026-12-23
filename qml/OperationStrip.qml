pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

Rectangle {
    id: root

    property string title: ""
    property string detail: ""
    property bool wrapDetail: false
    property string secondaryDetail: ""
    // Optional scope summaries in display order. Each entry is a string or a map with
    // `summary`/`text` and `accessibleText`. When set, they replace the plain secondaryDetail line
    // with up to two wrapped lines.
    property var scopeSummaries: []
    // Most users don't need per-location progress, and the Details dialog has the full breakdown.
    // Set this to show it in the strip and its accessible description.
    property bool showScopeDetails: false
    property string conciseAlert: ""
    property string tone: "info"
    property bool busy: false
    // A paused operation keeps its status and layout but shows no activity, and no percentage while
    // the discovery plan is still open.
    property bool progressVisible: busy
    property bool indeterminate: false
    property real progress: 0
    property int announcementInterval: 5000
    property bool actionVisible: false
    property bool actionEnabled: true
    property string actionText: ""
    property bool detailsVisible: false
    property bool detailsEnabled: true
    property string detailsText: qsTr("Details")
    // Keeps the buttons from jumping when a scan packet briefly arrives without its scope
    // breakdown. It only reserves height and holds no old text. Cleared when the operation ends and
    // measured again when the width changes.
    property real busyHeightFloor: 0
    property int busyLayoutRevision: 0
    signal actionTriggered()
    signal detailsTriggered()

    readonly property string announcementText: {
        var parts = []
        if (title.length > 0)
            parts.push(title)
        if (detail.length > 0)
            parts.push(detail)
        return parts.join(". ")
    }
    readonly property bool hasStructuredScopes: scopeSummaries
                                                    && scopeSummaries.length > 0
    readonly property string scopeAccessibleText: {
        if (!hasStructuredScopes)
            return secondaryDetail

        var parts = []
        for (var index = 0; index < scopeSummaries.length; ++index) {
            var item = scopeSummaries[index]
            if (typeof item === "string")
                parts.push(item)
            else if (item && item.accessibleText)
                parts.push(item.accessibleText)
            else if (item && item.summary)
                parts.push(item.summary)
            else if (item && item.text)
                parts.push(item.text)
        }
        return parts.join(". ")
    }
    property string lastAnnouncedText: ""

    readonly property color toneColor: FluentTheme.toneColor(tone)
    readonly property bool alerting: tone === "warning" || tone === "error" || tone === "danger"

    readonly property real naturalHeight: content.implicitHeight + FluentTheme.space8 * 2
    implicitHeight: Math.max(naturalHeight, busyHeightFloor)
    // Normal progress has no background. Warnings and errors use the WinUI InfoBar tint, so they
    // are the only coloured band on screen.
    color: alerting ? FluentTheme.toneBackground(tone) : "transparent"

    Accessible.name: title
    Accessible.description: {
        var parts = []
        if (detail.length > 0)
            parts.push(detail)
        if (showScopeDetails && scopeAccessibleText.length > 0)
            parts.push(scopeAccessibleText)
        if (conciseAlert.length > 0)
            parts.push(conciseAlert)
        return parts.join(". ")
    }

    onBusyChanged: {
        if (busy)
            // If the strip already had its natural height while idle, implicitHeight doesn't change
            // when it becomes busy and onImplicitHeightChanged never sets the floor. Set it here,
            // before a packet without scopes arrives.
            busyHeightFloor = Math.max(busyHeightFloor, naturalHeight)
        else {
            ++busyLayoutRevision
            busyHeightFloor = 0
        }
    }
    onWidthChanged: {
        if (!busy)
            return

        // Keep the old floor while the layout reflows, or the buttons move for one frame. Measure
        // again at the final width. The revision check drops callbacks queued for a width in
        // between.
        ++busyLayoutRevision
        const revision = busyLayoutRevision
        Qt.callLater(function() {
            if (root.busy && root.busyLayoutRevision === revision)
                root.busyHeightFloor = root.naturalHeight
        })
    }
    function scopeSummaryAt(index) {
        var item = scopeSummaries[index]
        if (typeof item === "string")
            return item
        if (item && item.summary)
            return item.summary
        if (item && item.text)
            return item.text
        return ""
    }

    function requiredScopeLines(visibleCount, availableWidth) {
        if (availableWidth <= 0)
            return Number.MAX_SAFE_INTEGER

        // A location path can be much longer than the strip. The delegate elides it in the middle
        // to this width, so measure with the same limit. Otherwise a single long path ends up
        // behind "+1 locations" although it fits on one line.
        var boundedWidth = function(text) {
            return Math.min(availableWidth, scopeMetrics.advanceWidth(text))
        }
        var lineWidth = 0
        var lines = 1
        var addWidth = function(itemWidth) {
            if (lineWidth === 0) {
                lineWidth = itemWidth
            } else if (lineWidth + scopeFlow.spacing + itemWidth <= availableWidth) {
                lineWidth += scopeFlow.spacing + itemWidth
            } else {
                ++lines
                lineWidth = itemWidth
            }
        }

        for (var index = 0; index < visibleCount; ++index)
            addWidth(boundedWidth(scopeSummaryAt(index)))

        if (visibleCount < scopeSummaries.length)
            addWidth(boundedWidth(qsTr("+%1 more")
                                  .arg(scopeSummaries.length - visibleCount)))
        return lines
    }

    function measuredScopeCount(availableWidth) {
        if (!hasStructuredScopes)
            return 0
        for (var count = scopeSummaries.length; count >= 0; --count) {
            if (requiredScopeLines(count, availableWidth) <= 2)
                return count
        }
        return 0
    }

    FontMetrics {
        id: scopeMetrics
        font.family: FluentTheme.fontFamily
        font.pixelSize: FluentTheme.fontCaption
    }

    function announceCurrentStatus() {
        if (!visible || announcementText.length === 0
                || announcementText === lastAnnouncedText)
            return
        Accessible.announce(announcementText)
        lastAnnouncedText = announcementText
    }

    onVisibleChanged: {
        if (visible)
            Qt.callLater(announceCurrentStatus)
    }
    onTitleChanged: Qt.callLater(announceCurrentStatus)

    Timer {
        interval: Math.max(100, root.announcementInterval)
        running: root.visible && root.busy
        repeat: true
        onTriggered: root.announceCurrentStatus()
    }

    RowLayout {
        id: content
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: parent.top
        anchors.leftMargin: FluentTheme.space16
        anchors.rightMargin: FluentTheme.space12
        anchors.topMargin: FluentTheme.space8
        spacing: FluentTheme.space12

        // Watch the content height here. root.implicitHeight includes busyHeightFloor, so listening
        // to it while setting the floor gives a binding-loop warning when a packet changes the
        // scope breakdown.
        onImplicitHeightChanged: {
            if (root.busy)
                root.busyHeightFloor = Math.max(root.busyHeightFloor, root.naturalHeight)
        }

        Item {
            Layout.preferredWidth: 20
            Layout.preferredHeight: 20
            Layout.alignment: Qt.AlignTop

            BusyIndicator {
                anchors.fill: parent
                padding: 0
                visible: root.busy && root.progressVisible
                running: visible
                Accessible.ignored: true
            }

            FluentIcon {
                anchors.centerIn: parent
                visible: !(root.busy && root.progressVisible)
                glyph: root.busy ? FluentTheme.glyphPause : FluentTheme.toneGlyph(root.tone)
                color: root.alerting ? root.toneColor
                                     : root.busy ? FluentTheme.textSecondary : FluentTheme.accent
            }
        }

        GridLayout {
            id: textGrid

            Layout.fillWidth: true
            Layout.minimumWidth: 0
            columns: 2
            columnSpacing: FluentTheme.space8
            rowSpacing: 2

            // Sized from its own text only: binding a constraint to the grid's
            // width would feed the layout back into itself.
            Text {
                objectName: "operationStripTitleText"
                Layout.row: 0
                Layout.column: 0
                Layout.columnSpan: root.wrapDetail || !detailText.visible ? 2 : 1
                Layout.fillWidth: true
                Layout.minimumWidth: Math.min(implicitWidth, 96)
                Layout.maximumWidth: implicitWidth
                Layout.alignment: Qt.AlignLeft | Qt.AlignTop
                text: root.title
                color: FluentTheme.textPrimary
                font.family: FluentTheme.fontFamily
                font.pixelSize: FluentTheme.fontBody
                font.weight: Font.DemiBold
                wrapMode: detailText.visible ? Text.NoWrap : Text.Wrap
                maximumLineCount: 8
                elide: Text.ElideRight
            }

            // Beside the title for a one-line status; below it when the detail
            // is an action the user must read in full.
            Text {
                id: detailText
                objectName: "operationStripDetailText"
                Layout.row: root.wrapDetail || !detailText.visible ? 1 : 0
                Layout.column: root.wrapDetail || !detailText.visible ? 0 : 1
                Layout.columnSpan: root.wrapDetail || !detailText.visible ? 2 : 1
                Layout.fillWidth: true
                Layout.minimumWidth: 0
                Layout.alignment: Qt.AlignLeft | Qt.AlignTop
                // Some statuses arrive with the same text as title and detail.
                visible: text.length > 0 && text !== root.title
                text: root.detail
                color: FluentTheme.textSecondary
                font.family: FluentTheme.fontFamily
                font.pixelSize: FluentTheme.fontBody
                wrapMode: root.wrapDetail ? Text.Wrap : Text.NoWrap
                elide: root.wrapDetail ? Text.ElideNone : Text.ElideRight
            }

            Text {
                Layout.row: 2
                Layout.column: 0
                Layout.columnSpan: 2
                Layout.fillWidth: true
                Layout.minimumWidth: 0
                visible: root.showScopeDetails && !root.hasStructuredScopes && text.length > 0
                text: root.secondaryDetail
                color: FluentTheme.textSecondary
                font.family: FluentTheme.fontFamily
                font.pixelSize: FluentTheme.fontCaption
                elide: Text.ElideRight
                maximumLineCount: 1
                Accessible.ignored: true
            }

            Flow {
                id: scopeFlow
                objectName: "operationStripScopeFlow"
                Layout.row: 3
                Layout.column: 0
                Layout.columnSpan: 2
                Layout.fillWidth: true
                Layout.minimumWidth: 0
                visible: root.showScopeDetails && root.hasStructuredScopes
                spacing: FluentTheme.space16
                clip: true

                readonly property int displayedCount: root.measuredScopeCount(width)

                Repeater {
                    model: root.scopeSummaries

                    delegate: Text {
                        required property int index
                        visible: index < scopeFlow.displayedCount
                        text: root.scopeSummaryAt(index)
                        // Keep even one deeply nested path inside the strip. Screen readers get the
                        // full text from the parent's accessible description.
                        width: Math.min(implicitWidth, Math.max(1, scopeFlow.width))
                        elide: Text.ElideMiddle
                        maximumLineCount: 1
                        color: FluentTheme.textSecondary
                        font.family: FluentTheme.fontFamily
                        font.pixelSize: FluentTheme.fontCaption
                        Accessible.ignored: true
                    }
                }

                Text {
                    visible: scopeFlow.displayedCount < root.scopeSummaries.length
                    text: qsTr("+%1 more")
                          .arg(root.scopeSummaries.length - scopeFlow.displayedCount)
                    color: FluentTheme.textSecondary
                    font.family: FluentTheme.fontFamily
                    font.pixelSize: FluentTheme.fontCaption
                    Accessible.ignored: true
                }
            }

            RowLayout {
                Layout.row: 4
                Layout.column: 0
                Layout.columnSpan: 2
                Layout.fillWidth: true
                Layout.minimumWidth: 0
                visible: root.conciseAlert.length > 0
                spacing: FluentTheme.space4

                FluentIcon {
                    glyph: FluentTheme.glyphWarning
                    size: FluentTheme.fontCaption
                    color: FluentTheme.warning
                }

                Text {
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    text: root.conciseAlert
                    color: FluentTheme.warning
                    font.family: FluentTheme.fontFamily
                    font.pixelSize: FluentTheme.fontCaption
                    elide: Text.ElideRight
                    maximumLineCount: 1
                    Accessible.ignored: true
                }
            }
        }

        RowLayout {
            Layout.alignment: Qt.AlignTop
            spacing: FluentTheme.space8

            FluentButton {
                objectName: "operationStripDetailsButton"
                visible: root.detailsVisible
                enabled: root.detailsEnabled
                text: root.detailsText
                kind: "subtle"
                accessibleDescription: qsTr("Show scan progress and details")
                onClicked: root.detailsTriggered()
            }

            FluentButton {
                objectName: "operationStripActionButton"
                visible: root.actionVisible
                enabled: root.actionEnabled
                text: root.actionText
                kind: "standard"
                accessibleDescription: qsTr("Try this location again. Progress so far is kept.")
                onClicked: root.actionTriggered()
            }
        }
    }

    // A thin progress line on the bottom edge, like a WinUI page loading bar.
    ProgressBar {
        objectName: "operationStripProgressBar"
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        visible: root.progressVisible
        indeterminate: root.indeterminate
        from: 0
        to: 1
        value: Math.max(0, Math.min(1, root.progress))
        Accessible.name: root.title
        Accessible.description: root.indeterminate
                                ? qsTr("In progress")
                                : qsTr("%1 percent complete").arg(Math.round(value * 100))
    }
}
