pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

Dialog {
    id: root

    required property var controller
    property string scanTitle: ""
    property string terminalFailureText: ""
    // `diagnosticText` is deliberately retained as the complete, deterministic
    // plain-text diagnostic snapshot used by Copy diagnostics and by callers
    // which have not yet supplied structured data.
    property string diagnosticText: ""
    property string latestCommitSummary: ""
    property var overview: ({})
    property var pipeline: ({})
    property var scopeRows: []
    property var volumeRows: []
    property var expandedVolumeDetails: ({})
    // Engineering telemetry (rates, hashing, pipeline state) stays available
    // but collapsed; the default view only shows what a user needs.
    property bool showTechnicalDetails: false

    readonly property var userOverviewCards: {
        var cards = [
            {
                key: "checked",
                label: qsTr("Files checked"),
                value: root.checkedPrimary(root.overview),
                detail: root.checkedSecondary(root.overview)
            },
            { key: "groups", label: qsTr("Duplicate groups"), value: root.count(root.overview, "committedGroups") }
        ]
        // Optional: shown only when the host supplies the amount.
        if (value(overview, "reclaimableBytes", "") !== "")
            cards.push({ label: qsTr("Space to free"), value: root.bytes(root.overview, "reclaimableBytes") })
        cards.push({ label: qsTr("Files left"), value: root.progressValue(root.overview, "remainingLabel", root.emptyValue) })
        cards.push({ label: qsTr("Time elapsed"), value: root.elapsedLabel(root.overview) })
        cards.push({ label: qsTr("Time left"), value: root.progressValue(root.overview, "etaLabel", qsTr("Calculating…")) })
        return cards
    }

    readonly property var technicalOverviewCards: [
        { key: "validated", label: qsTr("Validated"), value: root.count(root.overview, "validated") },
        { label: qsTr("Reused hashes"), value: root.count(root.overview, "reused") },
        { label: qsTr("Content-hashed"), value: root.count(root.overview, "contentHashed") },
        { label: qsTr("Validation rate"), value: root.rate(root.overview, "filesPerSecond", qsTr(" files/s")) },
        { label: qsTr("Bytes hashed"), value: root.bytes(root.overview, "bytesHashed") },
        { key: "hashThroughput",
          label: root.rateLabel(qsTr("Hash throughput"),
                                qsTr("Hash throughput (last active)")),
          value: root.rate(root.overview, "hashMiBPerSecond", qsTr(" MiB/s")) },
        { key: "deviceThroughput",
          label: root.rateLabel(qsTr("Last sampled read rate"),
                                qsTr("Last sampled read rate (last active)")),
          tooltip: qsTr("Based on buffered ReadFile samples; excludes CPU gaps, may include OS cache, and is not physical-disk utilization."),
          value: root.rate(root.overview, "deviceMiBPerSecond", qsTr(" MiB/s")) }
    ]

    readonly property bool hasStructuredContent: Object.keys(overview).length > 0
                                             || Object.keys(pipeline).length > 0
                                             || scopeRows.length > 0 || volumeRows.length > 0
    readonly property bool ratesAreHistorical: Boolean(value(overview, "ratesAreHistorical", false))
    readonly property string emptyValue: "—"

    objectName: "scanDetailsDialog"
    parent: Overlay.overlay
    modal: true
    closePolicy: Popup.CloseOnEscape
    standardButtons: Dialog.NoButton
    width: Math.min(980, parent ? parent.width - 32 : 980)
    height: Math.min(720, parent ? parent.height - 32 : 720)
    x: parent ? Math.max(0, Math.round((parent.width - width) / 2)) : 0
    y: parent ? Math.max(0, Math.round((parent.height - height) / 2)) : 0
    // The terminal status can contain a complete resource/recovery diagnostic.
    // Keep that narrative in the body and copied diagnostics, not the narrow
    // dialog heading, where it otherwise hides the useful part behind elision.
    title: qsTr("Scan details")
    padding: FluentTheme.space16

    function value(source, key, fallback) {
        if (!source || source[key] === undefined || source[key] === null
                || source[key] === "")
            return fallback === undefined ? emptyValue : fallback
        return source[key]
    }

    function count(source, key) {
        const raw = value(source, key, "")
        if (raw === "")
            return emptyValue
        return controller.formatCountForUi(raw)
    }

    function rate(source, key, suffix) {
        const raw = value(source, key, "")
        if (raw === "")
            return emptyValue
        return Number(raw).toLocaleString(Qt.locale(), "f", 1) + suffix
    }

    function rateLabel(activeLabel, historicalLabel) {
        return ratesAreHistorical ? historicalLabel : activeLabel
    }

    function bytes(source, key) {
        const raw = value(source, key, "")
        return raw === "" ? emptyValue : controller.formatBytesForUi(raw)
    }

    function progressValue(source, key, fallback) {
        const raw = value(source, key, fallback)
        if (raw === "" || raw === undefined || raw === null)
            return emptyValue
        return String(raw)
    }

    function checkedSummary(source) {
        const processed = count(source, "processed")
        const displayKnown = Boolean(value(source, "displayCheckedKnown", true))
        // Older callers do not provide the plan fields and already treated
        // their bounded total as the operation total. Preserve that fallback,
        // while making an open discovery plan explicit to the user.
        const totalFinal = Boolean(value(source, "totalFinal", true))
        const totalProvisional = !totalFinal
                && Boolean(value(source, "totalProvisional", false))
        if (totalProvisional && displayKnown)
            return processed + qsTr(" of about ") + count(source, "total") + qsTr(" checked")
        if (totalFinal && displayKnown)
            return processed + qsTr(" of ") + count(source, "total") + qsTr(" checked")
        if (totalFinal)
            return processed + qsTr(" checks completed · ") + count(source, "total")
                   + qsTr(" files total")

        const knownTotal = count(source, "knownTotal")
        return knownTotal === emptyValue
                ? processed + qsTr(" checked")
                : processed + qsTr(" checked · at least ") + knownTotal
                  + (Boolean(value(source, "terminal", false))
                     ? qsTr(" files found") : qsTr(" files found · counting…"))
    }

    // Keep the high-volume checked count readable at every dialog width.  The
    // plan context is deliberately a separate, wrapped line so a long
    // discovery message cannot elide the primary number or push neighbouring
    // overview cards out of their bounds.
    function checkedPrimary(source) {
        return count(source, "processed")
    }

    function checkedSecondary(source) {
        const displayKnown = Boolean(value(source, "displayCheckedKnown", true))
        const totalFinal = Boolean(value(source, "totalFinal", true))
        if (!totalFinal && displayKnown
                && Boolean(value(source, "totalProvisional", false))) {
            const estimate = count(source, "total")
            if (estimate !== emptyValue)
                return qsTr("of about %1 files").arg(estimate)
        }
        if (totalFinal) {
            if (!displayKnown)
                return qsTr("Exact count not available yet")
            const total = count(source, "total")
            return total === emptyValue ? "" : qsTr("of %1 files").arg(total)
        }

        const knownTotal = count(source, "knownTotal")
        // A retained snapshot of an ended scan is history, not a running count.
        const ended = Boolean(value(source, "terminal", false))
        if (knownTotal === emptyValue)
            return ended ? "" : qsTr("Counting…")
        return ended ? qsTr("At least %1 files found").arg(knownTotal)
                     : qsTr("At least %1 files found · counting…").arg(knownTotal)
    }

    function elapsedLabel(source) {
        const raw = Number(value(source, "elapsedMs", -1))
        if (!isFinite(raw) || raw < 0)
            return emptyValue
        const totalSeconds = Math.max(0, Math.floor(raw / 1000))
        const hours = Math.floor(totalSeconds / 3600)
        const minutes = Math.floor((totalSeconds % 3600) / 60)
        const seconds = totalSeconds % 60
        if (hours > 0)
            return qsTr("%1 h %2 min %3 s").arg(hours).arg(minutes).arg(seconds)
        if (minutes > 0)
            return qsTr("%1 min %2 s").arg(minutes).arg(seconds)
        return qsTr("%1 s").arg(seconds)
    }

    function adaptiveModeLabel(source) {
        const explicit = value(source, "adaptiveState", "")
        if (explicit !== "" && explicit !== emptyValue)
            return explicit
        const next = Number(value(source, "nextTargetCandidates", 0))
        if (next >= 8192)
            return qsTr("Trial 8,192")
        if (next === 2048)
            return qsTr("Hard pressure 2,048")
        return qsTr("Normal 4,096")
    }

    function volumeDetailsExpanded(label) {
        return expandedVolumeDetails[label] === true
    }

    function toggleVolumeDetails(label) {
        var next = Object.assign({}, expandedVolumeDetails)
        next[label] = !volumeDetailsExpanded(label)
        expandedVolumeDetails = next
    }

    Component {
        id: overviewCardComponent

        Rectangle {
            id: overviewCard
            required property var modelData
            Layout.fillWidth: true
            Layout.fillHeight: true
            // A GridLayout may compress preferred heights when
            // the dialog is shorter than its content. Keep the
            // two-line checked card readable in Release builds
            // and at narrow DPI-scaled sizes; the surrounding
            // Flickable still provides the overflow boundary.
            Layout.minimumHeight: modelData.detail ? 82 : 62
            Layout.preferredHeight: Math.max(modelData.detail ? 82 : 62,
                                             overviewCardContent.implicitHeight
                                             + 2 * FluentTheme.space8)
            color: FluentTheme.surfaceSecondary
            radius: FluentTheme.controlRadius
            border.width: 1
            border.color: FluentTheme.stroke
            objectName: modelData.key === "checked" ? "scanDetailsCheckedCard"
                        : modelData.key === "validated" ? "scanDetailsValidatedCard"
                        : modelData.key === "groups" ? "scanDetailsDuplicateGroupsCard"
                        : modelData.key === "hashThroughput"
                          ? "scanDetailsHashThroughputCard"
                          : modelData.key === "deviceThroughput"
                            ? "scanDetailsDeviceThroughputCard" : ""
            Accessible.name: modelData.label
            Accessible.description: modelData.tooltip
                                   ? modelData.value + qsTr(" ") + modelData.tooltip
                                   : modelData.detail
                                     ? modelData.value + qsTr(" ") + modelData.detail
                                     : modelData.value
            ToolTip.visible: modelData.tooltip !== undefined
                             && deviceThroughputHover.hovered
            ToolTip.text: modelData.tooltip !== undefined
                          ? modelData.tooltip : ""
            HoverHandler {
                id: deviceThroughputHover
                enabled: overviewCard.modelData.tooltip !== undefined
            }
            Column {
                id: overviewCardContent
                anchors.fill: parent
                anchors.margins: FluentTheme.space8
                spacing: 2
                Text {
                    objectName: overviewCard.modelData.key === "hashThroughput"
                                ? "scanDetailsHashThroughputLabel"
                                : overviewCard.modelData.key === "deviceThroughput"
                                  ? "scanDetailsDeviceThroughputLabel" : ""
                    text: overviewCard.modelData.label
                    color: FluentTheme.textSecondary
                    font.family: FluentTheme.fontFamily
                    font.pixelSize: 12
                    width: parent.width
                    wrapMode: Text.Wrap
                }
                Text {
                    objectName: overviewCard.modelData.key === "checked"
                                ? "scanDetailsCheckedValue"
                                : overviewCard.modelData.key === "hashThroughput"
                                  ? "scanDetailsHashThroughputValue"
                                  : overviewCard.modelData.key === "deviceThroughput"
                                    ? "scanDetailsDeviceThroughputValue" : ""
                    text: overviewCard.modelData.value
                    color: FluentTheme.textPrimary
                    font.family: FluentTheme.strongFontFamily
                    font.pixelSize: 15
                    elide: Text.ElideRight
                    width: parent.width
                }
                Text {
                    objectName: overviewCard.modelData.key === "checked"
                                ? "scanDetailsCheckedDetail" : ""
                    visible: overviewCard.modelData.detail !== undefined
                             && String(overviewCard.modelData.detail).length > 0
                    text: visible ? overviewCard.modelData.detail : ""
                    color: FluentTheme.textSecondary
                    font.family: FluentTheme.fontFamily
                    font.pixelSize: 12
                    wrapMode: Text.Wrap
                    width: parent.width
                }
            }
        }
    }

    background: Rectangle {
        color: FluentTheme.surface
        radius: FluentTheme.surfaceRadius
        border.width: 1
        border.color: FluentTheme.stroke
    }

    footer: RowLayout {
        spacing: FluentTheme.space8
        Item { Layout.fillWidth: true }
        FluentButton {
            objectName: "copyScanDiagnosticsButton"
            text: qsTr("Copy diagnostics")
            enabled: root.diagnosticText.length > 0
            Accessible.name: text
            accessibleDescription: qsTr("Copy all scan details to share for support")
            onClicked: root.controller.copyTextToClipboard(root.diagnosticText)
        }
        FluentButton {
            objectName: "closeScanDetailsButton"
            text: qsTr("Close")
            kind: "primary"
            Accessible.name: text
            onClicked: root.close()
        }
    }

    contentItem: ColumnLayout {
        spacing: FluentTheme.space12

        Text {
            objectName: "scanDetailsDiagnosticText"
            visible: false
            text: root.diagnosticText
            Accessible.ignored: true
        }

        Rectangle {
            id: latestCommitCard
            objectName: "latestCommittedResultCard"
            Layout.fillWidth: true
            implicitHeight: latestCommitColumn.implicitHeight + FluentTheme.space16 * 2
            visible: root.latestCommitSummary.length > 0
            color: FluentTheme.surfaceSecondary
            radius: FluentTheme.controlRadius
            border.width: 1
            border.color: FluentTheme.stroke
            Accessible.name: qsTr("Latest result")
            Accessible.description: root.latestCommitSummary

            ColumnLayout {
                id: latestCommitColumn
                anchors.fill: parent
                anchors.margins: FluentTheme.space16
                spacing: FluentTheme.space4
                Text {
                    text: qsTr("Latest result")
                    color: FluentTheme.textPrimary
                    font.family: FluentTheme.strongFontFamily
                    font.pixelSize: 16
                }
                Text {
                    Layout.fillWidth: true
                    text: root.latestCommitSummary
                    color: FluentTheme.textSecondary
                    font.family: FluentTheme.fontFamily
                    wrapMode: Text.Wrap
                    maximumLineCount: 3
                    elide: Text.ElideRight
                }
            }
        }

        Flickable {
            id: detailsFlickable
            objectName: "scanDetailsFlickable"
            Accessible.name: qsTr("Scan details")
            Accessible.description: root.scanTitle
            Layout.fillWidth: true
            Layout.fillHeight: true
            clip: true
            boundsBehavior: Flickable.StopAtBounds
            contentWidth: width
            contentHeight: detailsColumn.implicitHeight
            property real retainedContentY: 0
            property bool followBottom: false
            property bool restoringAnchor: false
            property bool restorationPending: false
            property int layoutRevision: 0
            readonly property bool userInteracting: moving || dragging || flicking
                                                    || detailsVerticalScrollBar.pressed
            readonly property real anchorEpsilon: 0.5

            function maximumContentY() {
                return Math.max(0, contentHeight - height)
            }

            function captureAnchor() {
                if (restoringAnchor)
                    return
                followBottom = contentY >= Math.max(0, maximumContentY() - 2)
                retainedContentY = contentY
            }

            function requestAnchorRestore() {
                ++layoutRevision
                restorationPending = true
                scheduleAnchorRestore(layoutRevision)
            }

            function scheduleAnchorRestore(revision) {
                // Let all geometry bindings for this revision settle before
                // deciding where the viewport belongs. A newer revision makes
                // this callback stale and schedules its own replacement.
                Qt.callLater(function() {
                    if (revision !== detailsFlickable.layoutRevision)
                        return
                    Qt.callLater(function() {
                        detailsFlickable.restoreAnchorForRevision(revision)
                    })
                })
            }

            function restoreAnchorForRevision(revision) {
                if (revision !== layoutRevision)
                    return
                if (userInteracting)
                    return

                restorationPending = false
                const target = followBottom
                             ? maximumContentY()
                             : Math.min(retainedContentY, maximumContentY())
                if (Math.abs(contentY - target) <= anchorEpsilon)
                    return

                restoringAnchor = true
                contentY = target
                restoringAnchor = false
            }

            function finishUserInteraction() {
                // ScrollBar's attached implementation may apply its final
                // position after pressed changes, so capture on the next turn.
                Qt.callLater(function() {
                    if (detailsFlickable.userInteracting)
                        return
                    detailsFlickable.captureAnchor()
                    if (detailsFlickable.restorationPending)
                        detailsFlickable.scheduleAnchorRestore(
                                    detailsFlickable.layoutRevision)
                })
            }

            onMovementStarted: captureAnchor()
            onMovementEnded: finishUserInteraction()
            onContentYChanged: {
                if (userInteracting)
                    captureAnchor()
            }
            onContentHeightChanged: requestAnchorRestore()
            onHeightChanged: requestAnchorRestore()
            ScrollBar.vertical: FluentScrollBar {
                id: detailsVerticalScrollBar
                objectName: "scanDetailsVerticalScrollBar"
                policy: ScrollBar.AsNeeded
                Accessible.name: qsTr("Scan detail scroll bar")
                onPressedChanged: {
                    if (pressed)
                        detailsFlickable.captureAnchor()
                    else
                        detailsFlickable.finishUserInteraction()
                }
                onPositionChanged: {
                    if (pressed)
                        detailsFlickable.captureAnchor()
                }
            }

            ColumnLayout {
                id: detailsColumn
                width: detailsFlickable.width
                spacing: FluentTheme.space12

                Rectangle {
                    objectName: "scanTerminalFailureCard"
                    Layout.fillWidth: true
                    implicitHeight: failureColumn.implicitHeight + FluentTheme.space16 * 2
                    visible: root.terminalFailureText.length > 0
                    color: FluentTheme.toneBackground("warning")
                    radius: FluentTheme.controlRadius
                    border.width: 1
                    border.color: FluentTheme.stroke

                    ColumnLayout {
                        id: failureColumn
                        anchors.fill: parent
                        anchors.margins: FluentTheme.space16
                        spacing: FluentTheme.space4

                        Text {
                            Layout.fillWidth: true
                            text: qsTr("What went wrong")
                            color: FluentTheme.textPrimary
                            font.family: FluentTheme.strongFontFamily
                            font.pixelSize: 16
                        }

                        Text {
                            objectName: "scanTerminalFailureText"
                            Layout.fillWidth: true
                            Layout.minimumWidth: 0
                            text: root.terminalFailureText
                            color: FluentTheme.textPrimary
                            font.family: FluentTheme.fontFamily
                            wrapMode: Text.WrapAnywhere
                            textFormat: Text.PlainText
                            Accessible.name: qsTr("What went wrong")
                        }
                    }
                }

                GridLayout {
                    objectName: "scanOverviewGrid"
                    Layout.fillWidth: true
                    columns: detailsFlickable.width >= 760 ? 3
                             : detailsFlickable.width >= 420 ? 2 : 1
                    columnSpacing: FluentTheme.space8
                    rowSpacing: FluentTheme.space8
                    visible: root.hasStructuredContent

                    Repeater {
                        model: root.userOverviewCards
                        delegate: overviewCardComponent
                    }
                }

                Text {
                    Layout.fillWidth: true
                    visible: root.scopeRows.length > 0 || root.volumeRows.length > 0
                    text: qsTr("Scan locations")
                    color: FluentTheme.textPrimary
                    font.family: FluentTheme.strongFontFamily
                    font.pixelSize: 16
                    Accessible.name: text
                }

                Repeater {
                    model: root.scopeRows.length
                    delegate: Rectangle {
                        id: scopeCard
                        required property int index
                        objectName: "scopeDiagnosticCard"
                        readonly property var rowData: root.scopeRows[index] || ({})
                        Layout.fillWidth: true
                        implicitHeight: scopeColumn.implicitHeight + FluentTheme.space16 * 2
                        color: FluentTheme.surfaceSecondary
                        radius: FluentTheme.controlRadius
                        border.width: 1
                        border.color: FluentTheme.stroke
                        Accessible.name: root.value(rowData, "locator", qsTr("Scan location"))
                        Accessible.description: root.value(rowData, "summary", "")
                        ColumnLayout {
                            id: scopeColumn
                            anchors.fill: parent
                            anchors.margins: FluentTheme.space16
                            spacing: FluentTheme.space4
                            Text {
                                Layout.fillWidth: true
                                text: root.value(scopeCard.rowData, "locator", root.emptyValue)
                                color: FluentTheme.textPrimary
                                font.family: FluentTheme.strongFontFamily
                                font.pixelSize: 15
                                elide: Text.ElideRight
                            }
                            Text {
                                Layout.fillWidth: true
                                text: root.value(scopeCard.rowData, "summary", root.emptyValue)
                                color: FluentTheme.textSecondary
                                font.family: FluentTheme.fontFamily
                                wrapMode: Text.Wrap
                            }
                        }
                    }
                }

                Repeater {
                    model: root.volumeRows.length
                    delegate: Rectangle {
                        id: volumeCard
                        required property int index
                        objectName: "volumeDiagnosticCard"
                        readonly property var rowData: root.volumeRows[index] || ({})
                        readonly property string volumeLabel: root.value(
                                                                  rowData,
                                                                  "label",
                                                                  qsTr("Volume"))
                        readonly property bool expanded: root.volumeDetailsExpanded(volumeLabel)
                        Layout.fillWidth: true
                        implicitHeight: volumeColumn.implicitHeight + FluentTheme.space16 * 2
                        color: FluentTheme.surfaceSecondary
                        radius: FluentTheme.controlRadius
                        border.width: 1
                        border.color: FluentTheme.stroke
                        Accessible.name: volumeLabel
                        Accessible.description: root.value(rowData, "summary", "")
                        ColumnLayout {
                            id: volumeColumn
                            anchors.fill: parent
                            anchors.margins: FluentTheme.space16
                            spacing: FluentTheme.space8
                            RowLayout {
                                Layout.fillWidth: true
                                Text {
                                    Layout.fillWidth: true
                                    text: root.value(volumeCard.rowData, "label", root.emptyValue)
                                    color: FluentTheme.textPrimary
                                    font.family: FluentTheme.strongFontFamily
                                    font.pixelSize: 15
                                    elide: Text.ElideRight
                                }
                                FluentButton {
                                    objectName: "volumeTechnicalDetailsButton"
                                    visible: root.value(volumeCard.rowData, "technicalDetails", "").length > 0
                                    text: volumeCard.expanded ? qsTr("Hide technical details")
                                                              : qsTr("Show technical details")
                                    Accessible.name: text
                                    accessibleDescription: qsTr("Show or hide technical details for %1")
                                                           .arg(volumeCard.volumeLabel)
                                    onClicked: root.toggleVolumeDetails(volumeCard.volumeLabel)
                                }
                            }
                            Text {
                                Layout.fillWidth: true
                                text: root.value(volumeCard.rowData, "summary", root.emptyValue)
                                color: FluentTheme.textSecondary
                                font.family: FluentTheme.fontFamily
                                wrapMode: Text.Wrap
                            }
                            Text {
                                Layout.fillWidth: true
                                visible: volumeCard.expanded
                                text: root.value(volumeCard.rowData, "technicalDetails", "")
                                color: FluentTheme.textSecondary
                                font.family: "Consolas"
                                font.pixelSize: 12
                                wrapMode: Text.WrapAnywhere
                                textFormat: Text.PlainText
                                Accessible.name: qsTr("Technical details for %1")
                                                     .arg(volumeCard.volumeLabel)
                            }
                        }
                    }
                }

                Rectangle {
                    Layout.fillWidth: true
                    implicitHeight: fallbackText.implicitHeight + FluentTheme.space16 * 2
                    visible: !root.hasStructuredContent && root.terminalFailureText.length === 0
                    color: FluentTheme.surfaceSecondary
                    radius: FluentTheme.controlRadius
                    Text {
                        id: fallbackText
                        anchors.fill: parent
                        anchors.margins: FluentTheme.space16
                        text: root.diagnosticText.length > 0
                              ? root.diagnosticText : qsTr("No scan details yet.")
                        color: FluentTheme.textPrimary
                        font.family: FluentTheme.fontFamily
                        wrapMode: Text.WrapAnywhere
                        textFormat: Text.PlainText
                        Accessible.name: qsTr("Scan details")
                        Accessible.description: qsTr("Use Copy diagnostics to copy these details.")
                    }
                }
                FluentButton {
                    objectName: "scanDetailsTechnicalDetailsToggle"
                    visible: root.hasStructuredContent
                    text: root.showTechnicalDetails ? qsTr("Hide technical details")
                                                    : qsTr("Show technical details")
                    kind: "subtle"
                    Accessible.name: text
                    accessibleDescription: qsTr("Show or hide speeds and processing details")
                    onClicked: root.showTechnicalDetails = !root.showTechnicalDetails
                }

                ColumnLayout {
                    objectName: "scanDetailsTechnicalSection"
                    Layout.fillWidth: true
                    visible: root.hasStructuredContent && root.showTechnicalDetails
                    spacing: FluentTheme.space12

                    GridLayout {
                        objectName: "scanTechnicalOverviewGrid"
                        Layout.fillWidth: true
                        columns: detailsFlickable.width >= 760 ? 3
                                 : detailsFlickable.width >= 420 ? 2 : 1
                        columnSpacing: FluentTheme.space8
                        rowSpacing: FluentTheme.space8

                        Repeater {
                            model: root.technicalOverviewCards
                            delegate: overviewCardComponent
                        }
                    }

                    Rectangle {
                        Layout.fillWidth: true
                        implicitHeight: pipelineColumn.implicitHeight + FluentTheme.space16 * 2
                        visible: root.hasStructuredContent && Object.keys(root.pipeline).length > 0
                        color: FluentTheme.surfaceSecondary
                        radius: FluentTheme.controlRadius
                        border.width: 1
                        border.color: FluentTheme.stroke
                        Accessible.name: root.ratesAreHistorical
                                         ? qsTr("Technical details (last active)")
                                         : qsTr("Technical details")

                        ColumnLayout {
                            id: pipelineColumn
                            anchors.fill: parent
                            anchors.margins: FluentTheme.space16
                            spacing: FluentTheme.space8
                            Text {
                                objectName: "scanDetailsPipelineHeading"
                                text: root.ratesAreHistorical
                                      ? qsTr("Technical details (last active)")
                                      : qsTr("Technical details")
                                Layout.fillWidth: true
                                Layout.minimumWidth: 0
                                color: FluentTheme.textPrimary
                                font.family: FluentTheme.strongFontFamily
                                font.pixelSize: 16
                                wrapMode: Text.Wrap
                            }
                            Text {
                                objectName: "scanDetailsAdaptiveStateSummary"
                                Layout.fillWidth: true
                                Layout.minimumWidth: 0
                                readonly property string evaluated: root.count(
                                    root.pipeline, "evaluatedSlotCandidates")
                                text: qsTr("Adaptive mode: %1 · evaluated slot: %2 files · next target: %3 files")
                                      .arg(root.adaptiveModeLabel(root.pipeline))
                                      .arg(evaluated)
                                      .arg(root.count(root.pipeline, "nextTargetCandidates"))
                                color: FluentTheme.textPrimary
                                font.family: FluentTheme.strongFontFamily
                                wrapMode: Text.Wrap
                            }
                            Text {
                                objectName: "scanDetailsLiveWorkSummary"
                                Layout.fillWidth: true
                                Layout.minimumWidth: 0
                                readonly property bool totalFinal: Boolean(root.value(
                                    root.pipeline, "plannedTotalFinal", false))
                                readonly property bool totalProvisional: !totalFinal
                                    && Boolean(root.value(
                                        root.pipeline, "plannedTotalProvisional", false))
                                readonly property string discovered: root.count(
                                    root.pipeline, "discoveredCandidates")
                                readonly property string planned: root.count(
                                    root.pipeline, "plannedTotal")
                                readonly property string remaining: root.count(
                                    root.pipeline, "remainingKnown")
                                // Worker progress can stop arriving while a pause
                                // drains the scheduler. Prefer its live heartbeat
                                // over a pre-pause worker-count packet; never make
                                // the retained compatibility value look current.
                                readonly property var occupancy: root.value(
                                    root.pipeline, "metadataUtilization", {})
                                // "available" describes the smoothed occupancy
                                // percentage, not these instantaneous counts. A
                                // fresh first heartbeat has counts before its
                                // percentage window has warmed up.
                                readonly property bool currentValidatorsAvailable:
                                    root.value(occupancy, "active", null) !== null
                                readonly property string validators: currentValidatorsAvailable
                                    ? root.count(occupancy, "active")
                                    : root.count(root.pipeline, "activeValidationWorkers")
                                readonly property string readers: root.count(
                                    root.pipeline, "contentReaderLimit")
                                readonly property string pending: root.count(
                                    root.pipeline, "stageRowsPending")
                                text: {
                                    var planText = totalFinal
                                            ? qsTr("Plan: %1 files").arg(planned)
                                            : totalProvisional
                                            ? qsTr("Plan: about %1 files").arg(planned)
                                            : root.value(root.overview, "terminal", false)
                                            ? qsTr("Discovery: at least %1 files found").arg(discovered)
                                            : qsTr("Discovery: at least %1 files found · counting…")
                                              .arg(discovered)
                                    var workText = (currentValidatorsAvailable
                                            ? qsTr("Validators: %1 active · reader capacity: %2")
                                            : qsTr("Validators: %1 last reported · reader capacity: %2"))
                                            .arg(validators).arg(readers)
                                    var saveText = pending === root.emptyValue
                                            ? ""
                                            : qsTr("Pending save: %1 files").arg(pending)
                                    return [planText, workText, saveText]
                                            .filter(function(item) { return item.length > 0 })
                                            .join(qsTr(" · "))
                                }
                                color: FluentTheme.textSecondary
                                font.family: FluentTheme.fontFamily
                                wrapMode: Text.Wrap
                                Accessible.name: qsTr("Live scan work details")
                                Accessible.description: text
                            }
                            Text {
                                objectName: "scanDetailsMetadataUtilization"
                                Layout.fillWidth: true
                                // A wrapped diagnostic line must not contribute its
                                // unwrapped implicit width to the column's minimum
                                // size.  Otherwise a narrow dialog can be widened
                                // by the longest telemetry string instead of
                                // wrapping it inside the available panel.
                                Layout.minimumWidth: 0
                                Layout.preferredWidth: 0
                                Layout.maximumWidth: parent ? parent.width : 0
                                readonly property var occupancy: root.value(
                                    root.pipeline, "metadataUtilization", {})
                                visible: Object.keys(occupancy).length > 0
                                text: {
                                    const active = root.count(occupancy, "active")
                                    const queued = root.count(occupancy, "queued")
                                    const utilization = Number(root.value(occupancy, "utilizationPercent", -1))
                                    const available = Number(root.value(occupancy, "workAvailablePercent", -1))
                                    const measured = Boolean(root.value(occupancy, "available", false))
                                    return measured
                                        ? qsTr("Metadata workers: %1% occupied while work is available · work available %2% of window · %3 active · %4 queued")
                                          .arg(utilization.toFixed(1)).arg(available.toFixed(1)).arg(active).arg(queued)
                                        : qsTr("Metadata workers: measuring… · %1 active · %2 queued").arg(active).arg(queued)
                                }
                                color: FluentTheme.textSecondary
                                wrapMode: Text.Wrap
                                Accessible.name: qsTr("Measured metadata worker occupancy")
                                Accessible.description: text + qsTr(". Task occupancy, not CPU usage. Empty feeder intervals are reported separately as work availability.")
                            }
                            Text {
                                objectName: "scanDetailsMetadataDispatch"
                                Layout.fillWidth: true
                                Layout.minimumWidth: 0
                                Layout.preferredWidth: 0
                                Layout.maximumWidth: parent ? parent.width : 0
                                readonly property var devices: root.value(
                                    root.value(root.pipeline, "metadataUtilization", {}), "devices", [])
                                visible: devices.length > 0
                                text: {
                                    const lines = []
                                    for (let index = 0; index < devices.length; ++index) {
                                        const device = devices[index]
                                        const work = qsTr("Device %1: %2/%3 validators · %4 queued")
                                            .arg(Number(root.value(device, "slot", index)) + 1)
                                            .arg(root.count(device, "active"))
                                            .arg(root.count(device, "limit"))
                                            .arg(root.count(device, "queued"))
                                        const wait = Number(root.value(device, "blocker", 0)) === 0
                                            ? ""
                                            : qsTr(" · waiting for %1 (%2 ms)")
                                                .arg(root.value(device, "blockerLabel", root.emptyValue))
                                                .arg(root.count(device, "blockerAgeMs"))
                                        lines.push(work + wait)
                                    }
                                    return lines.join("\n")
                                }
                                color: FluentTheme.textSecondary
                                wrapMode: Text.Wrap
                                Accessible.name: qsTr("Metadata dispatch by device")
                                Accessible.description: text
                            }
                            Text {
                                Layout.fillWidth: true
                                Layout.minimumWidth: 0
                                text: qsTr("Head: %1 · reserved %2 · work %3    Prepared: %4 · reserved %5 · work %6")
                                      .arg(root.value(root.pipeline, "head", root.emptyValue))
                                      .arg(root.count(root.pipeline, "headReservedCandidates"))
                                      .arg(root.count(root.pipeline, "headCandidates"))
                                      .arg(root.value(root.pipeline, "prepared", root.emptyValue))
                                      .arg(root.count(root.pipeline, "preparedReservedCandidates"))
                                      .arg(root.count(root.pipeline, "preparedCandidates"))
                                color: FluentTheme.textSecondary
                                font.family: FluentTheme.fontFamily
                                wrapMode: Text.Wrap
                            }
                            Text {
                                Layout.fillWidth: true
                                Layout.minimumWidth: 0
                                readonly property bool hasLastCompletedSave:
                                    Boolean(root.value(root.pipeline, "commitMetricsValid", false))
                                text: qsTr("Last completed save: %1 (Head slot %2)    Writer wait: %3 ms    Next target: %4 files    Committed: %5 files/s")
                                      .arg(hasLastCompletedSave
                                           ? qsTr("%1 ms").arg(root.count(root.pipeline, "commitDurationMs"))
                                           : root.emptyValue)
                                      .arg(hasLastCompletedSave
                                           ? root.count(root.pipeline, "lastCompletedHeadSlotSequence")
                                           : root.emptyValue)
                                      .arg(root.count(root.pipeline, "writerQueueDelayMs"))
                                      .arg(root.count(root.pipeline, "nextTargetCandidates"))
                                      .arg(root.rate(root.pipeline, "committedFilesPerSecond", ""))
                                color: FluentTheme.textSecondary
                                font.family: FluentTheme.fontFamily
                                wrapMode: Text.Wrap
                            }
                            Text {
                                objectName: "scanDetailsCommitOverlapSummary"
                                Layout.fillWidth: true
                                Layout.minimumWidth: 0
                                readonly property string queueDepth: root.count(
                                    root.pipeline, "commitQueueDepth")
                                readonly property string blocked: root.count(
                                    root.pipeline, "producerBlockedOnCommitMs")
                                readonly property string capacity: root.count(
                                    root.pipeline, "preparedBufferCapacity")
                                readonly property real coverage: Number(root.value(
                                    root.pipeline, "overlapCoverage", -1))
                                readonly property bool hasCompletedCommit:
                                    Boolean(root.value(root.pipeline, "commitMetricsValid", false))
                                readonly property bool hasCoverage:
                                    hasCompletedCommit && isFinite(coverage) && coverage >= 0
                                visible: queueDepth !== root.emptyValue
                                         || blocked !== root.emptyValue
                                         || capacity !== root.emptyValue
                                         || hasCoverage
                                text: {
                                    var parts = []
                                    if (queueDepth !== root.emptyValue)
                                        parts.push(qsTr("Queued saves: %1").arg(queueDepth))
                                    if (blocked !== root.emptyValue)
                                        parts.push(qsTr("Producer wait total: %1 ms").arg(blocked))
                                    if (capacity !== root.emptyValue)
                                        parts.push(qsTr("Prepared capacity: %1").arg(capacity))
                                    if (hasCoverage)
                                        parts.push(qsTr("Last overlap: %1%").arg(coverage.toFixed(1)))
                                    return parts.join(qsTr(" · "))
                                }
                                color: FluentTheme.textSecondary
                                wrapMode: Text.Wrap
                                Accessible.name: qsTr("Commit overlap details")
                                Accessible.description: text
                            }
                            Text {
                                Layout.fillWidth: true
                                Layout.minimumWidth: 0
                                readonly property string reason: root.value(
                                    root.pipeline, "adaptiveDecisionReason", "")
                                readonly property string wal: root.bytes(
                                    root.pipeline, "predictedWalBytes")
                                readonly property string memory: root.bytes(
                                    root.pipeline, "predictedCandidateMemoryBytes")
                                visible: reason.length > 0 || wal !== root.emptyValue
                                         || memory !== root.emptyValue
                                text: {
                                    var parts = []
                                    if (reason.length > 0)
                                        parts.push(qsTr("Admission: %1").arg(reason))
                                    if (wal !== root.emptyValue)
                                        parts.push(qsTr("Predicted WAL: %1").arg(wal))
                                    if (memory !== root.emptyValue)
                                        parts.push(qsTr("Predicted slot memory: %1").arg(memory))
                                    return parts.join(qsTr(" · "))
                                }
                                color: FluentTheme.textSecondary
                                font.family: FluentTheme.fontFamily
                                wrapMode: Text.Wrap
                            }
                            Text {
                                id: pipelineWaitDetails
                                objectName: "scanDetailsPipelineWaitDetails"
                                readonly property string waitText: root.value(
                                                                       root.pipeline,
                                                                       "waitReason",
                                                                       "")
                                readonly property string plateauText: root.value(
                                                                          root.pipeline,
                                                                          "plateauReason",
                                                                          "")
                                readonly property string detailText: waitText === plateauText
                                                                     ? waitText
                                                                     : [waitText, plateauText]
                                                                       .filter(function(item) { return item.length > 0 }).join("\n")
                                Layout.fillWidth: true
                                Layout.minimumWidth: 0
                                visible: text.length > 0
                                text: detailText.length > 0 && root.ratesAreHistorical
                                      ? qsTr("Last active state: %1").arg(detailText)
                                      : detailText
                                color: root.ratesAreHistorical ? FluentTheme.textSecondary
                                                             : FluentTheme.warning
                                font.family: FluentTheme.fontFamily
                                wrapMode: Text.Wrap
                                Accessible.name: root.ratesAreHistorical
                                                 ? qsTr("Last active pipeline status")
                                                 : qsTr("Pipeline status")
                                Accessible.description: text
                            }
                            Text {
                                objectName: "scanDetailsTermination"
                                readonly property string reason: root.value(
                                    root.pipeline, "terminationLabel", "")
                                readonly property string origin: root.value(
                                    root.pipeline, "cancellationOrigin", "")
                                Layout.fillWidth: true
                                Layout.minimumWidth: 0
                                visible: reason.length > 0 && reason !== qsTr("No terminal reason")
                                text: origin.length > 0 && origin !== "none"
                                      ? qsTr("Termination: %1 · Origin: %2").arg(reason).arg(origin)
                                      : qsTr("Termination: %1").arg(reason)
                                color: FluentTheme.textSecondary
                                font.family: FluentTheme.fontFamily
                                wrapMode: Text.Wrap
                                Accessible.name: qsTr("Scan termination")
                                Accessible.description: text
                            }
                        }
                    }
                }

                Item { Layout.fillHeight: true; Layout.minimumHeight: FluentTheme.space4 }
            }
        }
    }
}
