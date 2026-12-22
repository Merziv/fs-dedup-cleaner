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
    // Optional structured scope summaries, in configured display order.  Each
    // entry may be a string or a map with `summary`/`text` and
    // `accessibleText` fields.  When supplied, this replaces the plain
    // secondaryDetail line with up to two measured, wrapping lines.
    property var scopeSummaries: []
    // Per-location progress is secondary information for most users; the
    // full breakdown lives in the Details dialog.  Hosts may opt in to show
    // it inline (and in the strip's accessible description).
    property bool showScopeDetails: false
    property string conciseAlert: ""
    property string tone: "info"
    property bool busy: false
    // A paused operation retains its status and layout without suggesting
    // active work or inventing a percentage for an open discovery plan.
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
    // Keep the operation controls anchored while a rolling scan packet briefly
    // omits its scope breakdown.  The floor is only a visual reservation: it
    // does not retain stale text, is cleared when the operation ends, and is
    // re-measured after the available width changes.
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
    // Neutral progress sits directly on the window; warnings and errors use the
    // WinUI InfoBar tint so they are the only coloured band on screen.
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
            // The natural height may already have been established while the
            // strip was idle.  In that case implicitHeight does not change at
            // the false -> true transition, so onImplicitHeightChanged cannot
            // seed the floor before a transient packet removes the scopes.
            busyHeightFloor = Math.max(busyHeightFloor, naturalHeight)
        else {
            ++busyLayoutRevision
            busyHeightFloor = 0
        }
    }
    onWidthChanged: {
        if (!busy)
            return

        // Keep the old floor while the layout reflows so a resize cannot move
        // the actions for one frame.  Re-measure after the latest width has
        // settled; the revision guard prevents an older queued callback from
        // installing a floor for an intermediate width.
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

        // A configured locator can be much longer than the available strip
        // width.  The delegate is middle-elided to this same bound, so use
        // the rendered width here as well; otherwise the measurement would
        // hide a single long scope behind "+1 locations" even though it can
        // safely occupy one wrapped line.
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

        // Observe the natural content rather than root.implicitHeight.  The
        // latter includes busyHeightFloor, so listening to it while updating
        // the floor creates a binding-loop warning when a live packet changes
        // the scope breakdown.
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
                        // Keep even a single deeply nested locator inside the
                        // strip.  The full text remains in the parent
                        // accessible description for screen readers.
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
